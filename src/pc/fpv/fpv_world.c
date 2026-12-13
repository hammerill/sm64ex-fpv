// The world in libfpv's flight recordings: SM64's own state that a replay needs to show the
// level as it was during the flight (libfpv docs/INTEGRATION.md, "Replays", point 3).
//
// Recording. Every live game frame of a flight (fpv_world_record, before the next
// fpv_drone_tick stamps it) hands libfpv one snapshot of what the scene graph draws, with
// fpv_record_host_data: each object that is drawn (its pool slot, model, render flags,
// position, angles, scale, animation and frame, anim state and opacity, the matrix it is
// thrown with, and the whole field block of the few models whose geo functions read more),
// Mario's body (action, animation, cap, eyes, hands, torso and head, what he holds), the
// water levels, the HUD and the sound effects the game started (play_sound: which sound, and
// the object it follows or where it was). A few kilobytes a game frame; libfpv packs them with
// zstd.
//
// Replay. While a replay plays the game's logic is held (level_update.c skips it) and, once
// per game frame, fpv_world_replay copies the live object pool, Mario and the HUD aside and
// turns the pool's slots into the recorded objects ("puppets"): the scene graph's object list
// then holds them (and the live drone), so the level draws as it was, frame interpolation and
// all. Slow motion blends the recorded game frames. Each recorded game frame the replay moves on
// to starts its sounds again, from the puppet of the object that made them (not on a seek or
// while paused). fpv_world_replay_end puts the live world back exactly as it was.
//
// Models are the level's model ids (gLoadedGraphNodes), so the world shows only in the level
// and area it was flown in. Object animations are pointers into the game's own data, stored
// relative to it: a recording of another build of the game (its fingerprint) keeps its
// objects and their poses but not their animations; Mario's are ids and always play.

#ifdef FPV_DRONE

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <libfpv.h>

#include "sm64.h"
#include "types.h"
#include "engine/graph_node.h"
#include "game/area.h"
#include "game/game_init.h"
#include "game/level_update.h"
#include "game/mario_misc.h"
#include "game/memory.h"
#include "game/object_helpers.h"
#include "game/behavior_actions.h"
#include "game/object_list_processor.h"
#include "level_table.h"
#include "behavior_data.h"
#include "audio/external.h"
#include "audio_defines.h"
#include "fpv_world.h"

extern struct GraphNode gObjParentGraphNode;
extern u16 gAreaUpdateCounter;
// the game's data the fingerprint measures (actors/*.h)
extern const struct Animation *const blue_fish_seg3_anims_0301C2B0[];
extern const struct Animation *const heave_ho_seg5_anims_0501534C[];
extern const struct Animation *const piranha_plant_seg6_anims_0601C31C[];

#define WORLD_TAG 0x534D5731u // 'SMW1', fpv_record_host_data's tag
#define WORLD_VERSION 2       // 2: the sounds; 1 is still read (no sounds)
#define WORLD_MAX 65536       // fpv_record_host_data's limit
#define MAX_REGIONS 32        // water boxes (gEnvironmentRegions)
#define MODEL_COUNT 256
#define NO_SLOT 0xFFFF
#define GAME_FRAME (1.0 / 30.0)

// sounds: at most this many a game frame, and each snapshot repeats those of the game frames
// before it (a replay in fast forward moves on by up to 4 at a time)
#define MAX_SOUNDS 32
#define SOUND_FRAMES 4
// a sound's position: where it was (relative to the camera, as the game gives it), and the
// object it follows (NO_SLOT: none) or the screen's centre (S_CENTRE: menus, jingles)
#define S_CENTRE 0x01

// a snapshot's flags
#define W_MARIO 0x0001 // Mario's record follows the header
#define W_RADIO 0x0002 // the radio in his hands

// an object record's bits
#define OB_SCALE 0x01 // its scale follows (else 1, 1, 1)
#define OB_ANIM 0x02  // its animation
#define OB_THROW 0x04 // the matrix it is drawn with (throwMatrix)
#define OB_RAW 0x08   // all of its fields (models whose geo functions read them)
#define OB_MARIO 0x10 // Mario himself: his animation is an id
#define OB_JUMP 0x20  // not blended from the game frame before (a teleport)

struct WObj {
    u16 slot, model;
    u8 gen, bits;
    u16 flags;
    f32 pos[3];
    s16 angle[3];
    s16 animState;
    u8 opacity;
    f32 scale[3];
    s32 animOff;
    s16 animFrame, animYTrans;
    s32 animAccel, animAssist;
    f32 m[4][3];
    const u8 *raw;
};

struct WSound {
    s32 bits;
    u16 slot;
    u8 flags, age; // age: game frames before the snapshot's (0: its own)
    f32 pos[3];
};

struct WSnap {
    u8 buf[WORLD_MAX];
    u32 size;
    u32 fingerprint, seq;
    f64 simTime;
    s16 level, area;
    u16 flags;
    s16 hud[7];
    u8 regionCount;
    s16 regions[MAX_REGIONS];
    s32 envLevels[3];
    s16 marioAnimID, marioAnimYTrans;
    u32 marioAction;
    struct MarioBodyState body;
    u16 heldSlot;
    u8 soundCount;
    struct WSound sound[MAX_SOUNDS * SOUND_FRAMES];
    u16 count;
    struct WObj obj[OBJECT_POOL_CAPACITY];
};

static s32 sInited;
static u32 sFingerprint;
static intptr_t sBase; // object animations are stored relative to this
static uintptr_t sImageLo, sImageHi; // the game's image, where its animations are (0: unknown)

// --- recording -------------------------------------------------------------------------------

