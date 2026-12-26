/*
 * ps3recomp - cellPad HLE implementation
 *
 * Reads real gamepad input from the host and translates to PS3 pad format.
 *
 * Backend selection:
 *   - Windows default: XInput, loaded at run time from System32 (XInput1_4.dll,
 *     XInput1_3.dll, XInput9_1_0.dll); no XInput DLL means no pads
 *   - Windows with PS3RECOMP_PAD_SDL3 (SDL3's headers given to the build): XInput
 *     as above, and SDL3 for the controllers XInput does not read (DualShock 4,
 *     DualSense, Switch, DirectInput pads), SDL3.dll loaded at run time from the
 *     program's folder; input.api chooses (see pad_api)
 *   - Everywhere else / if PS3RECOMP_PAD_USE_SDL2 is defined: SDL2 GameController
 *
 * Define PS3RECOMP_PAD_USE_SDL2 to force SDL2 backend on Windows.
 */

#include <time.h>
#include "cellPad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../../runtime/platform/win32_compat.h"   /* GetTickCount64 on POSIX */
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host */
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_settings.h"
#include "../system/sys_dialog.h"   /* a system question takes the pad while it is up */

/* PAD_CLOCK=flips: PAD_SCRIPT and PAD_STICK times count guest flips instead of
 * wall-clock seconds. A loaded machine runs a title at a third of its usual
 * frame rate, and a wall-clock schedule then presses START on the logos; a
 * flip schedule replays the same screens however slow the run is. */
extern u32 cellGcm_flip_request_count(void);
static double pad_clock(unsigned long long t0_ms)
{
    static int flips = -1;
    if (flips < 0) { const char* e = getenv("PAD_CLOCK"); flips = e && !strcmp(e, "flips"); }
    return flips ? (double)cellGcm_flip_request_count()
                 : (double)(GetTickCount64() - t0_ms) / 1000.0;
}

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_PAD_USE_SDL2)
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_XINPUT 0
#elif defined(_WIN32)
  #define PAD_BACKEND_SDL2  0
  #define PAD_BACKEND_XINPUT 1
#else
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_XINPUT 0
#endif

#if PAD_BACKEND_XINPUT
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  /* Types only. The exe must not import an XInput DLL: MinGW's libxinput is
   * xinput1_3.dll, which only the DirectX June 2010 redistributable installs,
   * so on a stock Windows 10/11 the exe did not start (0xC0000135). The DLL is
   * loaded at run time instead, see pad_xinput_load(). */
  #include <xinput.h>
#endif

#if PAD_BACKEND_XINPUT && defined(PS3RECOMP_PAD_SDL3)
  #define PAD_SDL3 1
  /* Types and constants only: SDL3.dll is loaded at run time (pad_sdl_load), nothing is linked. */
  #include <SDL3/SDL_error.h>
  #include <SDL3/SDL_gamepad.h>
  #include <SDL3/SDL_hints.h>
  #include <SDL3/SDL_init.h>
  #include <SDL3/SDL_stdinc.h>
  #include <SDL3/SDL_version.h>
#else
  #define PAD_SDL3 0
#endif

#if PAD_BACKEND_SDL2
  #include <SDL2/SDL.h>
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

#define PAD_MAX_HOST_PORTS  4  /* XInput supports max 4; SDL may support more */

typedef struct {
    int  connected;
    u16  buttons;           /* CELL_PAD_CTRL_* bitmask */
    u8   analog_lx;         /* 0-255, center=128 */
    u8   analog_ly;
    u8   analog_rx;
    u8   analog_ry;
    u8   trigger_l2;        /* 0-255 */
    u8   trigger_r2;        /* 0-255 */
    /* Pressure-sensitive face buttons (0-255) */
    u8   press_right;
    u8   press_left;
    u8   press_up;
    u8   press_down;
    u8   press_triangle;
    u8   press_circle;
    u8   press_cross;
    u8   press_square;
    u8   press_l1;
    u8   press_r1;
} PadHostState;

static int           s_pad_initialized = 0;
static u32           s_max_connect = 0;
static u32           s_port_setting[CELL_PAD_MAX_PORT_NUM];
static PadHostState  s_host_state[PAD_MAX_HOST_PORTS];
/* Per-port "a report has arrived since your last read" flag; see cellPadGetData. */
static int s_data_fresh[PAD_MAX_HOST_PORTS];

#if PAD_BACKEND_SDL2
/* PS3 port i's controller, by SDL instance id (-1 = none); the port keeps the
 * GUID of the last one it had so that pad gets the same port back. */
static SDL_GameController* s_sdl_controllers[PAD_MAX_HOST_PORTS];
static SDL_JoystickID      s_sdl_ids[PAD_MAX_HOST_PORTS] = { -1, -1, -1, -1 };
static SDL_JoystickGUID    s_sdl_last_guid[PAD_MAX_HOST_PORTS];
static int                 s_sdl_had[PAD_MAX_HOST_PORTS];
static unsigned long long  s_sdl_scan_ms;   /* last device-list scan (pad_now_ms) */
static int s_sdl_inited = 0;
#endif

/* A port with no device behind it: nothing pressed and both sticks CENTRED.
 * Zero is not neutral for a stick -- 0 is full deflection up / left. Port 0 is
 * served even with no device (see cellPadGetData), and with the SDL2 backend
 * and no controller plugged in its state was the zeroed array: every title
 * read both sticks pushed to the top-left corner. Twisted Metal's car drove
 * itself in circles and its chase camera pitched up at the sky, so the
 * player's own vehicle left the screen within seconds of a match starting.
 * A pad unplugged mid-game kept its last report the same way. */
static void pad_host_release(PadHostState* hs)
{
    memset(hs, 0, sizeof(*hs));
    hs->analog_lx = hs->analog_ly = 128;
    hs->analog_rx = hs->analog_ry = 128;
}

/* One poll at a time: the guest polls from several threads, and a poll that
 * opens or closes a controller must not race another one using it.
 * cellPadSetActDirect takes it too (it talks to the controller).
 *
 * The holder names the call it is in (pad_step), and the lock keeps since when
 * it is held. A call into a controller's driver that does not come back holds
 * the lock, every read of the pad after it gets nothing new, and the game gets
 * no input at all; the log says so, and where: a caller that finds the lock
 * held PAD_STALL_MS or more says it while it lasts (pad_lock_waited), and a
 * hold of PAD_SLOW_MS or more is said when it ends. */
#ifdef _WIN32
  #define pad_yield() Sleep(0)
#else
  #include <sched.h>
  #define pad_yield() sched_yield()
#endif
#define PAD_SLOW_MS   250
#define PAD_STALL_MS 2000
static unsigned long long pad_now_ms(void);
static volatile char s_poll_lock;
static const char* volatile s_lock_what;        /* the call the holder is in */
static volatile unsigned long long s_lock_ms;   /* since when the lock is held (pad_now_ms) */
static unsigned long long s_step_ms;            /* since when the holder is in s_lock_what */
static const char* s_slow_what;                 /* the hold's slowest call so far, and how long it took */
static unsigned long long s_slow_ms;
static void pad_step_end(unsigned long long now)
{
    if (now - s_step_ms >= s_slow_ms) { s_slow_ms = now - s_step_ms; s_slow_what = s_lock_what; }
    s_step_ms = now;
}
static void pad_step(const char* what) { pad_step_end(pad_now_ms()); s_lock_what = what; }
static int pad_lock_try(void)
{
    if (__atomic_test_and_set(&s_poll_lock, __ATOMIC_ACQUIRE)) return 0;
    s_lock_ms = s_step_ms = pad_now_ms();
    s_lock_what = "cellPad";
    s_slow_what = NULL;
    s_slow_ms = 0;
    return 1;
}
static void pad_lock_waited(void)
{
    static unsigned long long said_for;   /* the hold already said, by when it began */
    const unsigned long long t0 = s_lock_ms, now = pad_now_ms();
    if (!t0 || now < t0 || now - t0 < PAD_STALL_MS) return;
    if (__atomic_exchange_n(&said_for, t0, __ATOMIC_RELAXED) == t0) return;
    printf("[cellPad] the controllers have not been read for %.1f s: the read is still in %s\n",
           (double)(now - t0) / 1000.0, s_lock_what);
    fflush(stdout);
}
static void pad_lock(void) { while (!pad_lock_try()) { pad_lock_waited(); pad_yield(); } }
static void pad_unlock(void)
{
    static int said;   /* the first few long holds */
    const unsigned long long now = pad_now_ms();
    pad_step_end(now);
    const unsigned long long held = now - s_lock_ms, slow = s_slow_ms;
    const char* what = s_slow_what;
    const int say = held >= PAD_SLOW_MS && said < 8;
    if (say) said++;
    __atomic_clear(&s_poll_lock, __ATOMIC_RELEASE);
    if (say) {
        printf("[cellPad] the controllers took %.1f s, %.1f s of it in %s\n", (double)held / 1000.0,
               (double)slow / 1000.0, what ? what : "cellPad");
        fflush(stdout);
    }
}

/* The first press each port reads from a controller, in the log: when the
 * game gets nothing from a controller that was found, this says whether any
 * press came from it at all. Under the lock. */
static void pad_first_press(int port, const char* api, u16 buttons)
{
    static unsigned said;   /* a bit per port */
    if (!buttons || port < 0 || port >= PAD_MAX_HOST_PORTS || (said & (1u << port))) return;
    said |= 1u << port;
    printf("[cellPad] port %d: the controller's first press (%s, buttons %04X)\n", port, api, (unsigned)buttons);
    fflush(stdout);
}


/* CELL_PAD_STATUS_ASSIGN_CHANGES: a port whose reported connection changed
 * since the title last asked (cellPadGetInfo/GetInfo2/PeriphGetInfo), as
 * libpad reports a controller plugged in or taken away. */
static int s_port_reported[PAD_MAX_HOST_PORTS];
static int s_port_changed[PAD_MAX_HOST_PORTS];
static void pad_track_assign(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        const int on = s_host_state[i].connected || i == 0;   /* port 0: the virtual pad */
        if (on != s_port_reported[i]) { s_port_reported[i] = on; s_port_changed[i] = 1; }
    }
}
static u32 pad_status_take(u32 port)
{
    if (port >= PAD_MAX_HOST_PORTS) return 0;
    const int ch = __atomic_exchange_n(&s_port_changed[port], 0, __ATOMIC_RELAXED);
    return ch ? CELL_PAD_STATUS_ASSIGN_CHANGES : 0;
}

/* ---------------------------------------------------------------------------
 * Rumble (cellPadSetActDirect)
 *
 * A DualShock 3 has two motors: the small one (motor[0]) is on or off, the
 * large one (motor[1]) takes 0-255. A title sets them and they stay that way
 * until it sets them again; some titles only call when the value changes.
 * SDL's rumble runs for a duration instead, so the last request per port is
 * kept and renewed from the pad poll while it is non-zero. If the title stops
 * polling (a hang, a closed window), the motors stop within
 * PAD_RUMBLE_HOLD_MS. Large -> the host's low-frequency motor, small -> the
 * high-frequency one, which is how DualShock 4, DualSense and Xbox pads are
 * laid out too.
 * -------------------------------------------------------------------------*/

#define PAD_RUMBLE_HOLD_MS     1000   /* one SDL request lasts this long ... */
#define PAD_RUMBLE_RENEW_MS     400   /* ... and is renewed this often */

typedef struct {
    u16 lo, hi;                 /* what the host motors were last asked for */
    unsigned long long sent_ms; /* when (pad_now_ms), 0 = nothing to renew */
} PadRumble;
static PadRumble s_rumble[PAD_MAX_HOST_PORTS];

static unsigned long long pad_now_ms(void);

/* The two host motor levels (0-65535) for a PS3 actuator request. */
static void pad_rumble_levels(u8 small_on, u8 large, u16* lo, u16* hi)
{
    *lo = (u16)(large * 257u);
    *hi = small_on ? 0xFFFFu : 0u;
}

/* ---------------------------------------------------------------------------
 * XInput backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_XINPUT

/* Deadzone for analog sticks (same as XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) */
#define PAD_STICK_DEADZONE  7849

/* A title that reads the pad once a frame samples at 33 ms what a thumb does in 100, and one
 * that wants a stick at the end of its travel for several reads misses most flicks at that
 * rate. God of War: Ascension's evade is such a one: it smooths the right stick over its
 * reads and wants ~0.87, so 255 for two reads does nothing, for three it rolls, and 240 takes
 * eight. Its port asks for three things here, through ps3_pad_tune:
 *   input.stick_full: the share of a stick's travel read as full deflection, both sticks,
 *     with a round dead zone, its circle spread over the pad's square, or a diagonal flick
 *     falls short. 1 leaves the sticks as they were.
 *   input.flick_hold: a right stick that reached its end between two reads is held there for
 *     that many reads. 0 for none.
 *   and with either, a thread that polls the pad between the title's reads, so that the end
 *     of a flick and a tap of a button are seen at all. */
#define PAD_FLICK_REACH 114             /* of the right stick's 127: 0.9 */
static double s_tune_full = 1.0;
static int    s_tune_hold;
static int    s_sampling;               /* the thread runs */
static u16    s_latch_buttons[PAD_MAX_HOST_PORTS];
static struct { u8 rx, ry; int reach; u8 hold_rx, hold_ry; int hold; } s_flick[PAD_MAX_HOST_PORTS];

void ps3_pad_tune(double stick_full, int flick_hold)
{
    s_tune_full = stick_full;
    s_tune_hold = flick_hold;
}

static float pad_stick_full(void)
{
    static float f = -1.0f;
    if (f < 0.0f) {
        double v = ps3_settings_num("input", "stick_full", NULL, s_tune_full);
        if (v < 0.5) v = 0.5;
        if (v > 1.0) v = 1.0;
        f = (float)v;
    }
    return f;
}

static int pad_flick_hold(void)
{
    static int n = -1;
    if (n < 0) {
        double v = ps3_settings_num("input", "flick_hold", NULL, (double)s_tune_hold);
        n = v < 0.0 ? 0 : v > 16.0 ? 16 : (int)v;
    }
    return n;
}
#define PAD_TRIGGER_THRESHOLD 30

/* XInput is resolved at run time. Only XInputGetState and XInputSetState are
 * called, and XInput9_1_0.dll exports both, so any of the three DLLs serves.
 * Loaded once, from System32 only (not the exe folder, the working directory
 * or PATH), and kept loaded until exit. No DLL, or one without the two entry
 * points, means every slot reads as unplugged. */
typedef DWORD (WINAPI *pad_xi_get_state_fn)(DWORD, XINPUT_STATE*);
typedef DWORD (WINAPI *pad_xi_set_state_fn)(DWORD, XINPUT_VIBRATION*);
static pad_xi_get_state_fn p_xi_get_state;
static pad_xi_set_state_fn p_xi_set_state;
static int s_xi_tried;

static int pad_xinput_load(void)
{
    static const wchar_t* const names[] = { L"XInput1_4.dll", L"XInput1_3.dll", L"XInput9_1_0.dll" };
    if (s_xi_tried) return p_xi_get_state != NULL;
    s_xi_tried = 1;
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        HMODULE m = LoadLibraryExW(names[k], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        pad_xi_get_state_fn g;
        pad_xi_set_state_fn st;
        if (!m) continue;
        g  = (pad_xi_get_state_fn)(void (*)(void))GetProcAddress(m, "XInputGetState");
        st = (pad_xi_set_state_fn)(void (*)(void))GetProcAddress(m, "XInputSetState");
        if (!g || !st) { FreeLibrary(m); continue; }
        p_xi_get_state = g;
        p_xi_set_state = st;
        printf("[cellPad] XInput from %ls\n", names[k]);
        return 1;
    }
    printf("[cellPad] no XInput DLL (XInput1_4, XInput1_3, XInput9_1_0): no XInput pads\n");
    return 0;
}

