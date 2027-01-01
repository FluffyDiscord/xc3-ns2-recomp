// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA Reflex 2 Frame Warp ([dlss] frame_gen = framewarp): what the game module hands the runtime so the shown picture turns with
// the camera input made after the game drew it (src/gfx/extras/framewarp.h).
#pragma once

#include <cstdint>

namespace nxrt::extras {

bool framewarp_requested();   // [dlss] frame_gen = framewarp (DLSS Frame Generation is then off)
bool framegen_requested();    // [dlss] frame_gen = a frame generation mode (1, 3); not Frame Warp

struct FrameWarpTurn {
    float yaw = 0.0f, pitch = 0.0f;
};

// The orbit camera as the game turns it from the stick: yaw += yaw_per_second * curve(x) * seconds, curve(v) = sign(v)(1 - cos(|v| pi/2)),
// pitch the same with y, clamped to [pitch_min, pitch_max]. Angles in radians: a larger yaw is a larger atan2(x, z) of eye - pivot, a
// larger pitch a higher eye. A rate of 0 is not known yet: that axis does not turn.
struct FrameWarpOrbit {
    float pivot[3] = {};
    float yaw = 0.0f, pitch = 0.0f;
    float pitch_min = 0.0f, pitch_max = 0.0f;
    float yaw_per_second = 0.0f, pitch_per_second = 0.0f;
    bool invert_x = false, invert_y = false;   // the game's camera options: the stick's axis is negated before the curve
    bool turning = false;                      // false: the game ignores the stick now
    uint64_t sampled_ns = 0;                   // when the game turned it from the stick (FrameLimiter::now_ns clock)
    FrameWarpTurn drawn_ahead;                 // the part of framewarp_turn_ahead the game drew the picture with
};

// The game's camera as it draws a frame: row-major 4x4 matrices in the column-vector convention (view: world to view, projection:
// view to NVN clip space), the eye in world space and the orbit it was turned with. The game's render thread, any number of times
// a frame: the last call before the frame's present is the frame's camera.
void framewarp_note_camera(const float view[16], const float projection[16], const float eye[3], const FrameWarpOrbit& orbit);

// The camera stick the game reads next, -1..1 per axis. The input thread, at every poll.
void framewarp_note_stick(float x, float y);

// The newest stick as the game's camera reads it, after the game's curve (see FrameWarpOrbit).
struct CameraStick {
    float x = 0.0f, y = 0.0f;
};
CameraStick camera_stick_now();

// Its average over a time (FrameLimiter::now_ns clock). Turned by it from picture to picture, the camera is where the stick's whole path
// puts it, so a change of direction inside a picture does not jump.
CameraStick camera_stick_between(uint64_t from_ns, uint64_t to_ns);

// The turn Frame Warp would add to a picture of this camera, with the stick held as it is now. The game draws the picture with it, so
// a steady turn needs no warp and shows only what was really drawn. None while Frame Warp is off.
FrameWarpTurn framewarp_turn_ahead(const FrameWarpOrbit& orbit);

}  // namespace nxrt::extras
