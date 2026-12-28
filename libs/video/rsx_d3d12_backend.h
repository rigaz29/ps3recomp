/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU commands to Direct3D 12 rendering.
 * Implements the rsx_backend callback interface.
 *
 * Architecture:
 *   rsx_commands.c (state tracking) → rsx_backend callbacks → this file
 *                                                               ↓
 *                                                         D3D12 device
 *                                                         swap chain
 *                                                         command lists
 *                                                         pipeline states
 *
 * Current scope (Phase 1):
 *   - Device/swap chain creation
 *   - Clear to RSX clear color
 *   - Present with vsync
 *   - Basic triangle rendering (vertex position + color)
 *
 * Future phases:
 *   - Texture upload and sampling
 *   - RSX vertex/fragment program → HLSL translation
 *   - Framebuffer resolve and display buffer management
 *   - Depth/stencil buffer creation
 */

#ifndef PS3RECOMP_RSX_D3D12_BACKEND_H
#define PS3RECOMP_RSX_D3D12_BACKEND_H

#include "rsx_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the D3D12 backend.
 * Creates a Win32 window, D3D12 device, swap chain, and registers
 * as the active rsx_backend.
 * Returns 0 on success, -1 on failure. */
int rsx_d3d12_backend_init(u32 width, u32 height, const char* title);

/* Shut down the D3D12 backend and release all resources. */
void rsx_d3d12_backend_shutdown(void);

/* Process Win32 messages. Returns 0 normally, -1 if window closed. */
int rsx_d3d12_backend_pump_messages(void);

/* 1 if frame generation is on, past rsx_d3d12_backend_init: the title then has to run at
 * half the display's rate, and the frame clock caps it. */
int rsx_d3d12_backend_generating(void);

/* 1 if the GPU's queue has stopped: a wait for it ran out, and its fence has not moved since. */
int rsx_d3d12_backend_gpu_stuck(void);

/* The first of the four vertex constants that hold the title's world-to-clip matrix, which
 * frame generation needs. The title's draws of what moves: prev_reg, last frame's matrix, the
 * same way, read only by them, and prev_attr, the attribute with a vertex's last position; -1
 * for none. Before rsx_d3d12_backend_init. */
void rsx_d3d12_backend_camera_register(int reg, int prev_reg, int prev_attr);

/* Another constant some of the title's programs have the same matrix at, up to four: a shadow laid over what the scene
 * drew. The upscaler moves the scene by parts of a pixel, and what is drawn over it has to move along or fails its depth
 * test here and there. Looked for only in programs that read neither the camera register nor the flat one. Before init. */
void rsx_d3d12_backend_camera_also(int reg);

/* A title whose programs have the projection alone at the camera register, and at reg each piece's own matrix, to the camera
 * and not to the world: FSR 3 needs what moved the camera from one frame to the next. The port gives each view (world to
 * camera, row vectors) as the title works it out, id its camera's object, any thread; the backend takes the one this frame's
 * scene was drawn with. Its scene may be held in samples, with a clear of depth alone on the picture before the HUD. */
void rsx_d3d12_backend_camera_model(int reg);
void rsx_d3d12_backend_camera_view(unsigned id, const float view[16]);

/* A line of the game's own at the foot of the stats panel: fn writes it and returns its length, 0 for none. */
void rsx_d3d12_backend_overlay_line(int (*fn)(char* out, int max));

/* The port's own panel for display.show_fps = overlay, in place of the neon one. Called about ten times a second on a
 * thread of its own with room for max_w x max_h pixels, rows pitch pixels apart: premultiplied, red in the lowest byte.
 * lines is the picture's height, to be scaled by; frame_ms the last frames' times, the oldest first. It gives its size and
 * how far from the top right corner it goes, and returns 0 when there is nothing to show. Before init. */
typedef struct { double fps, ms; const float* frame_ms; int frames; } rsx_overlay_frames;
typedef int (*rsx_overlay_paint)(u32* rgba, int pitch, int max_w, int max_h, int lines, const rsx_overlay_frames* f,
                                 int* w, int* h, int* margin);
void rsx_d3d12_backend_overlay_painter(rsx_overlay_paint fn);

/* A message at the top left for two seconds, as F11 and F12 give; any thread. msg stays the caller's (a literal). */
void rsx_d3d12_backend_toast(const char* msg);

/* A port's own panel over the picture, at the left edge and centred up and down, a pixel to a pixel: rgba, w x h
 * premultiplied (copied, at most 1600 x 1200), until the next call; NULL takes it away. Any thread. */
void rsx_d3d12_backend_panel(const void* rgba, u32 w, u32 h);

/* The height of the picture's window, 0 before there is one: what a panel's size goes by. */
u32 rsx_d3d12_backend_view_height(void);

