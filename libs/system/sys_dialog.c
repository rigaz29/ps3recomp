/*
 * ps3recomp - the system's own questions over the title's picture (see sys_dialog.h)
 */
#include "sys_dialog.h"
#include "ps3emu/ps3_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static unsigned long long now_ms(void) { return GetTickCount64(); }
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <pthread.h>
#include <time.h>
static unsigned long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

/* The pad's buttons as cellPad packs them: (DIGITAL2 << 8) | DIGITAL1. */
#define BTN_UP     0x0010u
#define BTN_DOWN   0x0040u
#define BTN_LEFT   0x0080u
#define BTN_RIGHT  0x0020u
#define BTN_CIRCLE 0x2000u
#define BTN_CROSS  0x4000u
#define BTN_SELECT 0x0001u
#define BTN_START  0x0008u
#define SETTLE_MS  250           /* nothing is taken sooner after a question comes up */

static volatile char s_lock;
static void lock(void)   { while (__atomic_test_and_set(&s_lock, __ATOMIC_ACQUIRE)) sleep_ms(0); }
static void unlock(void) { __atomic_clear(&s_lock, __ATOMIC_RELEASE); }

static PS3SysDialog s_d;         /* the question up, under the lock */
static int s_open;               /* a question is up */
static int s_answer = -1;        /* the choice taken, -1 none yet */
static int s_cancel;             /* the choice going back takes */
static int s_armed;              /* what was held as the question came up has been let go */
static uint32_t s_prev;          /* the last report's buttons; all ones before the first */
static int s_prev_dir;           /* the stick's side in the last report: -1, 0, 1 */
static unsigned s_rev;           /* bumped at each change of what is drawn */
static unsigned long long s_opened;
static int s_drawn;              /* something draws the questions */
static int s_asking;             /* a question is being asked: the next waits */
static int s_hold;               /* answered, but the pad is still held: the title gets it once it is let go */

void ps3_sysdlg_drawn(void) { s_drawn = 1; }
int ps3_sysdlg_can_ask(void) { return s_drawn; }

/* Up, or just answered with the pad still held: the button that answered is the system's, and would otherwise
 * reach the title the moment the question went (a Back held a moment longer took God of War: Ascension's profiles
 * screen back to its main menu). */
int ps3_sysdlg_active(void)
{
    return __atomic_load_n(&s_open, __ATOMIC_ACQUIRE) || __atomic_load_n(&s_hold, __ATOMIC_ACQUIRE);
}

unsigned ps3_sysdlg_state(void)
{
    lock();
    const unsigned st = s_open ? (s_rev << 1) | 1u : 0u;
    unlock();
    return st;
}

int ps3_sysdlg_view(PS3SysDialog* out)
{
    lock();
    const int open = s_open;
    if (open) memcpy(out, &s_d, sizeof *out);
    unlock();
    return open;
}

static int enter_is_circle(void)
{
    return ps3_settings_ieq(ps3_settings_str("input", "enter_button", NULL, "cross"), "circle");
}

int ps3_sysdlg_ask(const PS3SysDialog* d, int cancel)
{
    if (!s_drawn) {
        printf("[sysdlg] nothing draws a question here: '%s' answered '%s'\n",
               d->nlines > 0 ? d->line[d->nlines - 1] : d->title, d->choice[cancel ? 1 : 0]);
        return cancel;
    }
    while (__atomic_exchange_n(&s_asking, 1, __ATOMIC_ACQUIRE)) sleep_ms(10);
    lock();
    memcpy(&s_d, d, sizeof s_d);
    s_d.enter_circle = enter_is_circle();
    if (s_d.focus != 0 && s_d.focus != 1) s_d.focus = cancel;
    s_cancel = cancel;
    s_answer = -1;
    s_armed = 0;
    s_prev = 0xFFFFFFFFu;
    s_prev_dir = 0;
    s_opened = now_ms();
    s_rev++;
    __atomic_store_n(&s_open, 1, __ATOMIC_RELEASE);
    unlock();
    printf("[sysdlg] asking: %s\n", d->nlines > 0 ? d->line[d->nlines - 1] : d->title);
    int a;
    for (;;) {
        lock();
        a = s_answer;
        if (a >= 0) {
            __atomic_store_n(&s_hold, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_open, 0, __ATOMIC_RELEASE);
            s_rev++;
        }
        unlock();
        if (a >= 0) break;
        sleep_ms(10);
    }
    printf("[sysdlg] answered: %s\n", a == PS3_SYSDLG_PREV ? "the one before" : a == PS3_SYSDLG_NEXT ? "the next one" :
           s_d.choice[a]);
    __atomic_store_n(&s_asking, 0, __ATOMIC_RELEASE);
    return a;
}