/* Both axes of a stick, with a round dead zone and full deflection at `full` of the travel. The
 * pad's range is a square and a stick's gate a circle: the title takes the square for a disc
 * (0.84, 0.84 is the end of its travel to it, 0.70, 0.70 falls short), so the end of the circle
 * goes to the edge of the square. */
static void pad_xinput_stick(short rx, short ry, short deadzone, float full, u8* ox, u8* oy)
{
    const float x = (float)rx / 32767.0f, y = (float)ry / 32767.0f;
    const float m = sqrtf(x * x + y * y), d = (float)deadzone / 32767.0f;
    if (m <= d || full <= d) { *ox = *oy = 128; return; }
    float k = (m - d) / (full - d);
    if (k > 1.0f) k = 1.0f;
    const float ax = x < 0.0f ? -x : x, ay = y < 0.0f ? -y : y;
    k *= 127.0f / (ax > ay ? ax : ay);
    int vx = (int)(x * k) + 128, vy = (int)(y * k) + 128;
    *ox = (u8)(vx < 1 ? 1 : vx > 255 ? 255 : vx);
    *oy = (u8)(vy < 1 ? 1 : vy > 255 ? 255 : vy);
}

static u8 pad_xinput_stick_to_u8(short raw, short deadzone)
{
    float normalized;
    if (raw > deadzone)
        normalized = (float)(raw - deadzone) / (float)(32767 - deadzone);
    else if (raw < -deadzone)
        normalized = (float)(raw + deadzone) / (float)(32767 - deadzone);
    else
        normalized = 0.0f;

    /* Map -1.0..1.0 to 0..255 with center at 128 */
    int val = (int)(normalized * 127.0f) + 128;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

/* The keyboard as pad 0.
 *
 * On a machine with no controller plugged in a title gets a pad that is
 * reported present and never presses anything -- it can be watched but not
 * played. That is what The Simpsons Arcade Game hit: it reached its attract
 * loop and no input existed to start a game.
 *
 * input.device auto reads the keyboard beside the controllers: what it presses
 * goes into port 0, by itself when no controller is there, else with what that
 * controller presses (pad_kb_beside). It was read only while port 0 had no
 * controller, so a controller there shut it out, and when the game got nothing
 * from that controller the player could press nothing at all. Keyboard only
 * (input.device keyboard) reads it alone. Keys are read only while a window of
 * THIS process is in the foreground, so typing in another application does
 * not drive the game. Set PAD_NO_KEYBOARD=1 to disable it entirely.
 *
 * Arrows = d-pad, Z/X/A/S = cross/circle/square/triangle, Q/W = L1/R1,
 * 1/2 = L2/R2, Enter = START, Tab = SELECT. The left stick mirrors the d-pad
 * so a title that reads the stick instead is playable too. */
#ifdef _WIN32
static int pad_host_window_focused(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

/* input.device: auto (the pads, and the keyboard into slot 0 beside them), pad
 * (no keyboard; also PAD_NO_KEYBOARD) or keyboard (no pads).
 * PAD_NO_HOST=1: neither, slot 0 a pad that only PAD_FILE, PAD_SCRIPT and the
 * like press: a run that drives itself, which the player's own pads and
 * keyboard must not disturb (a port's training run while the player waits). */
enum { PAD_DEV_AUTO, PAD_DEV_PAD, PAD_DEV_KEYBOARD, PAD_DEV_NONE };
static int pad_device(void)
{
    static int d = -1;
    if (d >= 0) return d;
    const char* v = ps3_settings_str("input", "device", NULL, "auto");
    if (getenv("PAD_NO_HOST"))                   d = PAD_DEV_NONE;
    else if (getenv("PAD_NO_KEYBOARD"))          d = PAD_DEV_PAD;
    else if (ps3_settings_ieq(v, "pad"))         d = PAD_DEV_PAD;
    else if (ps3_settings_ieq(v, "keyboard"))    d = PAD_DEV_KEYBOARD;
    else {
        if (!ps3_settings_ieq(v, "auto"))
            printf("[cellPad] input.device = %s is not auto, pad or keyboard; using auto\n", v);
        d = PAD_DEV_AUTO;
    }
    return d;
}

/* The keyboard as pad 0. [keyboard] has one line per PS3 button or stick
 * direction, naming up to four keys or mouse buttons, comma-separated:
 * `cross = Space, MouseLeft`. A line the file leaves out keeps the runtime's
 * map: the arrows for the D-pad and the left stick, Z X A S for Cross Circle
 * Square Triangle, Q W 1 2 for L1 R1 L2 R2, Enter and Tab for Start and
 * Select, no right stick. Nothing is read while Alt is down, so Alt+Enter and
 * Alt+Tab press nothing in the game. */
enum { KB_BTN = 16, KB_AXIS = 8, KB_KEYS = 4 };
static const struct { const char* name; u16 btn; const char* def; } s_kb_btn[KB_BTN] = {
    { "up",       CELL_PAD_CTRL_UP,       "Up"    }, { "down",     CELL_PAD_CTRL_DOWN,     "Down"  },
    { "left",     CELL_PAD_CTRL_LEFT,     "Left"  }, { "right",    CELL_PAD_CTRL_RIGHT,    "Right" },
    { "cross",    CELL_PAD_CTRL_CROSS,    "Z"     }, { "circle",   CELL_PAD_CTRL_CIRCLE,   "X"     },
    { "square",   CELL_PAD_CTRL_SQUARE,   "A"     }, { "triangle", CELL_PAD_CTRL_TRIANGLE, "S"     },
    { "l1",       CELL_PAD_CTRL_L1,       "Q"     }, { "r1",       CELL_PAD_CTRL_R1,       "W"     },
    { "l2",       CELL_PAD_CTRL_L2,       "1"     }, { "r2",       CELL_PAD_CTRL_R2,       "2"     },
    { "l3",       CELL_PAD_CTRL_L3,       ""      }, { "r3",       CELL_PAD_CTRL_R3,       ""      },
    { "start",    CELL_PAD_CTRL_START,    "Enter" }, { "select",   CELL_PAD_CTRL_SELECT,   "Tab"   },
};
/* Stick directions, in this order: up, down, left, right of the left stick,
 * then of the right one. */
static const struct { const char* name; const char* def; } s_kb_axis[KB_AXIS] = {
    { "lstick_up", "Up" }, { "lstick_down", "Down" }, { "lstick_left", "Left" }, { "lstick_right", "Right" },
    { "rstick_up", "" },   { "rstick_down", "" },     { "rstick_left", "" },     { "rstick_right", "" },
};
static u8 s_kb_vk[KB_BTN + KB_AXIS][KB_KEYS];   /* 0 = none */

/* A key's name as [keyboard] writes it: a letter or digit, or one of these. */
static const struct { const char* name; u8 vk; } s_kb_names[] = {
    { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
    { "Enter", VK_RETURN }, { "Tab", VK_TAB }, { "Space", VK_SPACE }, { "Backspace", VK_BACK },
    { "Escape", VK_ESCAPE }, { "Shift", VK_SHIFT }, { "LShift", VK_LSHIFT }, { "RShift", VK_RSHIFT },
    { "Ctrl", VK_CONTROL }, { "LCtrl", VK_LCONTROL }, { "RCtrl", VK_RCONTROL },
    { "Insert", VK_INSERT }, { "Delete", VK_DELETE }, { "Home", VK_HOME }, { "End", VK_END },
    { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT },
    { "F1", VK_F1 }, { "F2", VK_F2 }, { "F3", VK_F3 }, { "F4", VK_F4 }, { "F5", VK_F5 },
    { "F6", VK_F6 }, { "F7", VK_F7 }, { "F8", VK_F8 }, { "F9", VK_F9 }, { "F10", VK_F10 },
    { "F12", VK_F12 },
    { "Num0", VK_NUMPAD0 }, { "Num1", VK_NUMPAD1 }, { "Num2", VK_NUMPAD2 }, { "Num3", VK_NUMPAD3 },
    { "Num4", VK_NUMPAD4 }, { "Num5", VK_NUMPAD5 }, { "Num6", VK_NUMPAD6 }, { "Num7", VK_NUMPAD7 },
    { "Num8", VK_NUMPAD8 }, { "Num9", VK_NUMPAD9 }, { "NumPlus", VK_ADD }, { "NumMinus", VK_SUBTRACT },
    { "NumMultiply", VK_MULTIPLY }, { "NumDivide", VK_DIVIDE }, { "NumDot", VK_DECIMAL },
    { "Comma", VK_OEM_COMMA }, { "Period", VK_OEM_PERIOD }, { "Minus", VK_OEM_MINUS },
    { "Equals", VK_OEM_PLUS }, { "Semicolon", VK_OEM_1 }, { "Slash", VK_OEM_2 }, { "Grave", VK_OEM_3 },
    { "LBracket", VK_OEM_4 }, { "Backslash", VK_OEM_5 }, { "RBracket", VK_OEM_6 }, { "Quote", VK_OEM_7 },
    { "MouseLeft", VK_LBUTTON }, { "MouseRight", VK_RBUTTON }, { "MouseMiddle", VK_MBUTTON },
    { "Mouse4", VK_XBUTTON1 }, { "Mouse5", VK_XBUTTON2 },
};

static int kb_vk(const char* s, size_t n)
{
    if (n == 1 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9'))) return s[0];
    if (n == 1 && s[0] >= 'a' && s[0] <= 'z') return s[0] - 'a' + 'A';
    for (unsigned i = 0; i < sizeof s_kb_names / sizeof s_kb_names[0]; i++)
        if (strlen(s_kb_names[i].name) == n && !_strnicmp(s_kb_names[i].name, s, n)) return s_kb_names[i].vk;
    return 0;
}

/* The name [keyboard] uses for a virtual-key code, or NULL when it has none;
 * for a port's settings window, so it writes what this file reads. */
const char* ps3_pad_key_name(int vk)
{
    static char one[128][2];
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        one[vk][0] = (char)vk;
        return one[vk];
    }
    for (unsigned i = 0; i < sizeof s_kb_names / sizeof s_kb_names[0]; i++)
        if (s_kb_names[i].vk == vk) return s_kb_names[i].name;
    return NULL;
}

/* The map, read once on the first poll. F11 switches the window mode and Alt
 * is held back, so neither has a name. */
static void kb_load_map(void)
{
    for (int a = 0; a < KB_BTN + KB_AXIS; a++) {
        const char* name = a < KB_BTN ? s_kb_btn[a].name : s_kb_axis[a - KB_BTN].name;
        const char* def  = a < KB_BTN ? s_kb_btn[a].def  : s_kb_axis[a - KB_BTN].def;
        const char* v = ps3_settings_str("keyboard", name, NULL, def);
        int k = 0;
        while (v && *v) {
            while (*v == ' ' || *v == ',') v++;
            const char* e = v;
            while (*e && *e != ',') e++;
            const char* t = e;
            while (t > v && t[-1] == ' ') t--;
            if (t > v) {
                const int vk = kb_vk(v, (size_t)(t - v));
                if (!vk) printf("[cellPad] keyboard.%s: no key called '%.*s'\n", name, (int)(t - v), v);
                else if (k < KB_KEYS) s_kb_vk[a][k++] = (u8)vk;
            }
            v = e;
        }
    }
}

/* The keyboard as a pad, for port 0: pad_poll_backend puts it there. */
static PadHostState s_kb;

static int kb_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

static int s_kb_loaded;

/* See cellPad.h. The map is the poll's: read here under its lock when no poll has yet. */
int ps3_pad_key_of(const char* line)
{
    int vk = 0;
    pad_lock();
    pad_step("the keyboard's map");
    if (!s_kb_loaded) { s_kb_loaded = 1; kb_load_map(); }
    for (int a = 0; a < KB_BTN + KB_AXIS && !vk; a++)
        if (!strcmp(a < KB_BTN ? s_kb_btn[a].name : s_kb_axis[a - KB_BTN].name, line)) vk = s_kb_vk[a][0];
    pad_unlock();
    return vk;
}

static void pad_poll_keyboard(void)
{
    if (!s_kb_loaded) { s_kb_loaded = 1; kb_load_map(); }
    PadHostState* hs = &s_kb;
    pad_host_release(hs);
    hs->connected = 1;
    /* Nothing while another program is in front or Alt is down: a key held
     * while alt-tabbing would stay down forever. */
    if (!pad_host_window_focused() || kb_down(VK_MENU)) return;

    u16 btns = 0;
    unsigned ax = 0;
    for (int a = 0; a < KB_BTN + KB_AXIS; a++)
        for (int k = 0; k < KB_KEYS && s_kb_vk[a][k]; k++)
            if (kb_down(s_kb_vk[a][k])) {
                if (a < KB_BTN) btns |= s_kb_btn[a].btn;
                else ax |= 1u << (a - KB_BTN);
                break;
            }

    /* A direction held both ways is centred. */
#define KB_STICK(neg, pos) (u8)(((ax >> (neg)) & 1) == ((ax >> (pos)) & 1) ? 128 : ((ax >> (neg)) & 1) ? 0 : 255)
    hs->buttons   = btns;
    hs->analog_lx = KB_STICK(2, 3);
    hs->analog_ly = KB_STICK(0, 1);
    hs->analog_rx = KB_STICK(6, 7);
    hs->analog_ry = KB_STICK(4, 5);
#undef KB_STICK
    hs->trigger_l2 = (u8)((btns & CELL_PAD_CTRL_L2) ? 255 : 0);
    hs->trigger_r2 = (u8)((btns & CELL_PAD_CTRL_R2) ? 255 : 0);

    { static int said = 0;
      if (!said && btns) { said = 1;
          printf("[cellPad] the keyboard's first press (buttons %04X)\n", (unsigned)btns);
          fflush(stdout); } }
}

/* The keyboard beside the controller on port 0: what either presses is
 * pressed, and a stick the keyboard pushes is where the keyboard has it. */
static void pad_kb_beside(PadHostState* hs, const PadHostState* kb)
{
    hs->buttons |= kb->buttons;
    if (kb->analog_lx != 128 || kb->analog_ly != 128) { hs->analog_lx = kb->analog_lx; hs->analog_ly = kb->analog_ly; }
    if (kb->analog_rx != 128 || kb->analog_ry != 128) { hs->analog_rx = kb->analog_rx; hs->analog_ry = kb->analog_ry; }
    if (kb->trigger_l2 > hs->trigger_l2) hs->trigger_l2 = kb->trigger_l2;
    if (kb->trigger_r2 > hs->trigger_r2) hs->trigger_r2 = kb->trigger_r2;
}
#endif

/* XInputGetState on a slot with nothing plugged in costs about 140 us (2 us on
 * a connected one), and the backend is polled at least once a frame: three
 * empty slots beside one pad were 0.6 ms of every frame on God of War HD's
 * main thread. An empty slot is looked at again once a second, which is how
 * soon a pad plugged in there is seen; the slots are staggered so one poll
 * never pays for all of them. */
#define PAD_EMPTY_RECHECK_MS 1000

/* input.deadzone: the share of a stick's travel read as centred, 0 to 0.9;
 * XInput's recommended 7849 of 32767 (0.24) by default. Read once, and after
 * ps3_pad_settings_changed. */
static volatile int s_pad_dz = -1, s_pad_vib = -1;
void ps3_pad_settings_changed(void) { s_pad_dz = s_pad_vib = -1; }

static short pad_deadzone(void)
{
    int dz = s_pad_dz;
    if (dz < 0) {
        double f = ps3_settings_num("input", "deadzone", NULL, PAD_STICK_DEADZONE / 32767.0);
        if (f < 0.0) f = 0.0;
        if (f > 0.9) f = 0.9;
        s_pad_dz = dz = (int)(f * 32767.0 + 0.5);
    }
    return (short)dz;
}
static unsigned long long s_pad_empty_until[PAD_MAX_HOST_PORTS];

/* A port's state from what a controller reports, XInput's way: sticks -32768..32767 with up positive, triggers
 * 0..255. Every controller goes through here, so they all have the same dead zone, the same stick_full and the
 * same trigger point. */
static void pad_fill(PadHostState* hs, u16 btns, short lx, short ly, short rx, short ry, u8 lt, u8 rt)
{
    if (lt > PAD_TRIGGER_THRESHOLD) btns |= CELL_PAD_CTRL_L2;
    if (rt > PAD_TRIGGER_THRESHOLD) btns |= CELL_PAD_CTRL_R2;
    hs->connected = 1;
    hs->buttons = btns;

    /* Analog sticks. PS3 Y axis is inverted vs XInput (up = 0). Reflect about
     * 128 (256 - x), NOT 255 - x: the latter turns a centered stick into 127,
     * whose bits (0x7F) alias SELECT+START and can make the guest self-exit.
     * (via sagemono, PR #42) */
    const short dz = pad_deadzone();
    const float full = pad_stick_full();
    if (full < 1.0f) {
        u8 vx, vy;
        pad_xinput_stick(lx, ly, dz, full, &vx, &vy);
        hs->analog_lx = vx;
        hs->analog_ly = (u8)(256 - vy);
        pad_xinput_stick(rx, ry, dz, full, &vx, &vy);
        hs->analog_rx = vx;
        hs->analog_ry = (u8)(256 - vy);
    } else {
        hs->analog_lx = pad_xinput_stick_to_u8(lx, dz);
        hs->analog_ly = (u8)(256 - pad_xinput_stick_to_u8(ly, dz));
        hs->analog_rx = pad_xinput_stick_to_u8(rx, dz);
        hs->analog_ry = (u8)(256 - pad_xinput_stick_to_u8(ry, dz));
    }

    /* Triggers */
    hs->trigger_l2 = lt;
    hs->trigger_r2 = rt;

    /* Pressure-sensitive buttons: XInput and SDL have digital only, so 0 or 255 */
    hs->press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
    hs->press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
    hs->press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
    hs->press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
    hs->press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
    hs->press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
    hs->press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
    hs->press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
    hs->press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
    hs->press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
}

/* Which XInput slots had a controller at the last look: its coming and going is in the log, as SDL3's is. A pad that
 * drops off the USB bus reads as unplugged here, and a log that does not say so leaves it to guesses. */
static int s_xi_seen[PAD_MAX_HOST_PORTS];

static void pad_poll_xinput(void)
{
    const unsigned long long now = pad_now_ms();
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (s_pad_empty_until[i] && now < s_pad_empty_until[i]) {
            s_host_state[i].connected = 0;
            continue;
        }
        XINPUT_STATE state;
        memset(&state, 0, sizeof(state));

        pad_step("XInputGetState");
        DWORD result = p_xi_get_state ? p_xi_get_state((DWORD)i, &state)
                                      : ERROR_DEVICE_NOT_CONNECTED;
        if (result != ERROR_SUCCESS) {
            if (s_xi_seen[i]) {
                s_xi_seen[i] = 0;
                printf("[cellPad] XInput controller on port %d disconnected\n", i);
            }
            pad_host_release(&s_host_state[i]);
            s_pad_empty_until[i] = now + PAD_EMPTY_RECHECK_MS
                                 + (unsigned long long)i * (PAD_EMPTY_RECHECK_MS / PAD_MAX_HOST_PORTS);
            continue;
        }
        if (!s_xi_seen[i]) {
            s_xi_seen[i] = 1;
            printf("[cellPad] XInput controller connected on port %d\n", i);
        }
        s_pad_empty_until[i] = 0;

        XINPUT_GAMEPAD* gp = &state.Gamepad;

        /* Map XInput buttons to PS3 CELL_PAD_CTRL_* */
        u16 btns = 0;
        if (gp->wButtons & XINPUT_GAMEPAD_BACK)           btns |= CELL_PAD_CTRL_SELECT;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_THUMB)     btns |= CELL_PAD_CTRL_L3;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB)    btns |= CELL_PAD_CTRL_R3;
        if (gp->wButtons & XINPUT_GAMEPAD_START)          btns |= CELL_PAD_CTRL_START;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_UP)        btns |= CELL_PAD_CTRL_UP;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT)     btns |= CELL_PAD_CTRL_RIGHT;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_DOWN)      btns |= CELL_PAD_CTRL_DOWN;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_LEFT)      btns |= CELL_PAD_CTRL_LEFT;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER)  btns |= CELL_PAD_CTRL_L1;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) btns |= CELL_PAD_CTRL_R1;
        if (gp->wButtons & XINPUT_GAMEPAD_Y)              btns |= CELL_PAD_CTRL_TRIANGLE;
        if (gp->wButtons & XINPUT_GAMEPAD_B)              btns |= CELL_PAD_CTRL_CIRCLE;
        if (gp->wButtons & XINPUT_GAMEPAD_A)              btns |= CELL_PAD_CTRL_CROSS;
        if (gp->wButtons & XINPUT_GAMEPAD_X)              btns |= CELL_PAD_CTRL_SQUARE;
        pad_fill(&s_host_state[i], btns, gp->sThumbLX, gp->sThumbLY, gp->sThumbRX, gp->sThumbRY,
                 gp->bLeftTrigger, gp->bRightTrigger);
        pad_first_press(i, "XInput", s_host_state[i].buttons);
    }
}

