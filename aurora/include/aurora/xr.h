#pragma once

/* XR presentation (WakerQuest patch 0023), Android only.
 *
 * While an XR layer of the application has enabled it, Aurora's present pass draws the frame (the
 * EFB copy and ImGui) into one of three AHardwareBuffers instead of the window surface, which is
 * then neither acquired nor presented. The XR layer, on its own thread and graphics context, takes
 * the newest finished frame and shows it in the headset. Everywhere else these do nothing. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AHardwareBuffer AHardwareBuffer;

typedef struct AuroraXrFrame {
  /* R8G8B8A8_UNORM, GPU_COLOR_OUTPUT | GPU_SAMPLED_IMAGE; row 0 is the top of the picture, which
   * holds the game's (sRGB-encoded) colours. Aurora keeps its own reference while the buffer is in
   * its ring: a consumer that keeps the buffer past aurora_xr_present_done acquires its own. */
  AHardwareBuffer* buffer;
  /* A sync file that signals when the frame is written, or -1; the caller owns it (closes it). */
  int syncFd;
  uint32_t width;
  uint32_t height;
  uint32_t serial; /* counts the frames published */
  /* Stereoscopic 3D: while it is on the buffer is two eyes wide. `stereo`: both halves hold this frame's
   * eyes; when not (a menu is open) only the left half holds the frame, for both. */
  bool sideBySide;
  bool stereo;
  /* aurora_xr_set_layer: the buffer is two pictures high; `hands`: the lower half holds the hands' picture for both
   * eyes, colours multiplied by the alpha beside them. */
  bool tall;
  bool hands;
  bool whole; /* the hands' picture is used beyond the tag's boxes in this frame */
  unsigned char tag[128]; /* AuroraXrPlace.tag, or zeros */
} AuroraXrFrame;

/* Starts or stops presenting into the buffers (any thread). Takes effect from the next frame. */
void aurora_xr_present_enable(bool enable);
/* Whether the device can present into the buffers (known once Aurora has initialized). */
bool aurora_xr_present_supported(void);
/* The newest frame finished since the last take, if any. The buffer is marked as being read and is
 * not written again until aurora_xr_present_done. */
bool aurora_xr_present_take(AuroraXrFrame* out);
/* The last taken buffer is no longer read (the reader's GPU work on it has completed). */
void aurora_xr_present_done(void);
/* Stereoscopic 3D (WakerQuest patches 0024, 0025), any thread, from the next frame on: the scene's perspective
 * draws over the whole picture are drawn once per eye with clip.x += eye * min(a * clip.w + b, limit * clip.w):
 * `limit` keeps what is far away from lying further apart than the eyes can follow. */
void aurora_xr_set_stereo(bool enable, float a, float b, float limit);
/* LMQuest: the game's world placed in the player's space (the dollhouse). In such a frame the draws of the main
 * scene go from the game camera's view space through `world` to the eye, and those of the head-up display from the
 * picture's plane (-1 to 1) through `panel`; other draws stay as they are. */
/* How many draws of the flashlight's own beam were left out of placed frames so far: while it grows, the light is on. */
unsigned aurora_xr_beams(void);
typedef struct AuroraXrEye {
  float valid;       /* 1; 0: every draw stays as it is */
  float world[3][4]; /* clip x, y, w from (x, y, z, 1) */
  float depth[2];    /* clip z = depth[0] * w + depth[1] */
  float panel[3][3]; /* clip x, y, w from (x, y, 1) */
  float held[3][3];  /* the same for what is held in the hand (GX_AURORA_SET_PHASE 3) */
  float own[3][4];   /* as `world`, for the player's own hands (GX_AURORA_SET_PHASE 5): they do not turn with the world */
} AuroraXrEye;
typedef struct AuroraXrPlace {
  AuroraXrEye eyes[2];
  unsigned char tag[128]; /* comes back with the frame (AuroraXrFrame.tag) */
} AuroraXrPlace;
typedef struct AuroraXrScene {
  bool (*wanted)(void);                                   /* before a frame is recorded: is it one of these? */
  void (*latch)(unsigned char camera[256]);               /* after it was recorded: its game camera */
  void (*place)(const unsigned char camera[256], AuroraXrPlace* out); /* render worker, as late as possible */
  bool (*mirrored)(void);  /* after wanted(): `world` and `own` of this frame turn left and right round */
} AuroraXrScene;
void aurora_xr_set_scene(const AuroraXrScene* scene); /* before Aurora starts; kept by reference */
/* The last 8 bytes of a placed frame's tag: for each eye where in its picture the hands and the display can be: left, top,
 * right, bottom in 1/255; empty: anywhere. */
#define AURORA_XR_TAG_BOX 120
/* LMQuest: in placed frames the player's own hands (GX_AURORA_SET_PHASE 13) and the head-up display (2, 3) go into a
 * picture of their own under the room's. */
void aurora_xr_set_layer(bool on);
/* For a while everything goes into the room's picture (heavy scenes); the buffers stay as they are. */
void aurora_xr_rest_layer(bool rest);
/* LMQuest: the application waits (as when its window is hidden) while the headset is off. */
void aurora_xr_present_hold(bool hold);

#ifdef __cplusplus
}
#endif