void ps3_sysdlg_pad(uint32_t b, int lx)
{
    if (!ps3_sysdlg_active()) return;
    lock();
    if (!s_open && s_hold && !b && lx >= 64 && lx <= 192)   /* all let go: the pad is the title's again */
        __atomic_store_n(&s_hold, 0, __ATOMIC_RELEASE);
    if (s_open && s_answer < 0) {
        const uint32_t press = s_prev == 0xFFFFFFFFu ? 0u : (b & ~s_prev);   /* held as it came up: no press */
        s_prev = b;
        const int dir = lx < 64 ? -1 : lx > 192 ? 1 : 0;
        const int moved = dir != s_prev_dir ? dir : 0;
        s_prev_dir = dir;
        const uint32_t enter = s_d.enter_circle ? BTN_CIRCLE : BTN_CROSS;
        const uint32_t back = s_d.enter_circle ? BTN_CROSS : BTN_CIRCLE;
        if (!s_armed) {
            if (!(b & (enter | back))) s_armed = 1;
        } else if (now_ms() - s_opened >= SETTLE_MS) {
            if ((press & BTN_LEFT) || moved < 0) {
                if (s_d.focus != 0) { s_d.focus = 0; s_rev++; }
            } else if ((press & BTN_RIGHT) || moved > 0) {
                if (s_d.focus != 1) { s_d.focus = 1; s_rev++; }
            } else if (s_d.pages && (press & (BTN_UP | BTN_DOWN))) {
                s_answer = (press & BTN_UP) ? PS3_SYSDLG_PREV : PS3_SYSDLG_NEXT;
            } else if (press & enter) {
                s_answer = s_d.focus;
            } else if (press & back) {
                s_answer = s_cancel;
            }
        }
    }
    unlock();
}

int ps3_sysdlg_key(int vk)
{
    if (!ps3_sysdlg_active()) return 0;
    int took = 0;
    lock();
    if (s_open && s_answer < 0) {
        const int ready = now_ms() - s_opened >= SETTLE_MS;
        took = 1;
        switch (vk) {
        case 0x25:   /* VK_LEFT */
            if (s_d.focus != 0) { s_d.focus = 0; s_rev++; }
            break;
        case 0x27:   /* VK_RIGHT */
            if (s_d.focus != 1) { s_d.focus = 1; s_rev++; }
            break;
        case 0x26:   /* VK_UP */
        case 0x28:   /* VK_DOWN */
            if (ready && s_d.pages) s_answer = vk == 0x26 ? PS3_SYSDLG_PREV : PS3_SYSDLG_NEXT;
            break;
        case 0x0D:   /* VK_RETURN */
        case 0x20:   /* VK_SPACE */
            if (ready) s_answer = s_d.focus;
            break;
        case 0x1B:   /* VK_ESCAPE */
        case 0x08:   /* VK_BACK */
            if (ready) s_answer = s_cancel;
            break;
        default:
            took = 0;
        }
    }
    unlock();
    return took;
}

/* --- closing the game from the controller ---------------------------------------------------------------------------
 * Esc closes the game from the keyboard (system.esc_quits); a player with only a controller had no way but the
 * window's. Select and Start held together for QUIT_HOLD_MS ask first, as deleting a save does: the game is the
 * player's until they say yes. Start reaches the title as it is pressed, so the game is usually in its own pause
 * menu behind the question, and stays there on a no. */
#define QUIT_HOLD_MS 1000

static void (*s_quit)(void);
static int s_quit_on = -1;                /* system.pad_quit, read once */
static unsigned long long s_quit_since;   /* when both went down; 0 while they are not */
static int s_quit_done;                   /* this hold has asked: again only once they are let go */
static int s_quit_asking;                 /* the question's thread runs */

void ps3_sysdlg_set_quit(void (*quit)(void)) { s_quit = quit; }

static void quit_ask(void)
{
    PS3SysDialog* d = (PS3SysDialog*)calloc(1, sizeof *d);
    if (d) {
        snprintf(d->title, sizeof d->title, "Close the Game");
        snprintf(d->line[0], sizeof d->line[0], "What the game has not saved yet will be lost.");
        snprintf(d->line[1], sizeof d->line[1], "Close the game?");
        d->nlines = 2;
        snprintf(d->choice[0], sizeof d->choice[0], "Yes");
        snprintf(d->choice[1], sizeof d->choice[1], "No");
        d->focus = 1;
        printf("[sysdlg] Select and Start held: asking whether to close the game\n");
        const int yes = ps3_sysdlg_ask(d, 1) == 0;
        free(d);
        if (yes && s_quit) {
            printf("[sysdlg] closing the game, as the player asked\n");
            s_quit();
        }
    }
    __atomic_store_n(&s_quit_asking, 0, __ATOMIC_RELEASE);
}

#ifdef _WIN32
static DWORD WINAPI quit_thread(LPVOID arg) { (void)arg; quit_ask(); return 0; }
#else
static void* quit_thread(void* arg) { (void)arg; quit_ask(); return NULL; }
#endif

void ps3_sysdlg_watch(uint32_t b)
{
    if (!s_quit || !s_drawn) return;
    if (s_quit_on < 0) s_quit_on = ps3_settings_bool("system", "pad_quit", NULL, 1);
    if (!s_quit_on) return;
    if ((b & (BTN_SELECT | BTN_START)) != (BTN_SELECT | BTN_START)) {
        s_quit_since = 0;
        s_quit_done = 0;
        return;
    }
    if (s_quit_done || ps3_sysdlg_active()) return;
    const unsigned long long t = now_ms();
    if (!s_quit_since) { s_quit_since = t ? t : 1; return; }
    if (t - s_quit_since < QUIT_HOLD_MS) return;
    s_quit_done = 1;
    if (__atomic_exchange_n(&s_quit_asking, 1, __ATOMIC_ACQUIRE)) return;
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, quit_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
    else __atomic_store_n(&s_quit_asking, 0, __ATOMIC_RELEASE);
#else
    pthread_t th;
    if (pthread_create(&th, NULL, quit_thread, NULL) == 0) pthread_detach(th);
    else __atomic_store_n(&s_quit_asking, 0, __ATOMIC_RELEASE);
#endif
}