/* input.vibration off: the motors stay still. Read as the dead zone is. */
static int pad_vibration_on(void)
{
    int on = s_pad_vib;
    if (on < 0) s_pad_vib = on = ps3_settings_bool("input", "vibration", NULL, 1);
    return on;
}

/* Who reads each port, for the rumble: set by every poll. */
enum { PAD_OWN_NONE, PAD_OWN_XINPUT, PAD_OWN_SDL };
static int s_port_owner[PAD_MAX_HOST_PORTS];

#if PAD_SDL3
/* ---- SDL3, beside XInput ---------------------------------------------------
 * input.api says which controllers go through which:
 *   auto    XInput's controllers through XInput, as without SDL3; the others through SDL3, on the ports XInput leaves
 *           free (the lowest first, the same one back for a controller that left)
 *   xinput  XInput alone: SDL3 is not loaded
 *   sdl3    every controller through SDL3, XInput's too (SDL3 reads those with its own XInput driver)
 * The game is one player's, and a controller of each kind is still two players: a DualShock 4 behind DS4Windows is
 * an XInput pad and the DualShock 4 itself. Steam names the controllers it stands in for in
 * SDL_GAMECONTROLLER_IGNORE_DEVICES, which SDL3 reads; for DS4Windows, xinput (or HidHide) is the way out.
 *
 * SDL3.dll is loaded from the program's folder only, once, and without it, or without one of the functions below,
 * every controller is XInput's as before. SDL is read by polling, with its events off: nothing else reads them. */
#define PAD_SDL_FUNCS(X) X(SetHint) X(InitSubSystem) X(GetError) X(GetVersion) X(SetJoystickEventsEnabled)        \
    X(SetGamepadEventsEnabled) X(UpdateGamepads) X(GetGamepads) X(free) X(GetGamepadPathForID) X(GetGamepadNameForID) \
    X(GetGamepadGUIDForID) X(OpenGamepad) X(CloseGamepad) X(GamepadConnected) X(GetGamepadButton) X(GetGamepadAxis) \
    X(RumbleGamepad) X(GetGamepadName) X(GetGamepadType)
#define PAD_SDL_PTR(n) static __typeof__(&SDL_##n) p_SDL_##n;
PAD_SDL_FUNCS(PAD_SDL_PTR)

enum { PAD_API_AUTO, PAD_API_XINPUT, PAD_API_SDL3 };
static int s_api = -1;   /* as the last poll had it */

/* input.api now (PAD_API in the environment wins); its change closes what SDL3 had open, to be routed again. */
static int pad_api_read(void)
{
    const char* v = ps3_settings_str("input", "api", "PAD_API", "auto");
    return ps3_settings_ieq(v, "xinput") ? PAD_API_XINPUT : ps3_settings_ieq(v, "sdl3") ? PAD_API_SDL3 : PAD_API_AUTO;
}

static int s_sdl_ready;                                      /* 0 not tried yet, 1 ready, -1 not to be had */
static SDL_Gamepad*   s_sdl_pad[PAD_MAX_HOST_PORTS];         /* port p's controller through SDL3, or NULL */
static SDL_JoystickID s_sdl_pad_id[PAD_MAX_HOST_PORTS];
static SDL_GUID       s_sdl_port_guid[PAD_MAX_HOST_PORTS];   /* the last one each port had: it gets the port back */
static int            s_sdl_port_had[PAD_MAX_HOST_PORTS];
static int            s_sdl_pad_kind[PAD_MAX_HOST_PORTS];    /* PS3_PAD_KIND_*, by SDL's type of it */
static unsigned long long s_sdl_scan_ms;                     /* the last look for new ones (pad_now_ms) */
#define PAD_SDL_RESCAN_MS 500

static int pad_sdl_load(void)
{
    if (s_sdl_ready) return s_sdl_ready > 0;
    s_sdl_ready = -1;
    /* By its full path beside the program, and what it imports from there or System32: the program's folder alone
     * (LOAD_LIBRARY_SEARCH_APPLICATION_DIR) is where its imports are looked for too, and SETUPAPI and the rest are
     * not there (error 126). */
    wchar_t path[MAX_PATH + 16];
    const DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    wchar_t* slash = len && len < MAX_PATH ? wcsrchr(path, L'\\') : NULL;
    HMODULE m = NULL;
    if (slash) {
        wcscpy(slash + 1, L"SDL3.dll");
        pad_step("loading SDL3.dll");
        m = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!m) {
        printf("[cellPad] no SDL3.dll beside the program (error %lu): XInput's controllers only\n", GetLastError());
        return 0;
    }
#define PAD_SDL_GET(n)                                                                              \
    if (!(p_SDL_##n = (__typeof__(p_SDL_##n))(void (*)(void))GetProcAddress(m, "SDL_" #n))) {      \
        printf("[cellPad] SDL3.dll has no SDL_" #n ": XInput's controllers only\n");               \
        FreeLibrary(m);                                                                             \
        return 0;                                                                                   \
    }
    PAD_SDL_FUNCS(PAD_SDL_GET)
#undef PAD_SDL_GET
    /* XInput's controllers stay XInput's in SDL too: its XInput driver, with the path XInput#<slot>, which auto
     * leaves to this file's own. SDL 3.4 has the other ways to them off on Windows; off they stay. A variable of
     * the same name in the environment still wins over these. */
    p_SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    p_SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "0");
    p_SDL_SetHint(SDL_HINT_JOYSTICK_GAMEINPUT, "0");
    p_SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
    p_SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "1");
    /* SDL has no window of its own here: it would take the program for one in the background and drop the input. */
    p_SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    pad_step("SDL_InitSubSystem");
    if (!p_SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("[cellPad] SDL3 did not start (%s): XInput's controllers only\n", p_SDL_GetError());
        return 0;
    }
    p_SDL_SetJoystickEventsEnabled(false);
    p_SDL_SetGamepadEventsEnabled(false);
    const int v = p_SDL_GetVersion();
    printf("[cellPad] SDL %d.%d.%d for the controllers XInput does not read\n", SDL_VERSIONNUM_MAJOR(v),
           SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    s_sdl_ready = 1;
    return 1;
}

/* An XInput controller as SDL3 lists it: its XInput driver's path, or a HID path with Microsoft's IG_ in it. */
static int pad_sdl_is_xinput(SDL_JoystickID id)
{
    const char* path = p_SDL_GetGamepadPathForID(id);
    if (!path) return 0;
    if (!strncmp(path, "XInput#", 7)) return 1;
    for (const char* s = path; s[0] && s[1] && s[2]; s++)
        if ((s[0] == 'I' || s[0] == 'i') && (s[1] == 'G' || s[1] == 'g') && s[2] == '_') return 1;
    return 0;
}

/* Whose buttons a controller of this SDL type has. */
static int pad_sdl_kind(SDL_GamepadType t)
{
    switch (t) {
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5:
        return PS3_PAD_KIND_PLAYSTATION;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return PS3_PAD_KIND_NINTENDO;
    default:
        return PS3_PAD_KIND_XBOX;
    }
}

/* Port p's rumble state to its controller, with a fresh duration: SDL's runs out (see PAD_RUMBLE_HOLD_MS). */
static void pad_sdl_rumble_send(int p)
{
    SDL_Gamepad* gc = s_sdl_pad[p];
    if (!gc) return;
    PadRumble* r = &s_rumble[p];
    const int on = pad_vibration_on() && (r->lo || r->hi);
    pad_step("SDL_RumbleGamepad");
    p_SDL_RumbleGamepad(gc, on ? r->lo : 0, on ? r->hi : 0, on ? PAD_RUMBLE_HOLD_MS : 0);
    r->sent_ms = on ? pad_now_ms() : 0;
}

/* Close port p's controller: gone, handed to XInput, or the routing changed. The port's state is the caller's. */
static void pad_sdl_close(int p, int gone)
{
    SDL_Gamepad* gc = s_sdl_pad[p];
    if (!gc) return;
    pad_step("SDL_CloseGamepad");
    if (gone) printf("[cellPad] SDL3 controller on port %d disconnected\n", p);
    else      p_SDL_RumbleGamepad(gc, 0, 0, 0);
    p_SDL_CloseGamepad(gc);
    s_sdl_pad[p] = NULL;
    memset(&s_rumble[p], 0, sizeof s_rumble[p]);
}

/* Open what SDL3 lists that no port has yet and that is SDL3's to read, on the ports XInput leaves free. */
static void pad_sdl_scan(const int* xi)
{
    int n = 0;
    pad_step("SDL_GetGamepads");
    SDL_JoystickID* ids = p_SDL_GetGamepads(&n);
    if (!ids) return;
    for (int k = 0; k < n; k++) {
        const SDL_JoystickID id = ids[k];
        int open = 0;
        pad_step("SDL_GetGamepadPathForID");
        for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (s_sdl_pad[p] && s_sdl_pad_id[p] == id) open = 1;
        if (open || (s_api == PAD_API_AUTO && pad_sdl_is_xinput(id))) continue;
        const SDL_GUID guid = p_SDL_GetGamepadGUIDForID(id);
        int port = -1, back = 0;
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!xi[p] && !s_sdl_pad[p] && s_sdl_port_had[p] && !memcmp(&s_sdl_port_guid[p], &guid, sizeof guid)) {
                port = p;
                back = 1;
            }
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!xi[p] && !s_sdl_pad[p]) port = p;
        if (port < 0) break;   /* every port is read already */
        pad_step("SDL_OpenGamepad");
        SDL_Gamepad* gc = p_SDL_OpenGamepad(id);
        if (!gc) {
            printf("[cellPad] SDL3 controller %u did not open: %s\n", (unsigned)id, p_SDL_GetError());
            continue;
        }
        s_sdl_pad[port] = gc;
        s_sdl_pad_id[port] = id;
        s_sdl_port_guid[port] = guid;
        s_sdl_port_had[port] = 1;
        s_sdl_pad_kind[port] = pad_sdl_kind(p_SDL_GetGamepadType(gc));
        memset(&s_rumble[port], 0, sizeof s_rumble[port]);   /* nothing left over from before */
        p_SDL_RumbleGamepad(gc, 0, 0, 0);
        const char* name = p_SDL_GetGamepadName(gc);
        printf("[cellPad] SDL3 controller %s on port %d: %s\n", back ? "back" : "connected", port, name ? name : "?");
    }
    p_SDL_free(ids);
}

