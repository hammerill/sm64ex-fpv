#ifndef FPV_WORLD_H
#define FPV_WORLD_H

// The world in libfpv's flight recordings (libfpv docs/INTEGRATION.md, "Replays"): every game
// frame of a live flight hands libfpv what the game draws (each object's model, pose,
// animation and look, Mario's body, the water levels, the HUD and the sound effects it starts)
// with fpv_record_host_data.
// While a replay plays, the game's logic holds still and the scene graph draws that recorded
// world instead of the live one, which comes back untouched when the replay stops.

#include "types.h"

#ifdef FPV_DRONE

// once, after fpv_global_init: `build` names this build (recordings of another one keep
// their objects' poses but not their animations)
void fpv_world_init(const char *build);

// play_sound: a sound effect the game starts, recorded with the next snapshot (a replay
// starts it again from what made it)
void fpv_world_sound(s32 soundBits, f32 *pos);

// a live game frame of the flight, after its logic and before the next fpv_drone_tick.
// radio: the radio is drawn in Mario's hands
void fpv_world_record(double simTime, s32 radio);

enum FpvWorldStatus {
    FPV_WORLD_SHOWN,     // the recorded world is drawn
    FPV_WORLD_NONE,      // the recording has no world (an older one): the live world, held
    FPV_WORLD_ELSEWHERE, // flown in another level or area: the live world, held
};

// while a replay plays, once per game frame: draws the world as recorded at the replay's
// simulated time (frame.sim_time). speed: the replay's (slow motion blends the recorded game
// frames). keep: live objects that stay in the scene (the drone), NULL-terminated
s32 fpv_world_replay(double simTime, float speed, struct Object **keep);
// the replay is over: the live world back as it was. Also safe when no replay drew it
void fpv_world_replay_end(void);
// the recorded world is drawn now
s32 fpv_world_replaying(void);
// in a replay: the radio was drawn in Mario's hands
s32 fpv_world_replay_radio(void);
// the sounds replays have started (the self test)
u32 fpv_world_replay_sounds(void);
// the level (course) name for the flights list
const char *fpv_world_level_name(s16 level);

#endif // FPV_DRONE
#endif // FPV_WORLD_H