static u8 sOut[WORLD_MAX];
static u32 sOutSize;
static s32 sOutFull;
static u32 sSeq;
// the sounds the game started since the last snapshot, and those of the snapshots before
static struct WSound sSounds[SOUND_FRAMES][MAX_SOUNDS];
static u8 sSoundCount[SOUND_FRAMES];
static u32 sSoundTimer[MAX_SOUNDS]; // gGlobalTimer when each of this snapshot's was started
// each slot's object, to tell a new one from the one before (no blend between them)
static const BehaviorScript *sSlotBhv[OBJECT_POOL_CAPACITY];
static s32 sSlotTimer[OBJECT_POOL_CAPACITY];
static u8 sSlotGen[OBJECT_POOL_CAPACITY];
static u32 sSlotSeen[OBJECT_POOL_CAPACITY]; // sSeq of the last snapshot that held it
// the slot's model id, last found
static struct GraphNode *sSlotNode[OBJECT_POOL_CAPACITY];
static u16 sSlotModel[OBJECT_POOL_CAPACITY];
// models whose geo functions read the object's fields beyond its anim state and opacity
static struct GraphNode *sRawNode[MODEL_COUNT];
static u8 sRawNeeded[MODEL_COUNT];

static u32 fnv(u32 h, const void *data, size_t n) {
    const u8 *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void probe(u32 *h, const void *p) {
    intptr_t off = (intptr_t) p - sBase;
    *h = fnv(*h, &off, sizeof(off));
}

#if defined(_WIN32)
extern char __ImageBase[];
#elif defined(__EMSCRIPTEN__)
extern unsigned char __heap_base;
#elif defined(__linux__) || defined(__vita__)
extern char __executable_start[] __attribute__((weak));
extern char _end[] __attribute__((weak));
#endif

// The game's own image (code and data): a recorded animation must point there, so a recording
// of another build that passes the fingerprint still can't send the renderer off into memory
static void find_image(void) {
#if defined(_WIN32)
    const u8 *base = (const u8 *) __ImageBase;
    u32 peOffset, imageSize;
    memcpy(&peOffset, base + 0x3C, 4);
    memcpy(&imageSize, base + peOffset + 4 + 20 + 56, 4); // PE\0\0, the file header, SizeOfImage
    sImageLo = (uintptr_t) base;
    sImageHi = sImageLo + imageSize;
#elif defined(__EMSCRIPTEN__)
    sImageLo = 1; // the static data, below the heap: any read there is harmless anyway
    sImageHi = (uintptr_t) &__heap_base;
#elif defined(__linux__) || defined(__vita__)
    if (__executable_start != NULL && _end != NULL && _end > __executable_start) {
        sImageLo = (uintptr_t) __executable_start;
        sImageHi = (uintptr_t) _end;
    }
#endif
}

static s32 in_image(const void *p, size_t size) {
    if (sImageLo == 0) return TRUE; // unknown: the fingerprint alone
    uintptr_t a = (uintptr_t) p;
    return a >= sImageLo && a < sImageHi && size <= sImageHi - a;
}

void fpv_world_init(const char *build) {
    sBase = (intptr_t) bhvMario;
    find_image();
    // the build, and where some of its code and data are: another build's object animations
    // can't be trusted
    u32 h = 2166136261u;
    h = fnv(h, build, strlen(build));
    u32 sizes[4] = { sizeof(struct Object), sizeof(struct Animation), sizeof(void *), OBJECT_POOL_CAPACITY };
    h = fnv(h, sizes, sizeof(sizes));
    probe(&h, bhvGoomba);
    probe(&h, bhvBowser);
    probe(&h, bhvYellowCoin);
    probe(&h, bhvStar);
    probe(&h, bhvKoopa);
    probe(&h, bhvBobomb);
    probe(&h, bhvWhompKingBoss);
    probe(&h, blue_fish_seg3_anims_0301C2B0);
    probe(&h, heave_ho_seg5_anims_0501534C);
    probe(&h, piranha_plant_seg6_anims_0601C31C);
    probe(&h, (const void *) geo_switch_anim_state);
    probe(&h, (const void *) geo_update_layer_transparency);
    probe(&h, (const void *) fpv_world_record);
    sFingerprint = h;
    sInited = TRUE;
}

static void put(const void *data, u32 n) {
    if (sOutFull || sOutSize + n > WORLD_MAX) {
        sOutFull = TRUE;
        return;
    }
    memcpy(sOut + sOutSize, data, n);
    sOutSize += n;
}
#define PUT(v) put(&(v), sizeof(v))

static u16 model_of(s32 slot, struct GraphNode *node) {
    if (node == NULL) return NO_SLOT;
    if (sSlotNode[slot] == node && sSlotModel[slot] < MODEL_COUNT && gLoadedGraphNodes[sSlotModel[slot]] == node) {
        return sSlotModel[slot];
    }
    for (u16 i = 0; i < MODEL_COUNT; i++) {
        if (gLoadedGraphNodes[i] == node) {
            sSlotNode[slot] = node;
            sSlotModel[slot] = i;
            return i;
        }
    }
    return NO_SLOT; // drawn by a node of its own (the drone): not the level's
}

// geo functions that read nothing of the object but its anim state and opacity (recorded
// anyway), or follow its prevObj (a puppet has none)
static s32 plain_geo(GraphNodeFunc f) {
    return f == NULL || f == (GraphNodeFunc) geo_switch_anim_state || f == (GraphNodeFunc) geo_update_layer_transparency
           || f == (GraphNodeFunc) geo_switch_area || f == (GraphNodeFunc) geo_update_projectile_pos_from_parent
           || f == (GraphNodeFunc) geo_update_body_rot_from_parent || f == (GraphNodeFunc) geo_update_held_mario_pos
           || f == (GraphNodeFunc) geo_move_mario_part_from_parent;
}

static s32 needs_fields(struct GraphNode *node, s32 depth, s32 *budget) {
    if (node == NULL || depth > 24) return FALSE;
    struct GraphNode *n = node;
    do {
        if (--*budget < 0) return TRUE; // too large to look through: keep it all
        if ((n->type & GRAPH_NODE_TYPE_FUNCTIONAL) && !plain_geo(((struct FnGraphNode *) n)->func)) return TRUE;
        if (n->children && needs_fields(n->children, depth + 1, budget)) return TRUE;
    } while ((n = n->next) != node && n != NULL);
    return FALSE;
}

static s32 model_needs_fields(u16 model) {
    struct GraphNode *node = gLoadedGraphNodes[model];
    if (sRawNode[model] != node) {
        s32 budget = 2048;
        sRawNode[model] = node;
        // the model's root is a single node: look through its children
        sRawNeeded[model] = (u8) ((node->type & GRAPH_NODE_TYPE_FUNCTIONAL && !plain_geo(((struct FnGraphNode *) node)->func))
                                  || needs_fields(node->children, 0, &budget));
    }
    return sRawNeeded[model];
}

static void record_object(struct Object *o, s32 slot, u16 model, s32 isMario) {
    struct GraphNodeObject *g = &o->header.gfx;
    if (sSlotSeen[slot] + 1 != sSeq || sSlotBhv[slot] != o->behavior || o->oTimer < sSlotTimer[slot]) {
        sSlotGen[slot]++;
    }
    sSlotBhv[slot] = o->behavior;
    sSlotTimer[slot] = o->oTimer;
    sSlotSeen[slot] = sSeq;

    u8 bits = 0;
    s32 animOff = 0;
    if (g->scale[0] != 1.0f || g->scale[1] != 1.0f || g->scale[2] != 1.0f) bits |= OB_SCALE;
    struct Animation *anim = g->unk38.curAnim;
    if (isMario) {
        bits |= OB_MARIO;
        if (anim != NULL) bits |= OB_ANIM;
    } else if (anim != NULL
               && (gMarioState == NULL || gMarioState->animation == NULL || anim != gMarioState->animation->targetAnim)) {
        intptr_t off = (intptr_t) anim - sBase;
        if (off >= INT32_MIN && off <= INT32_MAX) {
            bits |= OB_ANIM;
            animOff = (s32) off;
        }
    }
    if (g->throwMatrix != NULL) bits |= OB_THROW;
    if (!isMario && model_needs_fields(model)) bits |= OB_RAW;
    if (g->skipInterpolationTimestamp == gGlobalTimer) bits |= OB_JUMP;

    u16 slot16 = (u16) slot;
    u16 flags = (u16) g->node.flags;
    s16 animState = (s16) o->oAnimState;
    u8 opacity = (u8) o->oOpacity;
    PUT(slot16);
    PUT(model);
    PUT(sSlotGen[slot]);
    PUT(bits);
    PUT(flags);
    put(g->pos, sizeof(f32) * 3);
    put(g->angle, sizeof(s16) * 3);
    PUT(animState);
    PUT(opacity);
    if (bits & OB_SCALE) put(g->scale, sizeof(f32) * 3);
    if (bits & OB_ANIM) {
        s16 frame = g->unk38.animFrame, yTrans = g->unk38.animYTrans;
        s32 accel = g->unk38.animAccel, assist = g->unk38.animFrameAccelAssist;
        PUT(animOff);
        PUT(frame);
        PUT(yTrans);
        PUT(accel);
        PUT(assist);
    }
    if (bits & OB_THROW) {
        for (s32 r = 0; r < 4; r++) put((*g->throwMatrix)[r], sizeof(f32) * 3);
    }
    if (bits & OB_RAW) put(o->rawData.asU32, sizeof(o->rawData.asU32));
}

static s32 sOn; // a replay plays (its world set aside): below

// play_sound (audio/external.c): a sound the game starts, for the next snapshot
void fpv_world_sound(s32 bits, f32 *pos) {
    if (!sInited || sOn || pos == NULL) return;
    // the mod's own clicks and buzzes (launch, recall, the view): not the world's
    if (bits == SOUND_MENU_CAMERA_BUZZ || bits == SOUND_MENU_CHANGE_SELECT || bits == SOUND_MENU_CLICK_FILE_SELECT
        || bits == SOUND_MENU_CAMERA_ZOOM_IN || bits == SOUND_MENU_CAMERA_ZOOM_OUT) {
        return;
    }
    u16 slot = NO_SLOT;
    const u8 *p = (const u8 *) pos, *pool = (const u8 *) gObjectPool;
    if (p >= pool && p < pool + sizeof(struct Object) * OBJECT_POOL_CAPACITY) {
        slot = (u16) ((p - pool) / sizeof(struct Object));
        // the drone and the ghost (models of their own): libfpv's recorded impacts make their sounds
        struct GraphNode *node = gObjectPool[slot].header.gfx.sharedChild;
        if (node != NULL && model_of(slot, node) == NO_SLOT) return;
    }
    if (sSoundCount[0] >= MAX_SOUNDS) return;
    sSoundTimer[sSoundCount[0]] = gGlobalTimer;
    struct WSound *w = &sSounds[0][sSoundCount[0]++];
    w->bits = bits;
    w->slot = slot;
    w->flags = pos == gDefaultSoundArgs ? S_CENTRE : 0;
    w->age = 0;
    memcpy(w->pos, pos, sizeof(w->pos));
}

void fpv_world_record(double simTime, s32 radio) {
    if (!sInited || gCurrentArea == NULL || gLoadedGraphNodes == NULL) return;
    struct MarioState *m = gMarioState;
    struct Object *mario = gMarioObject;
    s8 area = gCurrentArea->index;
    sOutSize = 0;
    sOutFull = FALSE;
    sSeq++;

    u16 version = WORLD_VERSION;
    u16 flags = 0;
    if (mario != NULL && m != NULL && m->marioObj == mario && m->marioBodyState != NULL) flags |= W_MARIO;
    if (radio) flags |= W_RADIO;
    s16 level = gCurrLevelNum, area16 = area;
    PUT(version);
    PUT(sFingerprint);
    PUT(sSeq);
    PUT(simTime);
    PUT(level);
    PUT(area16);
    PUT(flags);
    s16 hud[7] = { gHudDisplay.lives, gHudDisplay.coins, gHudDisplay.stars, gHudDisplay.wedges,
                   gHudDisplay.keys,  gHudDisplay.flags, (s16) gHudDisplay.timer };
    put(hud, sizeof(hud));
    u8 regions = 0;
    if (gEnvironmentRegions != NULL && gEnvironmentRegions[0] > 0) {
        regions = gEnvironmentRegions[0] > MAX_REGIONS ? MAX_REGIONS : (u8) gEnvironmentRegions[0];
    }
    PUT(regions);
    for (s32 i = 0; i < regions; i++) PUT(gEnvironmentRegions[i * 6 + 6]);
    put(gEnvironmentLevels, sizeof(s32) * 3);
    if (flags & W_MARIO) {
        struct MarioBodyState *b = m->marioBodyState;
        s16 animID = mario->header.gfx.unk38.animID, yTrans = mario->header.gfx.unk38.animYTrans;
        u16 held = NO_SLOT;
        if (m->heldObj != NULL) held = (u16) (m->heldObj - gObjectPool);
        PUT(animID);
        PUT(yTrans);
        PUT(m->action);
        PUT(b->capState);
        PUT(b->eyeState);
        PUT(b->handState);
        PUT(b->wingFlutter);
        PUT(b->modelState);
        PUT(b->grabPos);
        PUT(b->punchState);
        put(b->torsoAngle, sizeof(s16) * 3);
        put(b->headAngle, sizeof(s16) * 3);
        put(b->heldObjLastPosition, sizeof(f32) * 3);
        PUT(held);
    }
    // the sounds of this game frame and of the ones before (a fast replay skips frames). Older
    // ones were started while no flight was recorded (the pause menu, before the launch)
    u8 kept = 0;
    for (u8 i = 0; i < sSoundCount[0]; i++) {
        if (gGlobalTimer - sSoundTimer[i] <= 1) sSounds[0][kept++] = sSounds[0][i];
    }
    sSoundCount[0] = kept;
    u8 sounds = 0;
    for (s32 a = 0; a < SOUND_FRAMES; a++) sounds += sSoundCount[a];
    PUT(sounds);
    for (s32 a = 0; a < SOUND_FRAMES; a++) {
        for (u8 i = 0; i < sSoundCount[a]; i++) {
            struct WSound *w = &sSounds[a][i];
            u8 age = (u8) a;
            PUT(w->bits);
            PUT(w->slot);
            PUT(w->flags);
            PUT(age);
            put(w->pos, sizeof(w->pos));
        }
    }
    for (s32 a = SOUND_FRAMES - 1; a > 0; a--) {
        memcpy(sSounds[a], sSounds[a - 1], sizeof(sSounds[a]));
        sSoundCount[a] = sSoundCount[a - 1];
    }
    sSoundCount[0] = 0;

    u32 countAt = sOutSize;
    u16 count = 0;
    PUT(count);

    struct Object *held = m != NULL ? m->heldObj : NULL;
    for (s32 i = 0; i < OBJECT_POOL_CAPACITY && !sOutFull; i++) {
        struct Object *o = &gObjectPool[i];
        if (o->activeFlags == ACTIVE_FLAG_DEACTIVATED) continue;
        struct GraphNodeObject *g = &o->header.gfx;
        // what the scene draws (held objects are drawn in Mario's hands)
        s32 drawn = (g->node.flags & GRAPH_RENDER_ACTIVE) && !(g->node.flags & GRAPH_RENDER_INVISIBLE);
        if (!drawn && o != held) continue;
        if (g->unk18 != area) continue;
        u16 model = model_of(i, g->sharedChild);
        if (model == NO_SLOT) continue;
        u32 before = sOutSize;
        record_object(o, i, model, o == mario);
        if (sOutFull) {
            sOutSize = before; // full: the rest is left out
            break;
        }
        count++;
    }
    memcpy(sOut + countAt, &count, sizeof(count));
    fpv_record_host_data(WORLD_TAG, sOut, sOutSize);
}

// --- replay ------------------------------------------------------------------------------------

static struct WSnap sSnaps[3];
static struct WSnap *sCur = NULL, *sPrev = NULL, *sNext = &sSnaps[2];
static s16 sPrevIndex[OBJECT_POOL_CAPACITY]; // the slot's object in sPrev, -1: none

// the live world, set aside while the recorded one is drawn
static s32 sShown; // the recorded objects are in the pool now
static struct Object *sBackupPool;
static struct MarioState sBackupMario;
static struct MarioBodyState sBackupBody;
static struct HudDisplay sBackupHud;
static s16 sBackupRegions[MAX_REGIONS];
static s32 sBackupLevels[20];
static struct GraphNode *sBackupChildren;
static s16 sBackupLevel, sBackupArea;
static s32 sRadio;

// the puppets: which recorded object each pool slot shows, and since when
static u32 sFrameStamp;
static u32 sPupShown[OBJECT_POOL_CAPACITY]; // sFrameStamp it was last drawn
static u32 sPupKey[OBJECT_POOL_CAPACITY];   // the recorded slot, its generation and model
static u16 sAssigned[OBJECT_POOL_CAPACITY]; // a recorded slot's pool slot, when not its own
static u32 sClaimed[OBJECT_POOL_CAPACITY], sWanted[OBJECT_POOL_CAPACITY], sReserved[OBJECT_POOL_CAPACITY];
static u16 sShownIn[OBJECT_POOL_CAPACITY];   // a recorded slot's pool slot this frame...
static u32 sShownStamp[OBJECT_POOL_CAPACITY]; // ...when this is sFrameStamp
// the sounds: the last recorded game frame whose sounds were started, and where the ones
// without an object to follow are heard from (the audio engine keeps reading the position)
static u32 sSoundSeq;
static s32 sSoundSeqValid;
static f32 sSoundPos[MAX_SOUNDS * SOUND_FRAMES][3];
static u32 sSoundPosNext;
static u32 sSoundsPlayed; // all a replay started, for the self test

static s32 get(const u8 **p, const u8 *end, void *out, u32 n) {
    if ((u32) (end - *p) < n) return FALSE;
    memcpy(out, *p, n);
    *p += n;
    return TRUE;
}
#define GET(v) get(&p, end, &(v), sizeof(v))

static s32 parse(struct WSnap *s) {
    const u8 *p = s->buf, *end = s->buf + s->size;
    u16 version;
    if (!GET(version) || version < 1 || version > WORLD_VERSION) return FALSE;
    if (!GET(s->fingerprint) || !GET(s->seq) || !GET(s->simTime) || !GET(s->level) || !GET(s->area) || !GET(s->flags)
        || !get(&p, end, s->hud, sizeof(s->hud)) || !GET(s->regionCount)) {
        return FALSE;
    }
    if (s->regionCount > MAX_REGIONS || !get(&p, end, s->regions, sizeof(s16) * s->regionCount)
        || !get(&p, end, s->envLevels, sizeof(s->envLevels))) {
        return FALSE;
    }
    if (s->flags & W_MARIO) {
        struct MarioBodyState *b = &s->body;
        memset(b, 0, sizeof(*b));
        if (!GET(s->marioAnimID) || !GET(s->marioAnimYTrans) || !GET(s->marioAction) || !GET(b->capState)
            || !GET(b->eyeState) || !GET(b->handState) || !GET(b->wingFlutter) || !GET(b->modelState)
            || !GET(b->grabPos) || !GET(b->punchState) || !get(&p, end, b->torsoAngle, sizeof(s16) * 3)
            || !get(&p, end, b->headAngle, sizeof(s16) * 3) || !get(&p, end, b->heldObjLastPosition, sizeof(f32) * 3)
            || !GET(s->heldSlot)) {
            return FALSE;
        }
        b->action = s->marioAction;
    }
    s->soundCount = 0;
    if (version >= 2) {
        if (!GET(s->soundCount) || s->soundCount > MAX_SOUNDS * SOUND_FRAMES) return FALSE;
        for (u8 i = 0; i < s->soundCount; i++) {
            struct WSound *w = &s->sound[i];
            if (!GET(w->bits) || !GET(w->slot) || !GET(w->flags) || !GET(w->age) || !get(&p, end, w->pos, sizeof(w->pos))) {
                return FALSE;
            }
        }
    }
    if (!GET(s->count) || s->count > OBJECT_POOL_CAPACITY) return FALSE;
    for (u16 i = 0; i < s->count; i++) {
        struct WObj *w = &s->obj[i];
        if (!GET(w->slot) || !GET(w->model) || !GET(w->gen) || !GET(w->bits) || !GET(w->flags)
            || !get(&p, end, w->pos, sizeof(w->pos)) || !get(&p, end, w->angle, sizeof(w->angle))
            || !GET(w->animState) || !GET(w->opacity)) {
            return FALSE;
        }
        if (w->slot >= OBJECT_POOL_CAPACITY || w->model >= MODEL_COUNT) return FALSE;
        w->scale[0] = w->scale[1] = w->scale[2] = 1.0f;
        if ((w->bits & OB_SCALE) && !get(&p, end, w->scale, sizeof(w->scale))) return FALSE;
        if ((w->bits & OB_ANIM)
            && (!GET(w->animOff) || !GET(w->animFrame) || !GET(w->animYTrans) || !GET(w->animAccel)
                || !GET(w->animAssist))) {
            return FALSE;
        }
        if (w->bits & OB_THROW) {
            for (s32 r = 0; r < 4; r++) {
                if (!get(&p, end, w->m[r], sizeof(f32) * 3)) return FALSE;
            }
        }
        w->raw = NULL;
        if (w->bits & OB_RAW) {
            if ((u32) (end - p) < sizeof(((struct Object *) 0)->rawData.asU32)) return FALSE;
            w->raw = p;
            p += sizeof(((struct Object *) 0)->rawData.asU32);
        }
    }
    return TRUE;
}

static void load_mario_anim(struct MarioState *m, s16 id) {
    struct Animation *t = m->animation->targetAnim;
    if (id < 0) return;
    if (load_patchable_table(m->animation, (u32) id)) {
        // as set_mario_animation does with a freshly loaded one
        t->values = (void *) VIRTUAL_TO_PHYSICAL((u8 *) t + (uintptr_t) t->values);
        t->index = (void *) VIRTUAL_TO_PHYSICAL((u8 *) t + (uintptr_t) t->index);
    }
}

static s32 begin(void) {
    if (gCurrentArea == NULL || gMarioState == NULL || gMarioObject == NULL || gMarioState->marioBodyState == NULL
        || gMarioState->animation == NULL) {
        return FALSE;
    }
    if (sBackupPool == NULL) sBackupPool = malloc(sizeof(struct Object) * OBJECT_POOL_CAPACITY);
    if (sBackupPool == NULL) return FALSE;
    memcpy(sBackupPool, gObjectPool, sizeof(struct Object) * OBJECT_POOL_CAPACITY);
    sBackupMario = *gMarioState;
    sBackupBody = *gMarioState->marioBodyState;
    sBackupHud = gHudDisplay;
    if (gEnvironmentRegions != NULL) {
        for (s32 i = 0; i < gEnvironmentRegions[0] && i < MAX_REGIONS; i++) {
            sBackupRegions[i] = gEnvironmentRegions[i * 6 + 6];
        }
    }
    memcpy(sBackupLevels, gEnvironmentLevels, sizeof(sBackupLevels));
    sBackupChildren = gObjParentGraphNode.children;
    sBackupLevel = gCurrLevelNum;
    sBackupArea = gCurrentArea->index;
    sCur = sPrev = NULL;
    sOn = TRUE;
    sShown = FALSE;
    sSoundSeqValid = FALSE; // the first frame shown starts no sounds: they began before it
    sRadio = FALSE;
    return TRUE;
}

// the live world back in the pool (the replay goes on, or is over)
static void restore(void) {
    if (!sShown) return;
    sShown = FALSE;
    sRadio = FALSE;
    // a level or area change can't happen while the game is held; if it did, its objects are
    // the new level's and nothing of the old one goes back
    if (gCurrLevelNum != sBackupLevel || gCurrentArea == NULL || gCurrentArea->index != sBackupArea) return;
    memcpy(gObjectPool, sBackupPool, sizeof(struct Object) * OBJECT_POOL_CAPACITY);
    *gMarioState->marioBodyState = sBackupBody;
    *gMarioState = sBackupMario;
    gHudDisplay = sBackupHud;
    if (gEnvironmentRegions != NULL) {
        for (s32 i = 0; i < gEnvironmentRegions[0] && i < MAX_REGIONS; i++) {
            gEnvironmentRegions[i * 6 + 6] = sBackupRegions[i];
        }
    }
    memcpy(gEnvironmentLevels, sBackupLevels, sizeof(sBackupLevels));
    gObjParentGraphNode.children = sBackupChildren;
    // his animation buffer held the recorded ones: his own again
    struct Object *mario = gMarioObject;
    if (mario != NULL && gMarioState->animation != NULL) {
        gMarioState->animation->currentAnimAddr = NULL;
        load_mario_anim(gMarioState, mario->header.gfx.unk38.animID);
    }
    for (s32 i = 0; i < OBJECT_POOL_CAPACITY; i++) {
        // no frame blended from the recording's last
        gObjectPool[i].header.gfx.skipInterpolationTimestamp = gGlobalTimer;
    }
}

void fpv_world_replay_end(void) {
    if (!sOn) return;
    restore();
    sOn = FALSE;
    sCur = sPrev = NULL;
}

s32 fpv_world_replaying(void) {
    return sOn && sShown;
}

s32 fpv_world_replay_radio(void) {
    return sOn && sShown && sRadio;
}

static struct WSnap *spare(void) {
    for (s32 i = 0; i < 3; i++) {
        if (&sSnaps[i] != sCur && &sSnaps[i] != sPrev) return &sSnaps[i];
    }
    return &sSnaps[0];
}

// the recorded game frame at the replay's time: FALSE when there is none
static s32 fetch(void) {
    sNext = spare();
    u32 n = fpv_replay_host_data(NULL, 0, WORLD_TAG, sNext->buf, sizeof(sNext->buf));
    if (n == 0 || n > sizeof(sNext->buf)) return FALSE;
    sNext->size = n;
    if (sCur != NULL && n >= 2 + 4 + 4) {
        u32 seq;
        memcpy(&seq, sNext->buf + 2 + 4, sizeof(seq));
        if (seq == sCur->seq) return TRUE; // the same game frame
    }
    if (!parse(sNext)) return FALSE;
    if (sCur != NULL && sNext->seq == sCur->seq + 1) {
        sPrev = sCur;
        for (s32 i = 0; i < OBJECT_POOL_CAPACITY; i++) sPrevIndex[i] = -1;
        for (u16 i = 0; i < sPrev->count; i++) sPrevIndex[sPrev->obj[i].slot] = (s16) i;
    } else {
        sPrev = NULL; // a jump (a seek, the start): nothing to blend from
    }
    sCur = sNext;
    return TRUE;
}

static f32 lerpf(f32 a, f32 b, f32 t) {
    return a + (b - a) * t;
}

static s16 lerps(s16 a, s16 b, f32 t) {
    return (s16) (a + (s16) (b - a) * t);
}

static struct Animation *object_anim(const struct WObj *w) {
    if (!(w->bits & OB_ANIM) || sCur->fingerprint != sFingerprint) return NULL;
    struct Animation *a = (struct Animation *) (sBase + (intptr_t) w->animOff);
    if (!in_image(a, sizeof(*a)) || !in_image(a->values, sizeof(s16)) || !in_image(a->index, sizeof(u16) * 6)) {
        return NULL;
    }
    return a;
}

// the pool slot showing recorded object w: its own, Mario's for Mario, another for one whose
// own slot is taken by a live object that stays (the drone) or by Mario
static u16 pool_slot(const struct WObj *w, s32 marioSlot) {
    if ((w->bits & OB_MARIO) && marioSlot >= 0) return (u16) marioSlot;
    if (sClaimed[w->slot] != sFrameStamp && sReserved[w->slot] != sFrameStamp) return w->slot;
    u16 s = sAssigned[w->slot];
    if (s < OBJECT_POOL_CAPACITY && sClaimed[s] != sFrameStamp && sReserved[s] != sFrameStamp
        && sWanted[s] != sFrameStamp) {
        return s;
    }
    for (s32 i = OBJECT_POOL_CAPACITY - 1; i >= 0; i--) {
        if (sClaimed[i] != sFrameStamp && sReserved[i] != sFrameStamp && sWanted[i] != sFrameStamp) {
            sAssigned[w->slot] = (u16) i;
            return (u16) i;
        }
    }
    return NO_SLOT;
}

static void link_node(struct GraphNode *n, struct GraphNode **first, struct GraphNode **last) {
    n->parent = &gObjParentGraphNode;
    if (*first == NULL) {
        *first = n;
    } else {
        (*last)->next = n;
        n->prev = *last;
    }
    *last = n;
}

static void show(f32 t, struct Object **keep) {
    struct WSnap *s = sCur;
    struct MarioState *m = gMarioState;
    s32 marioSlot = (s->flags & W_MARIO) && gMarioObject != NULL ? (s32) (gMarioObject - gObjectPool) : -1;
    s32 jumped = sPrev == NULL;
    sFrameStamp++;
    if (sFrameStamp == 0) sFrameStamp = 1;
    for (struct Object **k = keep; k != NULL && *k != NULL; k++) sReserved[*k - gObjectPool] = sFrameStamp;
    if (marioSlot >= 0) sReserved[marioSlot] = sFrameStamp;
    for (u16 i = 0; i < s->count; i++) {
        if (!(s->obj[i].bits & OB_MARIO)) sWanted[s->obj[i].slot] = sFrameStamp;
    }

    s16 animMario = -1;
    struct GraphNode *first = NULL, *last = NULL;
    u16 heldPool = NO_SLOT;
    for (u16 i = 0; i < s->count; i++) {
        const struct WObj *w = &s->obj[i];
        if ((w->bits & OB_MARIO) && marioSlot < 0) continue;
        if (gLoadedGraphNodes[w->model] == NULL) continue;
        u16 ps = pool_slot(w, marioSlot);
        if (ps == NO_SLOT) continue;
        sClaimed[ps] = sFrameStamp;
        sShownIn[w->slot] = ps;
        sShownStamp[w->slot] = sFrameStamp;
        if (w->slot == s->heldSlot) heldPool = ps;
        struct Object *o = &gObjectPool[ps];
        struct GraphNodeObject *g = &o->header.gfx;

        // blended with the game frame before in slow motion
        const struct WObj *pw = NULL;
        if (sPrev != NULL && t < 1.0f && sPrevIndex[w->slot] >= 0) {
            pw = &sPrev->obj[sPrevIndex[w->slot]];
            if (pw->gen != w->gen || pw->model != w->model || (w->bits & OB_JUMP)) pw = NULL;
        }
        u32 key = ((u32) w->slot << 16) | ((u32) w->gen << 8) | (w->model & 0xFF);
        s32 fresh = jumped || sPupShown[ps] + 1 != sFrameStamp || sPupKey[ps] != key || (w->bits & OB_JUMP);
        sPupKey[ps] = key;
        sPupShown[ps] = sFrameStamp;

        if (w->raw != NULL && ps != marioSlot) memcpy(o->rawData.asU32, w->raw, sizeof(o->rawData.asU32));
        g->node.type = GRAPH_NODE_TYPE_OBJECT;
        g->node.flags = (s16) w->flags;
        g->node.children = NULL;
        g->sharedChild = gLoadedGraphNodes[w->model];
        g->unk18 = gCurrentArea->index;
        for (s32 k = 0; k < 3; k++) {
            g->pos[k] = pw ? lerpf(pw->pos[k], w->pos[k], t) : w->pos[k];
            g->angle[k] = pw ? lerps(pw->angle[k], w->angle[k], t) : w->angle[k];
            g->scale[k] = pw ? lerpf(pw->scale[k], w->scale[k], t) : w->scale[k];
        }
        if (w->bits & OB_THROW) {
            for (s32 r = 0; r < 4; r++) {
                for (s32 c = 0; c < 3; c++) o->transform[r][c] = pw && (pw->bits & OB_THROW) ? lerpf(pw->m[r][c], w->m[r][c], t) : w->m[r][c];
                o->transform[r][3] = r == 3 ? 1.0f : 0.0f;
            }
            g->throwMatrix = &o->transform;
        } else {
            g->throwMatrix = NULL;
        }
        // what a puppet's geo functions may follow (a part of it to move, a platform): nothing
        o->prevObj = NULL;
        o->platform = NULL;
        if (ps != marioSlot) {
            o->parentObj = o;
            o->activeFlags = ACTIVE_FLAG_ACTIVE;
            if (w->raw == NULL) {
                o->oFaceAnglePitch = g->angle[0];
                o->oFaceAngleYaw = g->angle[1];
                o->oFaceAngleRoll = g->angle[2];
            }
        }
        o->oAnimState = w->animState;
        o->oOpacity = w->opacity;

        struct Animation *anim = NULL;
        if (ps == marioSlot) {
            if (w->bits & OB_ANIM) {
                load_mario_anim(m, s->marioAnimID);
                anim = m->animation->targetAnim;
                animMario = s->marioAnimID;
            }
        } else {
            anim = object_anim(w);
        }
        g->unk38.curAnim = anim;
        if (anim != NULL) {
            g->unk38.animID = ps == marioSlot ? animMario : 0;
            g->unk38.animFrame = w->animFrame;
            g->unk38.animYTrans = ps == marioSlot ? s->marioAnimYTrans : w->animYTrans;
            g->unk38.animAccel = w->animAccel;
            g->unk38.animFrameAccelAssist = w->animAssist;
            // the scene graph moves the frame on once, as it did when this was drawn live
            g->unk38.animTimer = (u16) (gAreaUpdateCounter - 1);
        } else {
            g->node.flags &= ~GRAPH_RENDER_HAS_ANIMATION;
        }
        if (fresh) {
            g->skipInterpolationTimestamp = gGlobalTimer;
            g->unk38.prevAnimFrameTimestamp = 0;
        }
        link_node(&g->node, &first, &last);
    }
    for (struct Object **k = keep; k != NULL && *k != NULL; k++) link_node(&(*k)->header.gfx.node, &first, &last);
    if (first != NULL) {
        first->prev = last;
        last->next = first;
    }
    gObjParentGraphNode.children = first;

    if (marioSlot >= 0) {
        *m->marioBodyState = s->body;
        m->action = s->marioAction;
        m->heldObj = heldPool != NO_SLOT ? &gObjectPool[heldPool] : NULL;
    }
    sRadio = (s->flags & W_RADIO) != 0;
    gHudDisplay.lives = s->hud[0];
    gHudDisplay.coins = s->hud[1];
    gHudDisplay.stars = s->hud[2];
    gHudDisplay.wedges = s->hud[3];
    gHudDisplay.keys = s->hud[4];
    gHudDisplay.flags = s->hud[5];
    gHudDisplay.timer = (u16) s->hud[6];
    if (gEnvironmentRegions != NULL && gEnvironmentRegions[0] == s->regionCount) {
        for (s32 i = 0; i < s->regionCount; i++) gEnvironmentRegions[i * 6 + 6] = s->regions[i];
    }
    memcpy(gEnvironmentLevels, s->envLevels, sizeof(s->envLevels));
    sShown = TRUE;
}

// The sounds of the recorded game frames the replay has just moved on to (up to SOUND_FRAMES at
// once, in fast forward); none on a seek, a jump back or while it holds on one frame
static void play_sounds(void) {
    struct WSnap *s = sCur;
    u32 moved = s->seq - sSoundSeq;
    s32 play = sSoundSeqValid && moved >= 1 && moved <= SOUND_FRAMES;
    sSoundSeq = s->seq;
    sSoundSeqValid = TRUE;
    if (!play) return;
    for (u8 i = 0; i < s->soundCount; i++) {
        const struct WSound *w = &s->sound[i];
        if (w->age >= moved) continue; // started already, with the frame it was recorded in
        f32 *pos;
        if (w->flags & S_CENTRE) {
            pos = gDefaultSoundArgs;
        } else if (w->slot < OBJECT_POOL_CAPACITY && sShownStamp[w->slot] == sFrameStamp) {
            // from the object drawn there: it follows it, as live
            pos = gObjectPool[sShownIn[w->slot]].header.gfx.cameraToObject;
        } else {
            // where it was (an object gone with its sound: a coin collected, an enemy defeated)
            pos = sSoundPos[sSoundPosNext++ % (MAX_SOUNDS * SOUND_FRAMES)];
            memcpy(pos, w->pos, sizeof(w->pos));
        }
        play_sound(w->bits, pos);
        sSoundsPlayed++;
    }
}

u32 fpv_world_replay_sounds(void) {
    return sSoundsPlayed;
}

s32 fpv_world_replay(double simTime, float speed, struct Object **keep) {
    if (!sInited) return FPV_WORLD_NONE;
    if (!sOn && !begin()) return FPV_WORLD_NONE;
    if (!fetch()) {
        restore();
        return FPV_WORLD_NONE;
    }
    if (sCur->level != gCurrLevelNum || gCurrentArea == NULL || sCur->area != gCurrentArea->index) {
        restore();
        return FPV_WORLD_ELSEWHERE;
    }
    // The live game drew the world a game frame behind its logic, blending the last two game
    // frames; the scene graph blends these the same way. In slow motion several game frames
    // fall between two recorded ones: blend those too, at the time this one will be drawn.
    f32 t = 1.0f;
    if (sPrev != NULL && sCur->simTime > sPrev->simTime) {
        if (speed < 0.0f) speed = 0.0f;
        double x = simTime + speed * GAME_FRAME;
        double f = (x - sCur->simTime) / (sCur->simTime - sPrev->simTime);
        t = f < 0.0 ? 0.0f : f > 1.0 ? 1.0f : (f32) f;
    }
    show(t, keep);
    play_sounds();
    return FPV_WORLD_SHOWN;
}

const char *fpv_world_level_name(s16 level) {
    switch (level) {
        case LEVEL_CASTLE_GROUNDS: return "Castle Grounds";
        case LEVEL_CASTLE: return "Inside the Castle";
        case LEVEL_CASTLE_COURTYARD: return "Castle Courtyard";
        case LEVEL_BOB: return "Bob-omb Battlefield";
        case LEVEL_WF: return "Whomp's Fortress";
        case LEVEL_JRB: return "Jolly Roger Bay";
        case LEVEL_CCM: return "Cool, Cool Mountain";
        case LEVEL_BBH: return "Big Boo's Haunt";
        case LEVEL_HMC: return "Hazy Maze Cave";
        case LEVEL_LLL: return "Lethal Lava Land";
        case LEVEL_SSL: return "Shifting Sand Land";
        case LEVEL_DDD: return "Dire, Dire Docks";
        case LEVEL_SL: return "Snowman's Land";
        case LEVEL_WDW: return "Wet-Dry World";
        case LEVEL_TTM: return "Tall, Tall Mountain";
        case LEVEL_THI: return "Tiny-Huge Island";
        case LEVEL_TTC: return "Tick Tock Clock";
        case LEVEL_RR: return "Rainbow Ride";
        case LEVEL_BITDW: return "Bowser in the Dark World";
        case LEVEL_BITFS: return "Bowser in the Fire Sea";
        case LEVEL_BITS: return "Bowser in the Sky";
        case LEVEL_BOWSER_1: return "Bowser in the Dark World (arena)";
        case LEVEL_BOWSER_2: return "Bowser in the Fire Sea (arena)";
        case LEVEL_BOWSER_3: return "Bowser in the Sky (arena)";
        case LEVEL_PSS: return "The Princess's Secret Slide";
        case LEVEL_COTMC: return "Cavern of the Metal Cap";
        case LEVEL_TOTWC: return "Tower of the Wing Cap";
        case LEVEL_VCUTM: return "Vanish Cap under the Moat";
        case LEVEL_WMOTR: return "Wing Mario over the Rainbow";
        case LEVEL_SA: return "The Secret Aquarium";
        case LEVEL_ENDING: return "Ending";
        default: return "";
    }
}

#endif // FPV_DRONE