/* fn(vk) for each key pressed in the window, before the backend's own keys (F11, F12, Esc...): not 0, it is taken. On
 * the window's thread. */
void rsx_d3d12_backend_key_hook(int (*fn)(int vk));
/* In the hook: the key was down already and repeats. */
int rsx_d3d12_backend_key_again(void);

/* These settings are read again and take effect with the next frames: display.show_fps, shader_hint and vsync;
 * graphics.deband, cas, vibrance, contrast, sharpening, scaling (between bilinear, sharp and fsr1), antialiasing and
 * anisotropy. Any thread. Where they cannot (rsx_d3d12_backend_live), they wait for the next start. */
void rsx_d3d12_backend_settings_changed(void);

/* 1 if this setting can take effect while the title runs, in this session. */
int rsx_d3d12_backend_live(const char* section, const char* key);

/* A trophy's notice at the top centre of the picture for six seconds, after any before it: caption over the
 * trophy's name (both UTF-8), in the colour of grade (1 platinum, 2 gold, 3 silver, 4 bronze), beside its
 * picture icon, w x h straight-alpha RGBA (copied; NULL for none). Any thread; up to eight wait their turn. */
void rsx_d3d12_backend_trophy(const char* caption, const char* name, int grade,
                              const unsigned char* icon, int w, int h);

/* What a system question's hint calls the pad's cross and circle, UTF-8 and short ("A", "Space"), for a port that shows the
 * buttons of the controller or keyboard in use; NULL for their signs. Any thread, any time. */
void rsx_d3d12_backend_dialog_buttons(const char* cross, const char* circle);

/* How much wider than the title's 16:9 the picture is to be: 1 unless display.ultrawide is on and the monitor the game is on
 * (or display.window_size, windowed) is wider. */
float rsx_d3d12_backend_wide_ratio(void);

/* display.ultrawide, a title whose 2D goes through a flat matrix of its own, not through its camera: the vertex constant
 * that matrix starts at, and the one of each piece's own matrix before it, or -1. The backend then keeps the 2D in the 16:9
 * in the middle. Before init, or not at all. */
void rsx_d3d12_backend_flat_register(int reg, int local_reg);

/* display.ultrawide, a title whose 2D goes through its camera's constants (rsx_d3d12_backend_camera_register), a perspective of
 * an aspect of its own, and which the port keeps in the 16:9 in the middle: that aspect, and the constant each piece's own
 * matrix starts at. A plain four corners from edge to edge of the 16:9, a fade or what darkens the scene behind a menu, is
 * then drawn from edge to edge of the screen, and so is a quarter of a frame around the picture. Before init, or not at all. */
void rsx_d3d12_backend_flat_aspect(float aspect, int local_reg);

/* display.ultrawide: 1 while the title shows a scene that was made for 16:9 and ends beside it, a title screen say: it gets
 * black bars like a frame without a scene. Any thread, any time. */
void rsx_d3d12_backend_wide_bars(int on);

/* Where the game's window opens: on the monitor with this point on it (a launcher's window, say), given before the window is
 * made; centred in its work area, or covering it borderless. Without one, Windows places the window. */
void rsx_d3d12_backend_open_on(int x, int y);

/* The window covers its whole monitor, as F11 and Alt+Enter switch it; any thread. */
int  rsx_d3d12_backend_borderless(void);
void rsx_d3d12_backend_set_borderless(int on);

/* Before init: 1 gives the window a thread of its own, so that holding or dragging its title bar does not stop the
 * thread that drains and presents. rsx_d3d12_backend_pump_messages still says when it was closed. Off by default. */
void rsx_d3d12_backend_window_thread(int on);
/* That monitor's rectangle and work area, left, top, right, bottom in pixels: 1, or 0 when no point was given. */
int rsx_d3d12_backend_open_monitor(int monitor[4], int work[4]);

/* The refresh rate of the display the window opened on, 0 if Windows cannot say. */
double rsx_d3d12_backend_refresh_hz(void);

/* Before rsx_d3d12_backend_init: the title cannot give FSR 3 what it needs this run, and why. */
void rsx_d3d12_backend_fsr3_refuse(const char* why);

/* Force a present (useful for debugging). */
void rsx_d3d12_backend_present(void);
/* The same, for a title that is held still: with nothing drawn since, the picture before is presented again, with the
 * overlays and the picture settings of now. */
void rsx_d3d12_backend_present_again(void);

/* A precompile's start: a device for the compiler's choice, and the shader cache
 * opened. -1 with why if it cannot be: before a port reads the title's files.
 * rsx_d3d12_precompile_vertex_programs calls it too. */
int rsx_d3d12_precompile_open(char* why, size_t why_len);