/* SDL's Y axis is down positive, XInput's up. */
static short pad_sdl_up(Sint16 v) { return v == -32768 ? 32767 : (short)-v; }
static u8 pad_sdl_trigger(Sint16 v) { return (u8)(v <= 0 ? 0 : v >> 7); }

/* The controllers SDL3 reads, into their ports; xi[p]: XInput has port p this poll. */
static void pad_poll_sdl(const int* xi)
{
    pad_step("SDL_UpdateGamepads");
    p_SDL_UpdateGamepads();
    int moved = 0;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        if (!s_sdl_pad[p]) continue;
        if (!p_SDL_GamepadConnected(s_sdl_pad[p])) {
            pad_sdl_close(p, 1);
            pad_host_release(&s_host_state[p]);
        } else if (xi[p]) {   /* an XInput controller came to this port: this one goes to a free one */
            pad_sdl_close(p, 0);
            moved = 1;
        }
    }
    const unsigned long long now = pad_now_ms();
    int free_port = 0;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (!xi[p] && !s_sdl_pad[p]) free_port = 1;
    if (free_port && (moved || !s_sdl_scan_ms || now - s_sdl_scan_ms >= PAD_SDL_RESCAN_MS)) {
        s_sdl_scan_ms = now;
        pad_sdl_scan(xi);
    }
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        SDL_Gamepad* gc = s_sdl_pad[p];
        if (!gc) continue;
        /* Keep a rumble the title set going (see PAD_RUMBLE_HOLD_MS). */
        if (s_rumble[p].sent_ms && now - s_rumble[p].sent_ms >= PAD_RUMBLE_RENEW_MS) pad_sdl_rumble_send(p);
        /* By position, as the PS3's: the bottom one is Cross on every pad, B on Nintendo's. */
        u16 btns = 0;
        pad_step("SDL_GetGamepadButton");
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_BACK))           btns |= CELL_PAD_CTRL_SELECT;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= CELL_PAD_CTRL_L3;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= CELL_PAD_CTRL_R3;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_START))          btns |= CELL_PAD_CTRL_START;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_UP))        btns |= CELL_PAD_CTRL_UP;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     btns |= CELL_PAD_CTRL_RIGHT;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      btns |= CELL_PAD_CTRL_DOWN;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      btns |= CELL_PAD_CTRL_LEFT;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= CELL_PAD_CTRL_L1;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= CELL_PAD_CTRL_R1;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_NORTH))          btns |= CELL_PAD_CTRL_TRIANGLE;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_EAST))           btns |= CELL_PAD_CTRL_CIRCLE;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_SOUTH))          btns |= CELL_PAD_CTRL_CROSS;
        if (p_SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_WEST))           btns |= CELL_PAD_CTRL_SQUARE;
        pad_fill(&s_host_state[p], btns,
                 p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_LEFTX), pad_sdl_up(p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_LEFTY)),
                 p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_RIGHTX), pad_sdl_up(p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_RIGHTY)),
                 pad_sdl_trigger(p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)),
                 pad_sdl_trigger(p_SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)));
        pad_first_press(p, "SDL3", s_host_state[p].buttons);
    }
}
#endif /* PAD_SDL3 */

/* Every controller there is, into its port: XInput's at its slot (slot n is port n), and with SDL3 the others on
 * the ports left free. */
static void pad_poll_host(void)
{
    int xi[PAD_MAX_HOST_PORTS];
#if PAD_SDL3
    const int api = pad_api_read();
    if (api != s_api) {   /* the routing changed (the launcher's setting): what SDL3 has open is routed again */
        for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (s_sdl_ready > 0 && s_sdl_pad[p]) pad_sdl_close(p, 0);
        s_api = api;
    }
    if (api != PAD_API_SDL3) pad_poll_xinput();
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) xi[p] = api != PAD_API_SDL3 && s_host_state[p].connected;
    if (api != PAD_API_XINPUT && pad_sdl_load()) pad_poll_sdl(xi);
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        s_port_owner[p] = xi[p] ? PAD_OWN_XINPUT : s_sdl_ready > 0 && s_sdl_pad[p] ? PAD_OWN_SDL : PAD_OWN_NONE;
        if (!s_port_owner[p]) pad_host_release(&s_host_state[p]);
    }
#else
    pad_poll_xinput();
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        xi[p] = s_host_state[p].connected;
        s_port_owner[p] = xi[p] ? PAD_OWN_XINPUT : PAD_OWN_NONE;
    }
#endif
}

/* The controllers there are now, for the launcher: how many, and in out the first one's name and how it is read.
 * api: what input.api would be ("auto", "xinput", "sdl3"; NULL: the setting). Only looks: opens nothing and touches
 * no port, and the game reads its own settings when it starts. */
int ps3_pad_host_describe(const char* api_name, char* out, size_t n)
{
    int count = 0;
    out[0] = 0;
    pad_lock();
    pad_step("loading XInput");
    pad_xinput_load();
#if PAD_SDL3
    const int api = !api_name ? pad_api_read() : ps3_settings_ieq(api_name, "xinput") ? PAD_API_XINPUT
                  : ps3_settings_ieq(api_name, "sdl3") ? PAD_API_SDL3 : PAD_API_AUTO;
#else
    (void)api_name;
#endif
    pad_step("XInputGetState");
    for (int i = 0; i < PAD_MAX_HOST_PORTS && p_xi_get_state; i++) {
#if PAD_SDL3
        if (api == PAD_API_SDL3) break;
#endif
        XINPUT_STATE st;
        if (p_xi_get_state((DWORD)i, &st) != ERROR_SUCCESS) continue;
        if (!count++) snprintf(out, n, "XInput controller");
    }
#if PAD_SDL3
    if (api != PAD_API_XINPUT && pad_sdl_load()) {
        pad_step("SDL_UpdateGamepads");
        p_SDL_UpdateGamepads();
        int k = 0;
        pad_step("SDL_GetGamepads");
        SDL_JoystickID* ids = p_SDL_GetGamepads(&k);
        for (int j = 0; ids && j < k; j++) {
            const int xinput = pad_sdl_is_xinput(ids[j]);
            const char* name = p_SDL_GetGamepadNameForID(ids[j]);
            if (api == PAD_API_AUTO && xinput) {   /* counted above; SDL3 knows its name */
                if (count && !strcmp(out, "XInput controller") && name) snprintf(out, n, "%s (XInput)", name);
                continue;
            }
            if (!count++) snprintf(out, n, "%s (SDL3)", name ? name : "Controller");
        }
        if (ids) p_SDL_free(ids);
    }
#endif
    pad_unlock();
    return count;
}

static void pad_init_backend(void)
{
    /* XInput needs no explicit init, only the run-time load of the DLL; SDL3 is loaded at the first poll that wants it. */
    pad_xinput_load();
}

static void pad_shutdown_backend(void)
{
    /* XInput needs no explicit shutdown */
#if PAD_SDL3
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (s_sdl_ready > 0 && s_sdl_pad[p]) pad_sdl_close(p, 0);
#endif
}

#endif /* PAD_BACKEND_XINPUT */

/* ---------------------------------------------------------------------------
 * SDL2 backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_SDL2

static u8 pad_sdl_axis_to_u8(int raw)
{
    /* SDL axis: -32768..32767 -> 0..255 with center at 128 */
    int val = ((raw + 32768) * 255) / 65535;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

static u8 pad_sdl_trigger_to_u8(int raw)
{
    /* SDL trigger: 0..32767 -> 0..255 */
    int val = (raw * 255) / 32767;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

/* Send port i's rumble state to its controller, with a fresh duration. */
static void pad_sdl_rumble_send(int i)
{
    SDL_GameController* gc = s_sdl_controllers[i];
    if (!gc) return;
    PadRumble* r = &s_rumble[i];
    const int on = r->lo || r->hi;
    SDL_GameControllerRumble(gc, r->lo, r->hi, on ? PAD_RUMBLE_HOLD_MS : 0);
    r->sent_ms = on ? pad_now_ms() : 0;
}

/* ---- hot-plug ------------------------------------------------------------
 * A DualSense over Bluetooth drops off when it is switched off or idles, and
 * comes back as a NEW SDL device (a new instance id, maybe another index).
 * This used to open controllers by device index == PS3 port and ask
 * SDL_IsGameController(port) again on every poll. With Homebrew's SDL2, which
 * is sdl2-compat over SDL3, a device index is resolved through a list that is
 * refreshed only by SDL_NumJoysticks() or by the SDL2 event filter (installed
 * with an SDL window, which the Metal build never makes): the list kept the
 * switched-off pad's instance id, SDL_IsGameController(0) stayed false, and
 * the pad that came back was never opened until the game was restarted.
 *
 * Now each poll drains SDL's joystick/controller events (nothing else here
 * reads them, and without a window nothing else does either, so they piled up
 * in the queue), closes a controller SDL says is gone, by its own handle, and
 * on a device event -- or every PAD_SDL_RESCAN_MS while a port is free, in
 * case a window's event loop ate the event -- walks the device list from
 * SDL_NumJoysticks() and opens every game controller that is not open yet:
 * into the port its GUID had last (the same pad reconnecting gets its port
 * back), else the lowest free one. A new controller starts with its motors
 * off and no rumble left over. The port reads connected again on the next
 * poll, and cellPadGetInfo/GetInfo2/PeriphGetInfo flag the change once with
 * CELL_PAD_STATUS_ASSIGN_CHANGES (port 0 is the virtual pad and never reads
 * disconnected). */
#define PAD_SDL_RESCAN_MS 1000

static int pad_sdl_port_of(SDL_JoystickID id)
{
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++)
        if (s_sdl_controllers[p] && s_sdl_ids[p] == id) return p;
    return -1;
}

/* Close port p's controller (gone, or shutting down). */
static void pad_sdl_close(int p, int gone)
{
    SDL_GameController* gc = s_sdl_controllers[p];
    if (!gc) return;
    if (gone) fprintf(stderr, "[cellPad] SDL controller on port %d disconnected (instance %d)\n", p, (int)s_sdl_ids[p]);
    else      SDL_GameControllerRumble(gc, 0, 0, 0);
    SDL_GameControllerClose(gc);
    s_sdl_controllers[p] = NULL;
    s_sdl_ids[p] = -1;
    memset(&s_rumble[p], 0, sizeof s_rumble[p]);
    pad_host_release(&s_host_state[p]);
}

/* Open every game controller SDL lists that no port has yet. */
static void pad_sdl_scan(void)
{
    const int n = SDL_NumJoysticks();   /* also refreshes sdl2-compat's index list */
    for (int idx = 0; idx < n; idx++) {
        if (!SDL_IsGameController(idx)) continue;
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(idx);
        if (id < 0 || pad_sdl_port_of(id) >= 0) continue;
        const SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(idx);
        int port = -1, back = 0;
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!s_sdl_controllers[p] && s_sdl_had[p] && !memcmp(&s_sdl_last_guid[p], &guid, sizeof guid)) { port = p; back = 1; }
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!s_sdl_controllers[p]) port = p;
        if (port < 0) return;                 /* every port has a controller */
        SDL_GameController* gc = SDL_GameControllerOpen(idx);
        if (!gc) {
            fprintf(stderr, "[cellPad] SDL controller %d: open failed: %s\n", idx, SDL_GetError());
            continue;
        }
        s_sdl_controllers[port] = gc;
        s_sdl_ids[port] = id;
        s_sdl_last_guid[port] = guid;
        s_sdl_had[port] = 1;
        memset(&s_rumble[port], 0, sizeof s_rumble[port]);   /* nothing left over from before */
        SDL_GameControllerRumble(gc, 0, 0, 0);
        const char* name = SDL_GameControllerName(gc);
        fprintf(stderr, "[cellPad] SDL controller %s on port %d: %s (instance %d)%s\n",
                back ? "reconnected" : "connected", port, name ? name : "?", (int)id,
                SDL_GameControllerHasRumble(gc) ? "" : " (no rumble)");
    }
}

/* Device changes since the last poll; force = scan now (init). */
static void pad_sdl_hotplug(int force)
{
    int changed = force;
    SDL_Event ev[32];
    int got;
    /* SDL_JOYAXISMOTION (0x600) up to the touch events (0x700): every
     * joystick and game controller event, which only this file uses. */
    while ((got = SDL_PeepEvents(ev, 32, SDL_GETEVENT, SDL_JOYAXISMOTION, SDL_JOYAXISMOTION + 0xFF)) > 0)
        for (int i = 0; i < got; i++)
            if (ev[i].type == SDL_JOYDEVICEADDED || ev[i].type == SDL_JOYDEVICEREMOVED ||
                ev[i].type == SDL_CONTROLLERDEVICEADDED || ev[i].type == SDL_CONTROLLERDEVICEREMOVED)
                changed = 1;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++)
        if (s_sdl_controllers[p] && !SDL_GameControllerGetAttached(s_sdl_controllers[p])) {
            pad_sdl_close(p, 1);
            changed = 1;
        }
    int free_port = 0;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (!s_sdl_controllers[p]) free_port = 1;
    if (!free_port) return;
    const unsigned long long now = pad_now_ms();
    if (!changed && s_sdl_scan_ms && now - s_sdl_scan_ms < PAD_SDL_RESCAN_MS) return;
    s_sdl_scan_ms = now;
    pad_sdl_scan();
}

static void pad_poll_sdl2(void)
{
    pad_step("SDL_GameControllerUpdate");
    SDL_GameControllerUpdate();
    pad_step("SDL2's controller list");
    pad_sdl_hotplug(0);
    pad_step("SDL_GameControllerGetButton");

    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        SDL_GameController* gc = s_sdl_controllers[i];
        if (!gc) {
            pad_host_release(&s_host_state[i]);
            memset(&s_rumble[i], 0, sizeof s_rumble[i]);
            continue;
        }

        s_host_state[i].connected = 1;

        /* Keep a rumble the title set going (see PAD_RUMBLE_HOLD_MS). */
        if (s_rumble[i].sent_ms && pad_now_ms() - s_rumble[i].sent_ms >= PAD_RUMBLE_RENEW_MS)
            pad_sdl_rumble_send(i);

        u16 btns = 0;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_BACK))          btns |= CELL_PAD_CTRL_SELECT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSTICK))     btns |= CELL_PAD_CTRL_L3;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    btns |= CELL_PAD_CTRL_R3;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_START))         btns |= CELL_PAD_CTRL_START;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP))       btns |= CELL_PAD_CTRL_UP;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))    btns |= CELL_PAD_CTRL_RIGHT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN))     btns |= CELL_PAD_CTRL_DOWN;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT))     btns |= CELL_PAD_CTRL_LEFT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  btns |= CELL_PAD_CTRL_L1;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btns |= CELL_PAD_CTRL_R1;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_Y))             btns |= CELL_PAD_CTRL_TRIANGLE;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_B))             btns |= CELL_PAD_CTRL_CIRCLE;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A))             btns |= CELL_PAD_CTRL_CROSS;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_X))             btns |= CELL_PAD_CTRL_SQUARE;

        /* Triggers via axis */
        int lt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lt > 3000) btns |= CELL_PAD_CTRL_L2;
        if (rt > 3000) btns |= CELL_PAD_CTRL_R2;

        s_host_state[i].buttons = btns;

        /* Analog sticks */
        s_host_state[i].analog_lx = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX));
        s_host_state[i].analog_ly = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY));
        s_host_state[i].analog_rx = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX));
        s_host_state[i].analog_ry = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY));

        /* Triggers */
        s_host_state[i].trigger_l2 = pad_sdl_trigger_to_u8(lt);
        s_host_state[i].trigger_r2 = pad_sdl_trigger_to_u8(rt);

        /* Pressure: SDL has digital buttons, so 0 or 255 */
        s_host_state[i].press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        s_host_state[i].press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        s_host_state[i].press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        s_host_state[i].press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        s_host_state[i].press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        s_host_state[i].press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        s_host_state[i].press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        s_host_state[i].press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        s_host_state[i].press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        s_host_state[i].press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
        pad_first_press(i, "SDL2", btns);
    }
}

