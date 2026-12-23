/* ps3_pad_kind: which device the player is taken to play with, from what each poll reads (Windows, XInput build).
 *
 *   clang-cl /I include libs/input/tests/test_pad_kind.c runtime/settings/ps3_settings.c user32.lib && test_pad_kind.exe
 *
 * No controller and no key is read: the test sets the ports' states and the keyboard's, and calls what the poll calls.
 */
#include "../cellPad.c"
#include <stdio.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
u32 cellGcm_flip_request_count(void) { return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockline_lock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }

void (*g_ps3_mark_hook)(const char* kind, const char* text);
void ps3_sysdlg_watch(uint32_t b) { (void)b; }
int ps3_sysdlg_active(void) { return 0; }
void ps3_sysdlg_pad(uint32_t b, int x) { (void)b; (void)x; }

static int fails;
#define KIND(want) do { pad_track_kind(&kb, 1); if (ps3_pad_kind() != (want)) { fails++; \
    printf("line %d: kind %d, not %d\n", __LINE__, ps3_pad_kind(), (want)); } } while (0)

int main(void)
{
    PadHostState kb, *p = &s_host_state[0], *q = &s_host_state[1];
    pad_host_release(&kb);
    kb.connected = 1;
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) pad_host_release(&s_host_state[i]);

    KIND(PS3_PAD_KIND_KEYBOARD);              /* no controller: the keyboard */
    p->connected = 1;
    KIND(PS3_PAD_KIND_XBOX);                  /* one is there, nothing pressed yet: it */
    kb.buttons = CELL_PAD_CTRL_CROSS;
    KIND(PS3_PAD_KIND_KEYBOARD);
    kb.buttons = 0;
    KIND(PS3_PAD_KIND_KEYBOARD);              /* let go: still the last one used */
    p->analog_lx = 128 + 30;                  /* a stick that drifts */
    KIND(PS3_PAD_KIND_KEYBOARD);
    p->analog_lx = 255;
    KIND(PS3_PAD_KIND_XBOX);
    kb.analog_ly = 0;                         /* a key for the stick, the controller's still held */
    KIND(PS3_PAD_KIND_KEYBOARD);
    KIND(PS3_PAD_KIND_KEYBOARD);              /* what is held is not new */
    p->buttons = CELL_PAD_CTRL_L2;
    KIND(PS3_PAD_KIND_XBOX);
    kb.buttons = CELL_PAD_CTRL_SQUARE;
    KIND(PS3_PAD_KIND_KEYBOARD);
    q->connected = 1;
    q->buttons = CELL_PAD_CTRL_START;         /* a second controller counts too */
    KIND(PS3_PAD_KIND_XBOX);
    pad_host_release(q);                      /* it left: the first one there */
    KIND(PS3_PAD_KIND_XBOX);
    pad_host_release(p);
    KIND(PS3_PAD_KIND_KEYBOARD);              /* and none: the keyboard */
    pad_track_kind(NULL, 1);
    if (ps3_pad_kind() != PS3_PAD_KIND_NONE) { fails++; printf("neither: kind %d\n", ps3_pad_kind()); }
#if PAD_SDL3
    if (pad_sdl_kind(SDL_GAMEPAD_TYPE_PS5) != PS3_PAD_KIND_PLAYSTATION ||
        pad_sdl_kind(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO) != PS3_PAD_KIND_NINTENDO ||
        pad_sdl_kind(SDL_GAMEPAD_TYPE_STANDARD) != PS3_PAD_KIND_XBOX) { fails++; printf("SDL's types\n"); }
    s_host_state[2].connected = 1;
    s_host_state[2].buttons = CELL_PAD_CTRL_UP;
    s_port_owner[2] = PAD_OWN_SDL;
    s_sdl_pad_kind[2] = PS3_PAD_KIND_NINTENDO;
    KIND(PS3_PAD_KIND_NINTENDO);
#endif
    /* The keyboard's map, without a settings file. */
    if (ps3_pad_key_of("start") != VK_RETURN || ps3_pad_key_of("l3") != 0 || ps3_pad_key_of("nothing") != 0) {
        fails++;
        printf("the keys\n");
    }
    printf(fails ? "test_pad_kind: %d failed\n" : "test_pad_kind: ok\n", fails);
    return fails != 0;
}
