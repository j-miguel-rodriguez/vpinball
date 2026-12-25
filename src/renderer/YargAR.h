// license:GPLv3+
// YARG + VPX integration: AR show mode (iOS). Shows the loaded table life size in the room through ARKit, with a
// generic cabinet and LED strips, no ball, and a show controller that runs light / sound / solenoid demos.
// Everything here is a no-op unless the user turns AR on. See docs/ar-show-mode.md in j-miguel-rodriguez/vpx-yarg.

#pragma once

#include "math/matrix.h"

class Renderer;

namespace YargAR
{
bool IsActive(); // True while the table is displayed over the camera
bool HidesGame(); // AR show mode proper: no ball, no screen space displays. False in AR play mode
bool HasLightReflections(); // Reflect only the ball, to keep the frame rate
bool SkipFrame(); // True when the camera has no new image yet: drawing the same view again would only cost heat
void BeginFrame(Renderer* renderer); // Start of Render3DScene: AR button, camera pose, show update
const Matrix3D& GetCabinetView(); // Cabinet space (unsloped, z = 0 on the floor) to camera
void RenderCabinet(Renderer* renderer); // Cabinet boards and LED strips
void Shutdown(); // Player is closing
}