static void pad_init_backend(void)
{
    if (!s_sdl_inited) {
        if (SDL_WasInit(SDL_INIT_GAMECONTROLLER) == 0) {
            /* The game is not always the focused app: on macOS its window
             * can belong to another process (the launcher in
             * tools/host_window), and then this process is never in the
             * foreground. Controller input must not depend on focus. The
             * hint stops SDL dropping joystick events while it has no
             * focused window and lets Apple's GameController framework
             * deliver them to a background process
             * (GCController.shouldMonitorBackgroundEvents). The HIDAPI
             * drivers (DualShock 4, DualSense) read IOKit directly and never
             * cared. SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=0 in the
             * environment still wins over this. */
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
        }
        s_sdl_inited = 1;
    }
    memset(s_sdl_controllers, 0, sizeof(s_sdl_controllers));
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) s_sdl_ids[p] = -1;

    /* Open any controllers already connected */
    pad_sdl_hotplug(1);
}

static void pad_shutdown_backend(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) pad_sdl_close(i, 0);
    memset(s_rumble, 0, sizeof s_rumble);
}

#endif /* PAD_BACKEND_SDL2 */

/* ---------------------------------------------------------------------------
 * Poll dispatcher
 * -----------------------------------------------------------------------*/

/* Re-poll the host at most every PAD_POLL_INTERVAL_MS; serve cached state in
 * between.
 *
 * XInputGetState is a driver call, and on a slot with nothing plugged in it is
 * an expensive one: measured at 97.6 us for a sweep of the 7 host ports on a
 * machine with no controller attached. cellPadGetData ran that sweep on EVERY
 * call, and a guest that polls the pad from a spin loop -- The Simpsons Arcade
 * Game does, in its input stage -- therefore spends its whole main thread
 * inside the input driver.
 *
 * 4 ms is 250 Hz, well above the 60 Hz a title can actually observe (and above
 * a real DualShock 3's own report rate), so no game can tell the difference,
 * including one sampling for button-press edges. */
#define PAD_POLL_INTERVAL_MS 4

static unsigned long long pad_now_ms(void)
{
#ifdef _WIN32
    /* Not GetTickCount64: it moves every 15.6 ms, whatever the interval above says. */
    static LARGE_INTEGER hz;
    LARGE_INTEGER q;
    if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&q);
    return (unsigned long long)q.QuadPart * 1000ull / (unsigned long long)hz.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull +
           (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

#if PAD_BACKEND_XINPUT
/* ps3_pad_kind (cellPad.h): kept by each poll, before the keyboard goes into port 0's state. Only something new
 * counts, not what is held: a stick that drifts, or a trigger left resting on something, does not keep the keyboard
 * from being the one in use. */
static volatile long s_pad_kind;
int ps3_pad_kind(void) { return (int)s_pad_kind; }

static int pad_port_kind(int p)
{
#if PAD_SDL3
    if (s_port_owner[p] == PAD_OWN_SDL) return s_sdl_pad_kind[p];
#endif
    return PS3_PAD_KIND_XBOX;
}

/* For a port's own window (cellPad.h). The left stick counts as the d-pad from half its way. */
int ps3_pad_controllers_read(u16* buttons, int* kind)
{
    int n = 0;
    *buttons = 0;
    *kind = PS3_PAD_KIND_NONE;
    if (pad_device() == PAD_DEV_NONE) return 0;
    pad_lock();
    if (!p_xi_get_state) pad_xinput_load();
    pad_poll_host();
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        const PadHostState* hs = &s_host_state[p];
        if (!hs->connected) continue;
        u16 b = hs->buttons;
        if (hs->analog_ly < 64)  b |= CELL_PAD_CTRL_UP;
        if (hs->analog_ly > 191) b |= CELL_PAD_CTRL_DOWN;
        if (hs->analog_lx < 64)  b |= CELL_PAD_CTRL_LEFT;
        if (hs->analog_lx > 191) b |= CELL_PAD_CTRL_RIGHT;
        if (!n++ || (b && !*buttons)) *kind = pad_port_kind(p);
        *buttons |= b;
    }
    pad_unlock();
    return n;
}

void ps3_pad_controllers_close(void)
{
    pad_lock();
    pad_shutdown_backend();
    pad_unlock();
}

typedef struct { u16 buttons; u8 pushed; } PadSeen;   /* pushed: bit 0 the left stick, bit 1 the right */
static int pad_news(PadSeen* seen, const PadHostState* hs)
{
    const u8 at[2][2] = { { hs->analog_lx, hs->analog_ly }, { hs->analog_rx, hs->analog_ry } };
    const u16 before = seen->buttons;
    int news = (hs->buttons & ~before) != 0;
    seen->buttons = hs->buttons;
    for (int s = 0; s < 2; s++) {
        const int dx = abs((int)at[s][0] - 128), dy = abs((int)at[s][1] - 128), reach = dx > dy ? dx : dy;
        if (reach >= 64 && !(seen->pushed & (1u << s))) { seen->pushed |= (u8)(1u << s); news = 1; }
        else if (reach < 40) seen->pushed &= (u8)~(1u << s);
    }
    return news;
}

/* kb: the keyboard as this poll read it, NULL when it is not read; pads: whether the controllers were. */
static void pad_track_kind(const PadHostState* kb, int pads)
{
    static PadSeen seen[PAD_MAX_HOST_PORTS], kb_seen;
    static int by = -1;   /* the port the kind is of; PAD_MAX_HOST_PORTS the keyboard, -1 none yet */
    static int pressed;   /* by: by a press, not only for being there */
    int first = -1, now = by;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        if (!pads || !s_host_state[p].connected) {
            memset(&seen[p], 0, sizeof seen[p]);
            if (by == p) { now = by = -1; pressed = 0; }
            continue;
        }
        if (first < 0) first = p;
        if (pad_news(&seen[p], &s_host_state[p])) { now = p; pressed = 1; }
    }
    if (kb && pad_news(&kb_seen, kb)) { now = PAD_MAX_HOST_PORTS; pressed = 1; }
    if (!pressed) now = first >= 0 ? first : kb ? PAD_MAX_HOST_PORTS : -1;
    by = now;
    s_pad_kind = now < 0 ? PS3_PAD_KIND_NONE : now == PAD_MAX_HOST_PORTS ? PS3_PAD_KIND_KEYBOARD : pad_port_kind(now);
}
#endif

static void pad_poll_backend(void)
{
    static unsigned long long s_last_ms = 0;
    unsigned long long now = pad_now_ms();
    if (s_last_ms && now - s_last_ms < PAD_POLL_INTERVAL_MS) return;
    if (!pad_lock_try()) {   /* another thread is polling: its result serves this read */
        pad_lock_waited();
        return;
    }
    s_last_ms = now;
    /* A real pad streams reports at roughly this rate whether or not anything
     * changed, and libpad buffers them; a fresh sweep is a fresh report for
     * every port. cellPadGetData hands each one out exactly once. */
    for (int _i = 0; _i < PAD_MAX_HOST_PORTS; _i++) s_data_fresh[_i] = 1;

    const int dev = pad_device();
    if (dev == PAD_DEV_NONE) {
        PadHostState* hs = &s_host_state[0];
        hs->buttons = 0;
        hs->analog_lx = hs->analog_ly = 128;
        hs->analog_rx = hs->analog_ry = 128;
        hs->connected = 1;
    }
    if (dev != PAD_DEV_KEYBOARD && dev != PAD_DEV_NONE) {
#if PAD_BACKEND_XINPUT
        pad_poll_host();
#elif PAD_BACKEND_SDL2
        pad_poll_sdl2();
#endif
    }
#ifdef _WIN32
    /* The keyboard into port 0: by itself with Keyboard only or when the poll
     * above found no controller there, else beside the controller it has just
     * read. */
    if (dev == PAD_DEV_AUTO || dev == PAD_DEV_KEYBOARD) {
        pad_step("GetAsyncKeyState");
        pad_poll_keyboard();
#if PAD_BACKEND_XINPUT
        pad_track_kind(&s_kb, dev == PAD_DEV_AUTO);
#endif
        if (dev == PAD_DEV_KEYBOARD || !s_host_state[0].connected) s_host_state[0] = s_kb;
        else pad_kb_beside(&s_host_state[0], &s_kb);
    }
#if PAD_BACKEND_XINPUT
    else pad_track_kind(NULL, dev == PAD_DEV_PAD);
#endif
#endif
    pad_track_assign();
    if (s_sampling)
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
            const PadHostState* hs = &s_host_state[i];
            const int dx = abs((int)hs->analog_rx - 128), dy = abs((int)hs->analog_ry - 128);
            const int reach = dx > dy ? dx : dy;
            s_latch_buttons[i] |= hs->buttons;
            if (reach > s_flick[i].reach) {
                s_flick[i].reach = reach;
                s_flick[i].rx = hs->analog_rx;
                s_flick[i].ry = hs->analog_ry;
            }
        }
    pad_unlock();
}

/* A packet goes out: what happened since the last one goes with it. */
static void pad_take(u32 port, PadHostState* hs)
{
    if (!s_sampling || port >= PAD_MAX_HOST_PORTS) return;
    pad_lock();
    pad_step("a report for the game");
    hs->buttons |= s_latch_buttons[port];
    s_latch_buttons[port] = 0;
    const int reach = s_flick[port].reach;
    const u8 rx = s_flick[port].rx, ry = s_flick[port].ry;
    s_flick[port].reach = 0;
    pad_unlock();
    if (pad_flick_hold() && reach >= PAD_FLICK_REACH) {
        s_flick[port].hold = pad_flick_hold();
        s_flick[port].hold_rx = rx;
        s_flick[port].hold_ry = ry;
    }
    if (s_flick[port].hold > 0) {
        s_flick[port].hold--;
        hs->analog_rx = s_flick[port].hold_rx;
        hs->analog_ry = s_flick[port].hold_ry;
    }
}

#ifdef _WIN32
static DWORD WINAPI pad_sampler(LPVOID unused)
{
    (void)unused;
    for (;;) {
        if (s_pad_initialized) pad_poll_backend();
        Sleep(PAD_POLL_INTERVAL_MS);
    }
}
#endif

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

static void pad_rp_load(void);
static int s_rp_on;

s32 cellPadInit(u32 max_connect)
{
    printf("[cellPad] Init(max_connect=%u)\n", max_connect);

    if (s_pad_initialized)
        return CELL_PAD_ERROR_ALREADY_OPENED;

    /* The bound is the 127-slot pad table, not the 7 ports: larger requests
     * are accepted and clamped. Resistance: Fall of Man asks for 8; rejected,
     * the library stayed closed, every GetInfo failed and the title never
     * polled the pad -- stuck on "Press the START button". */
    if (max_connect == 0 || max_connect > 127)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_pad_initialized = 1;
    s_max_connect = max_connect > CELL_PAD_MAX_PORT_NUM ? CELL_PAD_MAX_PORT_NUM : max_connect;
    memset(s_port_setting, 0, sizeof(s_port_setting));
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
        pad_host_release(&s_host_state[i]);

    pad_lock();
    pad_step("opening the controllers");
    pad_init_backend();
    pad_unlock();

    /* PAD_RECORD and PAD_REPLAY, before the title's first read (see cellPad_record_to). */
    { const char* e = getenv("PAD_RECORD"); if (e && *e) cellPad_record_to(e); }
    if (s_rp_on < 0) pad_rp_load();

    /* Do an initial poll to detect connected controllers */
    pad_poll_backend();
#ifdef _WIN32
    if (!s_sampling && (pad_flick_hold() || pad_stick_full() < 1.0f)) {
        s_sampling = 1;
        HANDLE t = CreateThread(NULL, 0, pad_sampler, NULL, 0, NULL);
        if (t) CloseHandle(t);
        else s_sampling = 0;
    }
#endif
    /* What is there at start is the baseline; only later changes are
     * flagged CELL_PAD_STATUS_ASSIGN_CHANGES. */
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_port_reported[i] = s_host_state[i].connected || i == 0;
        s_port_changed[i] = 0;
    }

    return CELL_OK;
}

s32 cellPadEnd(void)
{
    printf("[cellPad] End()\n");

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    pad_lock();
    pad_step("closing the controllers");
    pad_shutdown_backend();
    pad_unlock();

    s_pad_initialized = 0;
    s_max_connect = 0;
    return CELL_OK;
}

void cellPad_poll(void)
{
    if (s_pad_initialized) {
        pad_poll_backend();
    }
}

/* ---------------------------------------------------------------------------
 * Recording what the title read from the pad, and playing it back
 *
 * cellPad_record_to(path), which the port calls for a session it logs, or
 * PAD_RECORD=<file> writes what port 0 hands the title, a line each time it
 * changes, each pause in the title's reads of 250 ms or more, and each file
 * the title opens and thread it starts (g_ps3_mark_hook):
 *
 *   p <ms> <flips> <buttons> <rx> <ry> <lx> <ly> [<12 pressure bytes>]
 *   g <ms> <flips> <pause>
 *   m <ms> <flips> open <guest path> | thread <name>
 *
 * <ms> counts from the title's first read of port 0, <flips> is the guest's
 * flip count, <buttons> is (DIGITAL2 << 8) | DIGITAL1 in hex, as PAD_SCRIPT and
 * PAD_FILE take it. The pressure bytes are there while the title has them on
 * (CELL_PAD_SETTING_PRESS_ON).
 *
 * PAD_REPLAY=<file> hands the title what a recording says in place of the host
 * pad; PAD_SCRIPT, PAD_FILE and PAD_STICK still act on top of it. Played by the
 * clock alone a recording goes astray at the first load that takes longer or
 * shorter than it did. God of War: Ascension reads the pad all through a load,
 * so a pause in its reads does not show one; the files it opens do. The playback
 * runs on a clock of its own:
 *   - each pause between reads counts as 250 ms at most, in the recording as in
 *     this run: a frame that took a second moved the title on by one frame, not
 *     by a second;
 *   - the marks keep it from running ahead. Where the recording had nothing
 *     pressed (a load, a menu coming up), it waits at a recorded mark, with nothing
 *     pressed, until this run has made it too (the same text, as many times); one
 *     this run makes also passes the recorded marks before it, if it was recorded
 *     less than 10 s ahead of the playback. A mark met while the recording was
 *     being played is not waited for: streaming comes when it comes, and holding
 *     a stick through the wait walked the player off the route. It does not jump
 *     ahead when this run is the faster: what the recording pressed then comes a
 *     little later, but all of it comes. A mark that does not come in 5 s is
 *     passed over, with the others of the next second, and its text is no longer
 *     waited for.
 * The playback holds the last report at the recording's end.
 * -----------------------------------------------------------------------*/
#define PAD_REC_N      18      /* button[2..19]: the digital words, the sticks, the pressure */
#define PAD_REC_PAUSE  250     /* ms: a pause written down, and the most one counts for */

/* The runtime's: called at each file the title opens and thread it starts (sys_ppu_thread.c). */
extern void (*g_ps3_mark_hook)(const char* kind, const char* text);
static void pad_mark(const char* kind, const char* text);

static FILE* s_rec;
static volatile char s_rec_lock;
static unsigned long long s_rec_t0, s_rec_read, s_rec_flushed;
static u16 s_rec_last[PAD_REC_N];
static int s_rec_have;

static void rec_lock(void)   { while (__atomic_test_and_set(&s_rec_lock, __ATOMIC_ACQUIRE)) pad_yield(); }
static void rec_unlock(void) { __atomic_clear(&s_rec_lock, __ATOMIC_RELEASE); }