/* Vertex programs into the shader cache ahead of play, without a window (a port's
 * precompile). ucode[i] is a program as the title's files hold it: bytes[i] bytes,
 * big-endian words, ending at its last instruction. Each one's text and its
 * raw-fetch text are compiled as a draw would compile them, on `threads` threads,
 * past those the cache has; the cache is packed at the end. progress(done, total)
 * is called on this thread as it goes. stats: compiled, had already, failed.
 * Returns 0, or -1 with why: no shader cache in the settings, no device, or the
 * game holding the cache. Not with the backend running. */
int rsx_d3d12_precompile_vertex_programs(const uint8_t* const* ucode, const uint32_t* bytes, uint32_t n,
                                         int threads, void (*progress)(uint32_t done, uint32_t total),
                                         uint32_t stats[3], char* why, size_t why_len);

/* The vertex pass's program (rsx_d3d12_vertex_pass_set's text) into the shader cache ahead of play, under the key
 * the game looks it up by: it is then read at the first lit draw, not compiled there. *compiled: 1 built now, 0 the
 * cache had it. Returns 0, or -1 with why. Safe beside rsx_d3d12_precompile_vertex_programs, on another thread. */
int rsx_d3d12_precompile_vertex_pass(const char* hlsl, int* compiled, char* why, size_t why_len);

/* Pixel shaders built ahead of play (graphics.shader_prebuild): the fragment programs of the title's files into
 * <shader cache>.dxil.prebuilt, which the game reads when its store has not a source. ucode[i] is a program as the
 * files hold it, bytes[i] bytes with its inline constants, ctrl[i] its SET_SHADER_CONTROL bits (its header's). Each
 * one's text is the one a draw of it makes with no alpha test or sign expansion, and with a depth comparison on the
 * texture units of depth[i] (NULL: none); those the file has
 * are passed over, the rest compiled on `threads` threads (at the idle priority with background) and appended as each
 * is done, so a game playing meanwhile can take them. progress(done, total) on this thread. stats: compiled, had
 * already, failed. Returns 0, or -1 with why: the setting off or no DXC, no shader cache, no device, another build
 * holding the file. With the game running or not. */
int rsx_d3d12_prebuild_fragment_programs(const uint8_t* const* ucode, const uint32_t* bytes, const uint32_t* ctrl,
                                         const uint16_t* depth, uint32_t n, int threads, int background,
                                         void (*progress)(uint32_t done, uint32_t total),
                                         uint32_t stats[3], char* why, size_t why_len);

/* A fragment program's identity: its instructions, not its inline constants, so it is the same in the title's files and
 * as a draw has it. And its source in the shader cache as rsx_d3d12_prebuild_fragment_programs makes it (one thread at
 * a time): 0 if it does not translate. No device needed. */
uint64_t rsx_d3d12_fragment_program_id(const uint8_t* ucode, uint32_t bytes);
int rsx_d3d12_fragment_program_source(const uint8_t* ucode, uint32_t bytes, uint32_t ctrl, uint16_t depth,
                                      uint64_t* key, uint32_t* len);

/* The driver's own cache filled ahead of play: a pipeline of each vertex program in the shader cache (after a
 * precompile), and with pixels of each pixel program there and in <shader cache>.dxil.prebuilt, made on `threads`
 * threads and let go. The driver then has them compiled when the game first draws with them. Those it has already take
 * no time. ucode, bytes, ctrl and depth: the title's n fragment programs, as rsx_d3d12_prebuild_fragment_programs has them,
 * the ones of that file to make, and once more those drawn with two colour targets, or with none, which the driver
 * compiles apart (n 0: all of the file, for one target).
 * progress(done, total) on this thread, 0 from it to stop there. stats: vertex programs, pixel programs (those of
 * two kinds twice), failed. Returns 0, 1 stopped, or -1 with why. Not with the game running; the process must end by itself, not be
 * killed, as the driver writes its cache until then. */
int rsx_d3d12_warm_driver(int pixels, const uint8_t* const* ucode, const uint32_t* bytes, const uint32_t* ctrl,
                          const uint16_t* depth, uint32_t n, int threads, int (*progress)(uint32_t done, uint32_t total),
                          uint32_t stats[3], char* why, size_t why_len);

/* The GPU the settings choose and its driver's version, as text: another one has a cache of its own to fill. 0 if
 * Windows does not say. No device needed. */
int rsx_d3d12_driver_id(char* out, size_t n);

/* 1 if <cache>.dxil.prebuilt is of this build's form, the one rsx_d3d12_prebuild_fragment_programs goes on with and
 * the game reads; 0 if it is missing or of another, which the build begins again. No device needed (a launcher's). */
int rsx_d3d12_prebuilt_current(const char* cache);

#ifdef __cplusplus
}
#endif
#endif
