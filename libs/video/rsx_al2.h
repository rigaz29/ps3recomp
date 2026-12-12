/*
 * ps3recomp - AMD Anti-Lag 2 (graphics.anti_lag), D3D12 on Windows with a Radeon GPU.
 *
 * The SDK is one header (third_party/antilag2, MIT) that asks the Radeon driver for its Anti-Lag interface on the
 * device. Its delay goes just before the game reads its input: as with NVIDIA Reflex (rsx_sl.h), that is just before
 * the flip the title waits on completes, after which it builds its next frame. With FSR frame generation the driver
 * is also told where each real frame's rendering ends and, through the swap chain's private data, FSR's swap chain
 * tells it which presented frames are generated.
 */
#ifndef PS3RECOMP_RSX_AL2_H
#define PS3RECOMP_RSX_AL2_H

#ifdef __cplusplus
extern "C" {
#endif

/* Anti-Lag 2 set up on this device (an ID3D12Device*) whose adapter has this PCI vendor id, with graphics.anti_lag's
 * mode: "off" or "on"; "bypass", a test, calls it each frame with it off (the driver's latency monitor then shows the
 * game's own latency, as holding Right Ctrl does). 1: it is on; 0: it is not (off, not an AMD GPU, a driver without
 * it), why goes to the log. */
int rsx_al2_start(void* device, unsigned vendor, const char* mode);
/* 1 once rsx_al2_start took. */
int rsx_al2_on(void);
/* The flip that releases the title's next frame (g_gcm_flip_release_hook): after = 0 just before it completes, where
 * the delay goes; 1 just after. */
void rsx_al2_flip_release(int after);
/* Just before a frame is presented on this swap chain (an IDXGISwapChain*): generating, FSR frame generation is on. */
void rsx_al2_present(void* swap_chain, int generating);
/* For the stats panel: "Anti-Lag 2 On", or "" when it is not on. */
const char* rsx_al2_label(void);
/* Before the device goes. */
void rsx_al2_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