void cellPad_record_to(const char* path)
{
    if (s_rec || !path || !*path) return;
    s_rec = fopen(path, "w");
    if (!s_rec) { printf("[cellPad] could not record the pad to %s\n", path); return; }
    fprintf(s_rec, "# ps3recomp pad recording 1: p <ms> <flips> <buttons> <rx> <ry> <lx> <ly> "
                   "[<12 pressure bytes>]; g <ms> <flips> <pause ms>; m <ms> <flips> open <path> | thread <name>\n");
    g_ps3_mark_hook = pad_mark;
    printf("[cellPad] recording the pad to %s\n", path);
}

/* A read of port 0: the recording's clock starts at the first, and a pause
 * before one is written down. */
static void pad_rec_read(unsigned long long now)
{
    rec_lock();
    if (!s_rec_t0) {
        s_rec_t0 = now;
    } else if (now - s_rec_read >= PAD_REC_PAUSE) {
        const unsigned ms = (unsigned)(now - s_rec_t0), pause = (unsigned)(now - s_rec_read);
        fprintf(s_rec, "g %u %u %u\n", ms, cellGcm_flip_request_count(), pause);
        if (pause >= 1000)
            printf("[cellPad] the title read no pad for %.1f s, until %.1f s\n", pause / 1000.0, ms / 1000.0);
    }
    s_rec_read = now;
    rec_unlock();
}

/* A report port 0 hands the title: written down when it differs from the last. */
static void pad_rec_report(const u16* b, int press, unsigned long long now)
{
    u16 v[PAD_REC_N];
    for (int i = 0; i < PAD_REC_N; i++) v[i] = (i < 6 || press) ? b[CELL_PAD_BTN_OFFSET_DIGITAL1 + i] : 0;
    rec_lock();
    if (!s_rec_t0 || now < s_rec_t0) { rec_unlock(); return; }
    if (!s_rec_have || memcmp(v, s_rec_last, sizeof v)) {
        memcpy(s_rec_last, v, sizeof v);
        s_rec_have = 1;
        fprintf(s_rec, "p %u %u %04X %u %u %u %u", (unsigned)(now - s_rec_t0), cellGcm_flip_request_count(),
                (unsigned)(((v[1] & 0xFF) << 8) | (v[0] & 0xFF)), v[2], v[3], v[4], v[5]);
        if (press)
            for (int i = 6; i < PAD_REC_N; i++) fprintf(s_rec, " %u", v[i]);
        fputc('\n', s_rec);
    }
    if (now - s_rec_flushed >= 1000) { fflush(s_rec); s_rec_flushed = now; }
    rec_unlock();
}

typedef struct { unsigned ms; u16 v[PAD_REC_N]; } PadRpReport;   /* ms on the playback's clock */
static PadRpReport* s_rp;
static int s_rp_n, s_rp_i;
static int s_rp_on = -1;
static unsigned long long s_rp_clock, s_rp_read;
static int s_rp_said_end;
static volatile char s_rp_lock;

/* The recorded marks, in order, and each text's marks in order: a mark this run
 * makes is the recording's mark of the same text and count. */
typedef struct { unsigned ms; int text; int got; } PadRpMark;   /* got: this run made it */
typedef struct { unsigned h; char* s; int* at; int n, cap, seen, shaky; } PadRpText;
static PadRpMark* s_rpm;
static int s_rpm_n, s_rpm_next;
static PadRpText* s_rpt;
static unsigned s_rpt_cap;                 /* a power of two, open addressing */
static unsigned long long s_rpm_hold;      /* since when the clock waits at s_rpm_next; 0: it does not */
static int s_rpm_said;                     /* that wait was reported */

