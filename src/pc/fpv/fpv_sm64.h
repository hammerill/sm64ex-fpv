#ifndef FPV_SM64_H
#define FPV_SM64_H

// FPV drone mode: Mario deploys a Betaflight-flown quadcopter (libfpv) and
// stands still as its pilot while the player flies it.

#include <PR/ultratypes.h>
#include <PR/os_cont.h>
#include "types.h"

#ifdef FPV_DRONE

void fpv_sm64_init(void);
void fpv_sm64_shutdown(void);

// controller_entry_point: drone buttons, and blocks Mario's input while flying
void fpv_sm64_filter_pad(OSContPad *pad);
// level_update (PLAY_MODE_NORMAL), once per game frame
void fpv_sm64_update(void);
// level_update, first in a game frame of PLAY_MODE_NORMAL: a flight replay plays (libfpv's
// F8 > Replay), so the game's logic holds still this frame; fpv_sm64_update then draws the
// level as it was recorded. The live world is back once it returns FALSE again.
s32 fpv_sm64_replay_frozen(void);
// pc_main, before drawing each displayed frame: simulates the flight up to now
void fpv_sm64_frame_tick(void);
// surface_load
void fpv_sm64_terrain_loaded(void);
void fpv_sm64_object_collision_loaded(struct Object *obj, Mat4 transform);

s32 fpv_sm64_is_active(void);
// the drone is flown from its views (not the pilot view, F, where Mario is the player's)
s32 fpv_sm64_piloting(void);
// ACT_FPV_PILOTING: the piloting pose (radio in hand, watching the drone) while the radio is in
// use and the player has the pose on; otherwise Mario idles as usual
s32 fpv_sm64_pilot_posed(void);
// ACT_FPV_PILOTING, once per game frame: Mario watches the drone and leans with the sticks
void fpv_sm64_pilot_pose(struct MarioState *m);
// mario_misc: the radio drawn in Mario's hands while piloting, or NULL
struct Object *fpv_sm64_radio_object(void);
// the FPV camera (with its Betaflight OSD) is on screen
s32 fpv_sm64_osd_visible(void);
// the pilot's OSD disable switch is on in the FPV view, or the feed is lost after the blast:
// no game UI over the video
s32 fpv_sm64_ui_hidden(void);
// any drone camera (FPV, chase, line of sight) is on screen
s32 fpv_sm64_camera_active(void);
// distance used for object drawing/collision culling: the closer of Mario and the drone
f32 fpv_sm64_cull_distance(struct Object *obj, f32 marioDist);
// room selection follows the drone; returns TRUE and the position when flying
s32 fpv_sm64_room_position(Vec3f pos);
// cur_obj_update: with the drone far from Mario, his object stands in at the drone while obj
// updates (it spawns, shows and aims by him), as gtaiv-fpv moves Niko with the drone
void fpv_sm64_anchor_begin(struct Object *obj);
void fpv_sm64_anchor_end(void);
// the current object sees the stand-in (nobody talks to it)
s32 fpv_sm64_anchored(void);

// rendering_graph_node: replaces the game camera while a drone camera is active
s32 fpv_sm64_view_matrix(Mat4 view, Vec3f pos, Vec3f focus);
s32 fpv_sm64_view_frustum(f32 *fov, s16 *near);
// skybox: a sphere around the camera instead of the scrolling backdrop (handles roll and flips)
s32 fpv_sm64_view_rotation(Mat4 rot, f32 *fov);
// frame interpolation: the drone object, and its live world transform
s32 fpv_sm64_is_drone_object(struct Object *obj);
s32 fpv_sm64_drone_pose(Mat4 pose);
// mario_misc's mirror: the drone's reflection in a mirror at x = mirrorX (its model and transform),
// shown from every camera, the drone's own included (on board the drone is only hidden from its
// own camera's direct view). FALSE: nothing to reflect.
s32 fpv_sm64_mirror_drone(f32 mirrorX, Mat4 out, struct GraphNode **model);

// gfx_pc (renderer thread = main thread): after the 3D scene, and at the end of the frame
void fpv_sm64_gfx_scene_done(int width, int height);
#ifdef TARGET_VITA
// before the frame's clear: the goggles' scene goes into a texture for the lens
void fpv_sm64_gfx_frame_begin(int width, int height);
#endif
void fpv_sm64_gfx_frame_done(int width, int height);

// pc_main: adds motor sound to the game's 32 kHz stereo output
void fpv_sm64_mix_audio(s16 *samples, u32 frames);

// rendering_graph_node: the object at `world` as heard by the game's sounds (camera space), when
// they are heard from the pilot instead of the camera
s32 fpv_sm64_ear_position(Vec3f world, Vec3f out);
// cur_obj_spawn_strong_wind_particles: a Fwoosh or the snowman blows this game frame
void fpv_sm64_wind_gust(struct Object *obj, f32 relX, f32 relY, f32 relZ);

// window events (keys forwarded as libfpv key codes, see libfpv.h fpv_key)
void fpv_sm64_key(int fpvKey, int down);
s32 fpv_sm64_wants_keys(void);
// x, y: the pointer; dx, dy: its motion, which turns a replay's free camera while it has the mouse
void fpv_sm64_mouse_move(float x, float y, float dx, float dy);
void fpv_sm64_mouse_button(int button, int down);
void fpv_sm64_mouse_wheel(float dx, float dy);
void fpv_sm64_text(const char *utf8);

// display list marker emitted between the 3D scene and the HUD
#define FPV_GFX_SCENE_DONE_TAG 0x46505631 /* 'FPV1' */

#endif // FPV_DRONE
#endif // FPV_SM64_H
