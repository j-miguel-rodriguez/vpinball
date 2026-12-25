// license:GPLv3+
// YARG + VPX integration: ARKit camera, placement and buttons of the AR show mode (see src/renderer/YargAR.h).
// Plain C interface: YargARView.mm is built on its own, away from VPX's Windows compatibility headers.

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct YargARPose
{
   float view[16]; // World to camera, column major, meters
   float focalX, focalY, offsetX, offsetY; // Projection terms
   float position[3]; // Center of the cabinet on the floor, meters
   float yaw; // Around the vertical axis, 0 = player side toward +z
   float scale; // 1 = life size
};

struct YargARStats
{
   float memoryMB; // What iOS counts against the app's limit
   int thermalState; // 0 nominal ... 3 critical
};

// Implemented by YargARView.mm (main thread only)
void YargARView_Attach(void* metalLayer); // Shows the AR button over the game (cheap when already done)
void YargARView_Detach();
int YargARView_GetPose(struct YargARPose* pose); // 0 until the camera runs
int YargARView_HasNewFrame(void); // 0 if the camera image is the one of the last pose (always 1 if it is late)
void YargARView_GetStats(struct YargARStats* stats);

// Implemented by YargAR.cpp
void YargAR_OnActive(int active);
void YargAR_OnPlay(int play); // 1: the game as usual, seen in the room. 0: show controls
void YargAR_OnStepDemo(int step);
int YargAR_OnToggle(int what); // 0 lights, 1 sound, 2 coils, 3 cabinet
const char* YargAR_DemoName();

#ifdef __cplusplus
}
#endif