static unsigned rpt_hash(const char* s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

/* A text's entry; with add, made if new. NULL when not there (or no room). */
static PadRpText* rpt_find(const char* s, int add)
{
    if (!s_rpt_cap) return NULL;
    const unsigned h = rpt_hash(s);
    for (unsigned i = h & (s_rpt_cap - 1), k = 0; k < s_rpt_cap; i = (i + 1) & (s_rpt_cap - 1), k++) {
        PadRpText* e = &s_rpt[i];
        if (!e->s) {
            if (!add) return NULL;
            e->h = h;
            e->s = (char*)malloc(strlen(s) + 1);
            if (!e->s) return NULL;
            strcpy(e->s, s);
            return e;
        }
        if (e->h == h && !strcmp(e->s, s)) return e;
    }
    return NULL;
}

static void pad_mark(const char* kind, const char* text);

static void pad_rp_load(void)
{
    s_rp_on = 0;
    const char* path = getenv("PAD_REPLAY");
    if (!path || !*path) return;
    FILE* f = fopen(path, "r");
    if (!f) { printf("[cellPad] PAD_REPLAY: cannot open %s\n", path); return; }
    int cap = 4096, mcap = 1024;
    s_rp = (PadRpReport*)malloc((size_t)cap * sizeof *s_rp);
    s_rpm = (PadRpMark*)malloc((size_t)mcap * sizeof *s_rpm);
    s_rpt_cap = 8192;
    s_rpt = (PadRpText*)calloc(s_rpt_cap, sizeof *s_rpt);
    unsigned long long cut = 0;   /* what the pauses' excess took off the clock so far */
    char line[640];
    while (s_rp && s_rpm && s_rpt && fgets(line, sizeof line, f)) {
        unsigned a[19];
        if (line[0] == 'g') {
            if (sscanf(line + 1, "%u %u %u", &a[0], &a[1], &a[2]) != 3 || a[2] < PAD_REC_PAUSE) continue;
            cut += a[2] - PAD_REC_PAUSE;
        } else if (line[0] == 'm') {
            int at = 0;
            if (sscanf(line + 1, "%u %u %n", &a[0], &a[1], &at) != 2 || !at) continue;
            char* s = line + 1 + at;
            s[strcspn(s, "\r\n")] = 0;
            PadRpText* e = rpt_find(s, 1);
            if (!e) continue;
            if (e->n == e->cap) {
                int* n = (int*)realloc(e->at, (size_t)(e->cap = e->cap ? e->cap * 2 : 4) * sizeof *e->at);
                if (!n) continue;
                e->at = n;
            }
            if (s_rpm_n == mcap) {
                PadRpMark* n = (PadRpMark*)realloc(s_rpm, (size_t)(mcap *= 2) * sizeof *s_rpm);
                if (!n) break;
                s_rpm = n;
            }
            e->at[e->n++] = s_rpm_n;
            s_rpm[s_rpm_n].ms = a[0] > cut ? (unsigned)(a[0] - cut) : 0;
            s_rpm[s_rpm_n].text = (int)(e - s_rpt);
            s_rpm[s_rpm_n].got = 0;
            s_rpm_n++;
        } else if (line[0] == 'p') {
            const int k = sscanf(line + 1, "%u %u %x %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u",
                                 &a[0], &a[1], &a[2], &a[3], &a[4], &a[5], &a[6], &a[7], &a[8], &a[9],
                                 &a[10], &a[11], &a[12], &a[13], &a[14], &a[15], &a[16], &a[17], &a[18]);
            if (k < 7) continue;
            if (s_rp_n == cap) {
                PadRpReport* n = (PadRpReport*)realloc(s_rp, (size_t)(cap *= 2) * sizeof *s_rp);
                if (!n) break;
                s_rp = n;
            }
            PadRpReport* r = &s_rp[s_rp_n++];
            memset(r, 0, sizeof *r);
            r->ms = (unsigned)(a[0] - cut);
            r->v[0] = (u16)(a[2] & 0xFF);
            r->v[1] = (u16)((a[2] >> 8) & 0xFF);
            for (int i = 0; i < 4; i++) r->v[2 + i] = (u16)a[3 + i];
            for (int i = 7; i < k; i++) r->v[i - 1] = (u16)a[i];
        }
    }
    fclose(f);
    if (!s_rp_n) { printf("[cellPad] PAD_REPLAY: no reports in %s\n", path); return; }
    s_rp_on = 1;
    if (s_rpm_n) g_ps3_mark_hook = pad_mark;
    printf("[cellPad] PAD_REPLAY: %d reports over %.1f s and %d marks from %s\n",
           s_rp_n, s_rp[s_rp_n - 1].ms / 1000.0, s_rpm_n, path);
    fflush(stdout);
}

/* A mark this run makes, in playback: the recording's of the same text and count. */
static void pad_rp_mark(const char* key)
{
    while (__atomic_test_and_set(&s_rp_lock, __ATOMIC_ACQUIRE)) pad_yield();
    PadRpText* e = rpt_find(key, 0);
    const int k = e ? e->seen++ : 0;
    const int j = e && k < e->n ? e->at[k] : -1;
    if (j >= 0) {
        s_rpm[j].got = 1;
        if (j >= s_rpm_next && s_rpm[j].ms <= s_rp_clock + 10000) {
            if (s_rpm_said && s_rpm_hold) {
                printf("[cellPad] PAD_REPLAY: '%s' came after %.1f s\n", key, (pad_now_ms() - s_rpm_hold) / 1000.0);
                fflush(stdout);
            }
            s_rpm_next = j + 1;
            s_rpm_hold = 0;
            s_rpm_said = 0;
        }
    }
    __atomic_clear(&s_rp_lock, __ATOMIC_RELEASE);
}

/* g_ps3_mark_hook: a file the title opens, a thread it starts. Into the
 * recording, and to the playback. */
static void pad_mark(const char* kind, const char* text)
{
    char key[600];
    snprintf(key, sizeof key, "%s %s", kind, text ? text : "");
    for (char* c = key; *c; c++)
        if (*c == '\r' || *c == '\n') *c = ' ';
    if (s_rec) {
        unsigned long long now = pad_now_ms();
        rec_lock();
        /* In a pause the playback counts as 250 ms, a mark is at most that far into it. */
        if (s_rec_read && now > s_rec_read + PAD_REC_PAUSE) now = s_rec_read + PAD_REC_PAUSE;
        fprintf(s_rec, "m %u %u %s\n", s_rec_t0 && now >= s_rec_t0 ? (unsigned)(now - s_rec_t0) : 0u,
                cellGcm_flip_request_count(), key);
        rec_unlock();
    }
    if (s_rp_on > 0) pad_rp_mark(key);
}

/* Whether the recording had nothing pressed at ms on its clock: no button, the
 * sticks at rest. */
static int pad_rp_idle_at(unsigned ms)
{
    if (ms < s_rp[0].ms) return 1;
    int lo = 0, hi = s_rp_n - 1;
    while (lo < hi) {   /* the last report at or before ms */
        const int mid = (lo + hi + 1) / 2;
        if (s_rp[mid].ms <= ms) lo = mid; else hi = mid - 1;
    }
    const u16* v = s_rp[lo].v;
    if (v[0] || v[1]) return 0;
    for (int i = 2; i < 6; i++)
        if (v[i] + 12 < 128 || v[i] > 128 + 12) return 0;
    return 1;
}

/* How long the playback waits at a mark the run has not made yet (PAD_REPLAY_WAIT_MS, 5 s): longer for a
 * recording spliced to start at a level's first file, which the run reaches through its own menus first. */
static unsigned long long pad_rp_wait_ms(void)
{
    static long long ms = -1;
    if (ms < 0) { const char* e = getenv("PAD_REPLAY_WAIT_MS"); ms = e && atoll(e) > 0 ? atoll(e) : 5000; }
    return (unsigned long long)ms;
}

/* A read of port 0 in playback: moves the playback's clock on and gives the
 * report the title gets now, NULL before the recording's first and while it
 * waits at a mark. */
static const PadRpReport* pad_rp_step(unsigned long long now)
{
    while (__atomic_test_and_set(&s_rp_lock, __ATOMIC_ACQUIRE)) pad_yield();
    const unsigned long long pause = s_rp_read ? now - s_rp_read : 0;
    s_rp_read = now;
    s_rp_clock += pause < PAD_REC_PAUSE ? pause : PAD_REC_PAUSE;
    /* At a mark this run has not made yet, where the recording had nothing pressed (a load, a
     * menu coming up): wait for it there, with nothing pressed. One met while the recording was
     * being played is passed: streaming comes when it comes, and holding a stick that long walked
     * the player off the route. */
    while (s_rpm_next < s_rpm_n && (s_rpm[s_rpm_next].got || s_rpt[s_rpm[s_rpm_next].text].shaky)) s_rpm_next++;
    if (s_rpm_next < s_rpm_n && s_rp_clock >= s_rpm[s_rpm_next].ms && !pad_rp_idle_at(s_rpm[s_rpm_next].ms)) {
        while (s_rpm_next < s_rpm_n && s_rpm[s_rpm_next].ms <= s_rp_clock) s_rpm_next++;
        s_rpm_hold = 0;
        s_rpm_said = 0;
    }
    int waiting = 0;
    if (s_rpm_next < s_rpm_n && s_rp_clock >= s_rpm[s_rpm_next].ms) {
        if (!s_rpm_hold) s_rpm_hold = now;
        const PadRpMark* m = &s_rpm[s_rpm_next];
        waiting = 1;
        if (now - s_rpm_hold >= pad_rp_wait_ms()) {
            waiting = 0;
            const unsigned at = m->ms;
            int n = 0;
            s_rpt[m->text].shaky = 1;
            printf("[cellPad] PAD_REPLAY: '%s' did not come in %.0f s", s_rpt[m->text].s, pad_rp_wait_ms() / 1000.0);
            while (s_rpm_next < s_rpm_n && s_rpm[s_rpm_next].ms <= at + 1000) { s_rpm_next++; n++; }
            printf("; on without it and %d more, and no longer waiting for it\n", n - 1);
            fflush(stdout);
            s_rpm_hold = 0;
            s_rpm_said = 0;
        } else {
            if (now - s_rpm_hold >= 3000 && !s_rpm_said) {
                s_rpm_said = 1;
                printf("[cellPad] PAD_REPLAY: waiting at %.1f s for '%s'\n", m->ms / 1000.0, s_rpt[m->text].s);
                fflush(stdout);
            }
            s_rp_clock = m->ms;
        }
    }
    while (s_rp_i + 1 < s_rp_n && s_rp[s_rp_i + 1].ms <= s_rp_clock) s_rp_i++;
    const PadRpReport* r = s_rp_clock >= s_rp[0].ms && !waiting ? &s_rp[s_rp_i] : NULL;
    if (s_rp_i + 1 == s_rp_n && !s_rp_said_end && r) {
        s_rp_said_end = 1;
        printf("[cellPad] PAD_REPLAY: the recording's last report, at %.1f s on its clock\n", r->ms / 1000.0);
        fflush(stdout);
    }
    __atomic_clear(&s_rp_lock, __ATOMIC_RELEASE);
    return r;
}

/* A report from the playback into the host state the packet is made from. */
static void pad_rp_apply(const PadRpReport* r, PadHostState* hs)
{
    hs->connected = 1;
    hs->buttons = (u16)((r->v[1] << 8) | r->v[0]);
    hs->analog_rx = (u8)r->v[2]; hs->analog_ry = (u8)r->v[3];
    hs->analog_lx = (u8)r->v[4]; hs->analog_ly = (u8)r->v[5];
    hs->press_right = (u8)r->v[6];     hs->press_left = (u8)r->v[7];
    hs->press_up = (u8)r->v[8];        hs->press_down = (u8)r->v[9];
    hs->press_triangle = (u8)r->v[10]; hs->press_circle = (u8)r->v[11];
    hs->press_cross = (u8)r->v[12];    hs->press_square = (u8)r->v[13];
    hs->press_l1 = (u8)r->v[14];       hs->press_r1 = (u8)r->v[15];
    hs->trigger_l2 = (u8)r->v[16];     hs->trigger_r2 = (u8)r->v[17];
}

/* HLE args are GUEST effective addresses; guest structs are BIG-ENDIAN. The
 * vm_write helpers from ppu_memory.h translate + byte-swap. (cellPad was
 * written for host pointers and was never actually invoked until its NIDs
 * were fixed.) These used to be redeclared here with a 64-bit address
 * parameter, which conflicts with the header now that it is included. */

static ps3_pad_filter_fn s_pad_filter;
void ps3_pad_set_filter(ps3_pad_filter_fn fn) { s_pad_filter = fn; }

/* Nothing pressed and the sticks in the middle. */
static void pad_at_rest(CellPadData* data)
{
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = 0;
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = 0;
    for (int i = CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X; i <= CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y; i++) data->button[i] = 0x80;
    for (int i = CELL_PAD_BTN_OFFSET_PRESS_RIGHT; i <= CELL_PAD_BTN_OFFSET_PRESS_R2; i++) data->button[i] = 0;
}

static s32 pad_get_data(u32 port_no, CellPadData* data_guest, int to_guest);

s32 cellPadGetData(u32 port_no, CellPadData* data_guest) { return pad_get_data(port_no, data_guest, 1); }

/* A report of port 0 for the filter alone: the title stands still and reads none. */
void ps3_pad_filter_read(void) { pad_get_data(0, (CellPadData*)(uintptr_t)16, 0); }

static s32 pad_get_data(u32 port_no, CellPadData* data_guest, int to_guest)
{
    { static int _once = 0;
      if (!_once++) printf("[cellPad] GetData polling begins (port %u)\n", port_no); }
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= s_max_connect || !data_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadData _d; CellPadData* data = &_d;
    memset(data, 0, sizeof(CellPadData));

    /* Poll fresh state */
    pad_poll_backend();

    /* The recording and the playback (see cellPad_record_to): both count reads of port 0. */
    const PadRpReport* replay = NULL;
    unsigned long long read_ms = 0;
    if (port_no == 0 && (s_rec || s_rp_on > 0)) {
        read_ms = pad_now_ms();
        if (s_rec) pad_rec_read(read_ms);
        if (s_rp_on > 0) replay = pad_rp_step(read_ms);
    }

    /* YDKJ_INJECT_PAD: the game's wait loop polls the pad (cellPadSetActDirect /
     * GetData) -- if it's parked on a "press button" prompt after loading, no
     * host input means it waits forever. Inject a real button PULSE (CROSS+START+
     * CIRCLE) so it advances. Legit input simulation, not forged pixels. */
    /* NOTE: cache getenv() -- this runs on every poll from multiple threads, and the
     * uncached version crashed deterministically (varying fault address = race). Every
     * other probe in this tree uses the cached `static int x=-1` pattern; match it. */
    static int  s_inj   = -1;
    static u16  s_btn   = 0x0008u;   /* default START */
    static long s_delay = 3000;
    if (s_inj < 0) {
        s_inj = getenv("YDKJ_INJECT_PAD") ? 1 : 0;
        const char* be = getenv("YDKJ_PAD_BTN");   if (be) s_btn   = (u16)strtoul(be,0,0);
        const char* de = getenv("YDKJ_PAD_DELAY"); if (de) s_delay = strtol(de,0,0);
    }
    /* Gate on WALL-CLOCK, not poll count: the game polls the pad hundreds of thousands
     * of times inside an early wait loop, so any count-based delay fires during init
     * (crash: guest ctr=0x0005F8A0 r3=0 -- button handler on an unconstructed object).
     * YDKJ_PAD_DELAY is now SECONDS to wait before the first injected press. */
    if (s_inj && port_no < PAD_MAX_HOST_PORTS) {
        static long _pc = 0; _pc++;
        /* Cheap counter gate FIRST: clock() is a slow call and this poll loop is hammered
         * by the guest from multiple threads; sampling it every poll perturbs timing. Only
         * consult the clock once every 256 polls, and never after arming. */
        static int     s_armed = 0;
        static clock_t s_t0    = 0;
        if (!s_armed) {
            if ((_pc & 0xFF) == 0) {
                if (!s_t0) s_t0 = clock();
                else if ((double)(clock() - s_t0) / (double)CLOCKS_PER_SEC >= (double)s_delay) s_armed = 1;
            }
            goto skip_inject;
        }
        u16 btn = s_btn; long delay = 0;
        /* Delay past init, then a single clean pulse every ~180 calls (press 15, release 165). */
        if (_pc > delay) {
            long ph = (_pc - delay) % 180;
            if (ph < 15) s_host_state[port_no].buttons |= btn;
            else         s_host_state[port_no].buttons &= ~btn;
            s_host_state[port_no].connected = 1;
        }
    }
skip_inject: ;

    if (port_no >= PAD_MAX_HOST_PORTS || (!s_host_state[port_no].connected && port_no != 0)) {
        goto emit;   /* data stays zeroed -> len=0 */
    }
    /* port 0 is always a valid (virtual) pad; s_host_state[0] is neutral if no
     * physical device, which yields no-buttons-pressed data below. */

    {
    PadHostState* hs = &s_host_state[port_no];
    u32 setting = s_port_setting[port_no];

    /* Determine data length based on port settings */
    s32 len = CELL_PAD_LEN_CHANGE_DEFAULT;
    if (setting & CELL_PAD_SETTING_SENSOR_ON)
        len = CELL_PAD_LEN_CHANGE_SENSOR_ON;
    else if (setting & CELL_PAD_SETTING_PRESS_ON)
        len = CELL_PAD_LEN_CHANGE_PRESS_ON;

    data->len = len;
    /* Finalize this call's packet freshness before any injected hold budget
     * advances. len=0 drain reads still build the ordinary payload, but do
     * not consume a PAD_FILE report. See the emission contract below. */
    {
        static int always = -1;
        if (always < 0) always = getenv("PAD_ALWAYS_CHANGE") ? 1 : 0;
        if (!always && port_no < PAD_MAX_HOST_PORTS && data->len) {
            if (!s_data_fresh[port_no]) data->len = 0;   /* nothing new: end the drain */
            else                        s_data_fresh[port_no] = 0;
        }
    }
    /* A copy, as the poll may run under this read, with what it left for this packet. */
    PadHostState now = *hs;
    hs = &now;
    if (data->len) pad_take(port_no, hs);
    if (s_rp_on > 0 && port_no == 0) {
        if (replay) pad_rp_apply(replay, hs);
        else        pad_host_release(hs);   /* before the recording's first report: nothing pressed */
    }
    /* button[0] is reserved and 0 on hardware; button[1] carries the pad mode
     * in its high nibble (0x7) and len/2 in its low one. GH3 drops any packet
     * whose button[0] is non-zero -- with len (8) there, every press was
     * received and thrown away, and "Press any button" never advanced. */
    data->button[0] = 0;
    data->button[1] = (u16)(0x70 | ((len / 2) & 0xF));

    /* Digital buttons. hs->buttons packs both halves into one 16-bit mask
     * (SELECT=bit0..LEFT=bit7 = DIGITAL1; L2=bit8..SQUARE=bit15 = DIGITAL2).
     * Split correctly — writing the whole value into DIGITAL1 with DIGITAL2=0
     * left every face button (cross/circle/triangle/square, L1/L2/R1/R2) dead.
     * (via sagemono, PR #42) */
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = (u16)(hs->buttons & 0xFF);
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = (u16)((hs->buttons >> 8) & 0xFF);

    /* PAD_AUTOPRESS: headless bring-up input -- pulse CROSS then START every few
     * seconds of polling so boot screens that wait for input advance without a
     * human at the pad. Env-gated test scaffolding, off by default. */
    { static int s_ap = -1; static unsigned s_apn = 0;
      if (s_ap < 0) s_ap = getenv("PAD_AUTOPRESS") ? 1 : 0;
      if (s_ap && port_no == 0) {
          unsigned ph = s_apn++ % 240;
          if (ph < 12)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= 0x40;   /* CROSS */
          else if (ph >= 120 && ph < 132)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= 0x08;   /* START */
      } }

    /* PAD_SCRIPT="<sec>:<mask>,<sec>:<mask>,..." -- press a NAMED button at a
     * given wall-clock second (or flip, under PAD_CLOCK=flips), each held for 40
     * polls, or as many as a third field says (<sec>:<mask>:<polls>). PAD_AUTOPRESS only pulses
     * CROSS and START, which is enough to clear a "press start" screen but not
     * to navigate a menu: You Don't Know Jack needs DOWN to move off its name
     * field before CROSS means anything. Masks are CELL_PAD_CTRL_* packed as
     * (DIGITAL2 << 8) | DIGITAL1: START 0x0008, UP 0x0010, DOWN 0x0040,
     * LEFT 0x0080, RIGHT 0x0020, CROSS 0x4000, CIRCLE 0x2000, TRIANGLE 0x1000.
     * Legit input simulation on the same footing as PAD_AUTOPRESS/PAD_STICK. */
    { static int s_sc = -1;
      static struct { double t; unsigned mask; int polls; } ev[256]; static int n_ev = 0;
      static unsigned long long t0 = 0;   /* not ULONGLONG: this builds on POSIX too */
      if (s_sc < 0) {
          s_sc = 0;
          const char* e = getenv("PAD_SCRIPT");
          if (e && *e) {
              s_sc = 1; t0 = GetTickCount64();
              const char* p = e;
              while (*p && n_ev < 256) {
                  double t = strtod(p, (char**)&p);
                  if (*p == ':') p++;
                  unsigned m = (unsigned)strtoul(p, (char**)&p, 0);
                  int n = *p == ':' ? (int)strtol(p + 1, (char**)&p, 10) : 0;
                  ev[n_ev].t = t; ev[n_ev].mask = m; ev[n_ev].polls = n > 0 ? n : 40; n_ev++;
                  while (*p == ',' || *p == ' ') p++;
              }
              printf("[cellPad] PAD_SCRIPT: %d event(s)%s\n", n_ev,
                     *p ? " -- TRUNCATED at 256, the rest are ignored" : "");
          }
      }
      if (s_sc && port_no == 0) {
          double now = pad_clock(t0);
          /* Latch, do not window. A fixed time window is missed whenever the
           * title stops polling the pad for longer than the window (it does
           * exactly that on a loading screen), so the press silently never
           * happens. Fire on the first poll at or after the event time and
           * hold it for a fixed number of polls, which is what a real press
           * looks like regardless of poll rate. */
          static int fired[256], held[256];
          for (int i = 0; i < n_ev; i++) {
              if (!fired[i] && now >= ev[i].t) { fired[i] = 1; held[i] = ev[i].polls; }
              if (held[i] > 0) {
                  held[i]--;
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(ev[i].mask & 0xFF);
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((ev[i].mask >> 8) & 0xFF);
                  static int said[256];
                  if (!said[i]) { said[i] = 1;
                      printf("[cellPad] PAD_SCRIPT t=%.1fs press 0x%04X\n", ev[i].t, ev[i].mask); }
              }
          }
      } }

    /* PAD_FILE=<path> -- closed-loop input. Each poll, if the file holds a
     * button mask (same encoding as PAD_SCRIPT), press it for a fixed number
     * of positive guest reports and empty the file on admission. A driver
     * outside the process can look at the log or a frame dump, decide which
     * screen the title is on, and
     * write the next button -- which a fixed time schedule cannot do, because
     * a menu system with several screens wanders when driven blind.
     *
     *   echo 0x0008 > pad.txt    # START
     *   echo 0x4000 > pad.txt    # CROSS
     *   echo 0x0040 4 > pad.txt  # DOWN for 4 reports (menus auto-repeat a
     *                            # long hold; the default is 40)
     *   echo 0 90 128 0 > pad.txt # the left stick up for 90 reports; a
     *                            # mask in front holds buttons with it
     */
    { static int s_pf = -1; static char pf_path[512];
      static unsigned held_mask = 0; static int held_n = 0, held_lx = -1, held_ly = -1;
      if (s_pf < 0) { const char* e = getenv("PAD_FILE");
                      s_pf = (e && *e) ? 1 : 0;
                      if (s_pf) { strncpy(pf_path, e, sizeof pf_path - 1); pf_path[sizeof pf_path - 1] = 0; } }
      if (s_pf && port_no == 0) {
          if (held_n <= 0) {
              FILE* f = fopen(pf_path, "rb");
              if (f) {
                  char buf[64]; buf[0] = 0;
                  if (fgets(buf, sizeof buf, f)) {
                      char* rest;
                      unsigned m = (unsigned)strtoul(buf, &rest, 0);
                      int n = (int)strtol(rest, 0, 0);
                      if (sscanf(buf, "%*s %*s %d %d", &held_lx, &held_ly) != 2) held_lx = held_ly = -1;
                      if (m || held_lx >= 0) { held_mask = m; held_n = n > 0 ? n : 40;
                               printf("[cellPad] PAD_FILE press 0x%04X\n", m); fflush(stdout); }
                  }
                  fclose(f);
                  if (held_n > 0) { FILE* w = fopen(pf_path, "wb"); if (w) fclose(w); }
              }
          }
          if (held_n > 0) {
              if (data->len > 0) held_n--;
              if (held_lx >= 0) { hs->analog_lx = (u8)held_lx; hs->analog_ly = (u8)held_ly; }
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(held_mask & 0xFF);
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((held_mask >> 8) & 0xFF); }
      } }

    /* Analog sticks */
    /* PAD_STICK="lx,ly,rx,ry" (0-255, 128 = centred): hold the analog sticks at
     * fixed positions. Rubber Ducky drives its camera from the sticks and never
     * moves on its own, so with no host pad the view is frozen wherever it
     * started -- which can leave the subject of the demo off-screen or too far
     * away to make out. Legit input simulation, same footing as YDKJ_INJECT_PAD. */
    { static int s_st = -1;
      /* Optional 5th/6th fields: the seconds the hold starts and ends, so the menus
       * before gameplay are not driven by it (PAD_STICK="128,0,128,128,300,320").
       * Several holds are parted by ';': there and back again. */
      static struct { unsigned char v[4]; double from, until; } s_hold[16];
      static unsigned long long s_t0 = 0;
      if (!s_t0) s_t0 = GetTickCount64();
      if (s_st < 0) {
          s_st = 0;
          for (const char* e = getenv("PAD_STICK"); e && *e && s_st < 16; s_st++) {
              int v[4] = {128,128,128,128};
              s_hold[s_st].until = 1e30;
              sscanf(e, "%d,%d,%d,%d,%lf,%lf", &v[0], &v[1], &v[2], &v[3], &s_hold[s_st].from, &s_hold[s_st].until);
              for (int i = 0; i < 4; i++) s_hold[s_st].v[i] = (unsigned char)v[i];
              e = strchr(e, ';');
              if (e) e++;
          } }
      for (int i = 0; i < s_st; i++)
          if (pad_clock(s_t0) >= s_hold[i].from && pad_clock(s_t0) < s_hold[i].until) {
                  hs->analog_lx = s_hold[i].v[0]; hs->analog_ly = s_hold[i].v[1];
                  hs->analog_rx = s_hold[i].v[2]; hs->analog_ry = s_hold[i].v[3];
                  hs->connected = 1; }
      /* PAD_SWEEP=<seconds per step>: walk the sticks through a fixed set of
       * deflections instead of holding one. Guessing a single stick position and
       * re-running costs ~5 minutes a try; a sweep answers "can input move the
       * camera anywhere useful" in one run, and the frame dumps say which step
       * paid off. Steps: centre, each left-stick direction, then each right. */
      { static int sw = -1; static clock_t t0 = 0;
        if (sw < 0) { const char* e = getenv("PAD_SWEEP");
                      sw = e ? atoi(e) : 0; if (sw < 0) sw = 0; }
        if (sw) {
            static const unsigned char steps[9][4] = {
                {128,128,128,128},
                {128,  0,128,128}, {128,255,128,128},
                {  0,128,128,128}, {255,128,128,128},
                {128,128,128,  0}, {128,128,128,255},
                {128,128,  0,128}, {128,128,255,128},
            };
            if (!t0) t0 = clock();
            long el = (long)((double)(clock() - t0) / (double)CLOCKS_PER_SEC);
            int k = (int)((el / (sw > 0 ? sw : 1)) % 9);
            hs->analog_lx = steps[k][0]; hs->analog_ly = steps[k][1];
            hs->analog_rx = steps[k][2]; hs->analog_ry = steps[k][3];
            hs->connected = 1;
            { static int lastk = -1;
              if (k != lastk) { lastk = k;
                fprintf(stderr, "[PADSWEEP] step %d: l=(%u,%u) r=(%u,%u)%c", k,
                        steps[k][0], steps[k][1], steps[k][2], steps[k][3], 10); } }
        } } }
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = hs->analog_rx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = hs->analog_ry;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = hs->analog_lx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = hs->analog_ly;

    /* Pressure-sensitive buttons (only meaningful if PRESS_ON) */
    if (setting & CELL_PAD_SETTING_PRESS_ON) {
        data->button[CELL_PAD_BTN_OFFSET_PRESS_RIGHT]    = hs->press_right;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_LEFT]     = hs->press_left;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_UP]       = hs->press_up;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_DOWN]     = hs->press_down;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE] = hs->press_triangle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CIRCLE]   = hs->press_circle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CROSS]    = hs->press_cross;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_SQUARE]   = hs->press_square;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L1]       = hs->press_l1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R1]       = hs->press_r1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L2]       = hs->trigger_l2;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R2]       = hs->trigger_r2;
        /* A button whose digital bit is set reads full pressure. Injected
         * input (PAD_FILE/PAD_SCRIPT/PAD_AUTOPRESS, keyboard) only sets the
         * digital bits, and the host values above zeroed any pressure it had
         * written -- so a title keying its menus off the pressure words (GH3,
         * Tornado Outbreak's title screen) never saw the press. */
        static const struct { u8 word; u8 bit; u8 off; } pm[] = {
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x20, CELL_PAD_BTN_OFFSET_PRESS_RIGHT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x80, CELL_PAD_BTN_OFFSET_PRESS_LEFT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x10, CELL_PAD_BTN_OFFSET_PRESS_UP },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x40, CELL_PAD_BTN_OFFSET_PRESS_DOWN },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x10, CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x20, CELL_PAD_BTN_OFFSET_PRESS_CIRCLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x40, CELL_PAD_BTN_OFFSET_PRESS_CROSS },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x80, CELL_PAD_BTN_OFFSET_PRESS_SQUARE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x04, CELL_PAD_BTN_OFFSET_PRESS_L1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x08, CELL_PAD_BTN_OFFSET_PRESS_R1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x01, CELL_PAD_BTN_OFFSET_PRESS_L2 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x02, CELL_PAD_BTN_OFFSET_PRESS_R2 } };
        for (unsigned k = 0; k < sizeof pm / sizeof pm[0]; k++)
            if ((data->button[pm[k].word] & pm[k].bit) && data->button[pm[k].off] < 255)
                data->button[pm[k].off] = 255;
    }

    /* Sensor data (only meaningful if SENSOR_ON) */
    if (setting & CELL_PAD_SETTING_SENSOR_ON) {
        /* Default sensor values: accelerometer at rest (512 = 1g center) */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_X] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Y] = 399; /* gravity */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Z] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_G] = 512;
    }
    }  /* end connected block */

emit:
    /* A non-zero len means "here is a CHANGE packet" -- the constant is literally
     * named CELL_PAD_LEN_CHANGE_DEFAULT. Hardware reports len = 0 once the port
     * has nothing new, and titles DRAIN on that: The Simpsons Arcade Game's
     * input stage is
     *
     *     while (cellPadGetData(port, &d) == CELL_OK && d.len > 0) { ... }
     *
     * (func_0013CFA8, loop 0x13D648 -> 0x13D040). Reporting a change on every
     * call made that loop infinite: the main thread pegged one core inside
     * libpad and the title never got past its first rendered screen.
     *
     * Freshness was finalized before input injection above. Hand out one
     * packet per host report and report len = 0 for any read
     * after that until the next one arrives (pad_poll_backend sets the flag when
     * it actually re-polls, every PAD_POLL_INTERVAL_MS). That is what the
     * hardware does: a pad streams reports at a fixed rate whether or not
     * anything changed, and libpad buffers them.
     *
     * Reporting only on CHANGE instead is wrong and was tried: a HELD button
     * produces exactly one packet, so a title that reads button[] only when
     * len > 0 sees the press for a single frame and then sees nothing. In this
     * game that came out as jump being the only control that seemed to work and
     * attack firing once.
     *
     * PAD_ALWAYS_CHANGE=1 restores the old always-a-packet behaviour. */
    /* A system question is up (sys_dialog.h, a save's deletion asking first): as on the PS3 the pad is the
     * system's while it is, and the title is handed nothing pressed and the sticks at rest. Every report of port 0
     * also goes to the watch for Select and Start held together, which asks whether to close the game. */
    if (port_no == 0 && data->len > 0)
        ps3_sysdlg_watch(((unsigned)(data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] & 0xFF) << 8) |
                         (data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] & 0xFF));
    if (ps3_sysdlg_active()) {
        if (port_no == 0 && data->len > 0)
            ps3_sysdlg_pad(((unsigned)(data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] & 0xFF) << 8) |
                               (data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] & 0xFF),
                           data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]);
        pad_at_rest(data);
    }
    /* The port may keep the pad for itself (a camera of its own, a menu over the game): it is handed the report, and
     * says whether the title gets it or a pad at rest. */
    if (port_no == 0 && data->len > 0 && s_pad_filter && s_pad_filter(data->button)) pad_at_rest(data);
    if (s_rec && read_ms && port_no == 0 && data->len > 0)
        pad_rec_report(data->button, (s_port_setting[0] & CELL_PAD_SETTING_PRESS_ON) != 0, read_ms);
    if (to_guest) {
        unsigned int ea = (unsigned int)(uintptr_t)data_guest;
        vm_write32((unsigned long long)ea + 0, (unsigned int)data->len);   /* len (s32) */
        for (int _i = 0; _i < CELL_PAD_MAX_CODES; _i++)                    /* button[] u16 */
            vm_write16((unsigned long long)ea + 4 + (unsigned int)_i * 2, data->button[_i]);
    }
    return CELL_OK;
}

/* cellPadGetInfo (v1 API, NID 0x3AAAD464) — used by PSL1GHT's ioPadGetInfo.
 * Layout (RPCS3 cellPad.h CellPadInfo, all big-endian):
 *   +0x00 u32 max_connect        +0x04 u32 now_connect   +0x08 u32 system_info
 *   +0x0C u16 vendor_id[127]     +0x10A u16 product_id[127] +0x208 u8 status[127]
 *   (CELL_MAX_PADS / PSL1GHT MAX_PADS = 127 -- NOT 7; see below)
 * Leaving this unimplemented let the guest read stack garbage as pad state and
 * run off into the weeds before ever reaching gcm init. */
s32 cellPadGetInfo(CellPadInfo2* info)
{
    uint32_t gaddr = (uint32_t)(uintptr_t)info;
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!gaddr)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    /* Present a virtual pad on port 0 when nothing physical is attached, the
     * same as cellPadGetInfo2 does.
     *
     * The two entry points disagreed: GetInfo2 carried the fallback and GetInfo
     * did not, so which one a title imports decided whether it believed a
     * controller existed. The Orange Box's chooser imports GetInfo (v1) and
     * never GetInfo2, so it saw zero pads, opened "SIXAXIS wireless controller
     * not detected", took the auto-OK, and opened it again -- forever, before
     * it ever finished booting. Both entry points describe the same hardware
     * and have to answer the same way. */
    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++)
        if (s_host_state[i].connected || i == 0) connected++;

    vm_write32(gaddr + 0x00, s_max_connect);
    vm_write32(gaddr + 0x04, connected);
    vm_write32(gaddr + 0x08, 0);                       /* system_info */
    /* CellPadInfo (v1) sizes its arrays by CELL_MAX_PADS = 127, not by the 7
     * ports: vendor_id[127] @0x0C, product_id[127] @0x10A, status[127] @0x208.
     * Packed for 7 ports, status landed at 0x28 and GH3 -- which reads
     * info+0x208+port -- saw port 0 disconnected and never polled the pad. */
    for (u32 i = 0; i < CELL_PAD_MAX_PORT_NUM; i++) {
        int on = (i < s_max_connect && i < PAD_MAX_HOST_PORTS &&
                  (s_host_state[i].connected || i == 0));
        vm_write16(gaddr + 0x00C + i * 2, on ? 0x054C : 0);   /* vendor: Sony  */
        vm_write16(gaddr + 0x10A + i * 2, on ? 0x0268 : 0);   /* product: DS3  */
        vm_write8(gaddr + 0x208 + i, (u8)((on ? CELL_PAD_STATUS_CONNECTED : 0) | pad_status_take(i)));
    }
    return CELL_OK;
}

s32 cellPadGetInfo2(CellPadInfo2* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Poll to get latest connection state */
    pad_poll_backend();

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadInfo2 _in; CellPadInfo2* info = &_in;
    memset(info, 0, sizeof(CellPadInfo2));
    info->max_connect = s_max_connect;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++) {
        /* Always present a virtual pad on port 0 (standard emulator behavior) so
         * boot flows that block until a controller is connected can proceed even
         * with no physical device attached. */
        if (s_host_state[i].connected || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    /* copy to guest big-endian (CellPadInfo2 is all u32 fields) */
    {
        unsigned int ea = (unsigned int)(uintptr_t)info_guest;
        for (unsigned int _o = 0; _o < sizeof(CellPadInfo2); _o += 4)
            vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o));
    }
    return CELL_OK;
}

/* cellPadPeriphGetInfo -- the peripheral-class view of the pad ports (NID
 * 0x4CC9B68D). LBP polls this during boot; leaving it unresolved returned
 * CELL_OK with the caller's CellPadPeriphInfo left as uninitialised stack
 * garbage, so the game read junk port_status/pclass_type for all 7 ports.
 *
 * Layout (SDK cell/pad/pad_codes.h) -- all u32, so the whole struct marshals
 * big-endian in one sweep like cellPadGetInfo2:
 *   max_connect, now_connect, system_info,
 *   port_status[7], port_setting[7], device_capability[7],
 *   device_type[7], pclass_type[7], pclass_profile[7]
 * We report a standard DUALSHOCK-class pad (pclass_type STANDARD = 0, no
 * profile bits) mirroring the ports cellPadGetInfo2 already reports. */
s32 cellPadPeriphGetInfo(CellPadPeriphInfo* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    CellPadPeriphInfo _in; CellPadPeriphInfo* info = &_in;
    memset(info, 0, sizeof(CellPadPeriphInfo));
    info->max_connect = s_max_connect;
    info->system_info = 0;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < CELL_PAD_MAX_PORT_NUM; i++) {
        /* Same virtual-pad-on-port-0 rule as cellPadGetInfo2, so both views of
         * the ports agree (a game that cross-checks them must see one truth). */
        if ((i < PAD_MAX_HOST_PORTS && s_host_state[i].connected) || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            info->pclass_type[i]       = CELL_PAD_PCLASS_TYPE_STANDARD;
            info->pclass_profile[i]    = 0;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    { unsigned int ea = (unsigned int)(uintptr_t)info_guest;
      for (unsigned int _o = 0; _o < sizeof(CellPadPeriphInfo); _o += 4)
          vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o)); }

    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 2))
          printf("[cellPad] PeriphGetInfo(max=%u now=%u) -> STANDARD class\n",
                 info->max_connect, connected); }
    return CELL_OK;
}

s32 cellPadSetPortSetting(u32 port_no, u32 port_setting)
{
    printf("[cellPad] SetPortSetting(port=%u, setting=0x%X)\n",
           port_no, port_setting);

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_port_setting[port_no] = port_setting;
    return CELL_OK;
}

/* cellPadInfoPressMode (NID 0x0E2DFAAD) / cellPadSetPressMode (NID 0xF83F8182)
 *
 * Press mode makes the digital buttons report an analog 0..255 pressure in the
 * extended part of CellPadData. A DS3 supports it, and the virtual pad reported
 * by cellPadGetInfo/GetInfo2 already advertises CELL_PAD_CAPABILITY_PRESS_MODE,
 * so these have to agree with that claim rather than fall through to the
 * unresolved-NID path.
 *
 * Info returns 1 when the port supports press mode; Set toggles it, recorded in
 * the same s_port_setting word cellPadSetPortSetting uses so a title that reads
 * the setting back sees what it asked for. */
s32 cellPadInfoPressMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetPressMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_PRESS_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_PRESS_ON;
    return CELL_OK;
}

/* cellPadInfoSensorMode (NID 0x78200559) / cellPadSetSensorMode (NID 0xBE5BE3BA)
 *
 * The same pair for the SIXAXIS sensors, which the virtual pad also advertises
 * (CELL_PAD_CAPABILITY_SENSOR_MODE). Unresolved, Info answered 0 -- "no
 * sensors" from a pad whose capability word says otherwise -- and Set never
 * turned the sensor block of CellPadData on. With SENSOR_ON the packet grows to
 * CELL_PAD_LEN_CHANGE_SENSOR_ON and carries the at-rest readings (see
 * cellPadGetData), which is what a DS3 lying still reports. */
s32 cellPadInfoSensorMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetSensorMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    const u32 was = s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_SENSOR_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_SENSOR_ON;
    if (was != (s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON))
        printf("[cellPad] SetSensorMode(port %u) -> %s\n", port_no, mode ? "on" : "off");
    return CELL_OK;
}

s32 cellPadGetCapabilityInfo(u32 port_no, CellPadCapabilityInfo* info)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !info)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    u32 info_ea = (u32)(uintptr_t)info;
    for (u32 i = 0; i < CELL_PAD_MAX_CODES; i++)
        vm_write32(info_ea + i * 4, 0);

    /* Report standard DualShock 3 capabilities */
    vm_write32(info_ea, CELL_PAD_CAPABILITY_PS3_CONFORMITY
                        | CELL_PAD_CAPABILITY_PRESS_MODE
                        | CELL_PAD_CAPABILITY_SENSOR_MODE
                        | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                        | CELL_PAD_CAPABILITY_ACTUATOR);

    return CELL_OK;
}

s32 cellPadSetActDirect(u32 port_no, CellPadActParam* param)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !param)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    param = GUEST_PTR(param, CellPadActParam*);

    if (port_no >= PAD_MAX_HOST_PORTS)
        return CELL_OK;

    u16 lo, hi;
    pad_rumble_levels(param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL],
                      param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE], &lo, &hi);
    s_rumble[port_no].lo = lo;
    s_rumble[port_no].hi = hi;

#if PAD_BACKEND_XINPUT
    /* XInput keeps the motors at what they were last set to: no renewal. */
    if (s_port_owner[port_no] == PAD_OWN_XINPUT && pad_vibration_on()) {
        XINPUT_VIBRATION vib;
        vib.wLeftMotorSpeed  = (WORD)lo;
        vib.wRightMotorSpeed = (WORD)hi;
        if (p_xi_set_state) p_xi_set_state((DWORD)port_no, &vib);
    }
#if PAD_SDL3
    if (s_port_owner[port_no] == PAD_OWN_SDL) {
        pad_lock();
        pad_sdl_rumble_send((int)port_no);
        pad_unlock();
    }
#endif
#endif

#if PAD_BACKEND_SDL2
    pad_lock();
    pad_sdl_rumble_send((int)port_no);
    pad_unlock();
#endif

    return CELL_OK;
}

s32 cellPadClearBuf(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Nothing to clear in our implementation -- state is polled fresh */
    return CELL_OK;
}
