/* cc -std=gnu17 -I include libs/system/tests/test_pad_quit.c -pthread -o /tmp/test_pad_quit && /tmp/test_pad_quit
 *
 * Select and Start held together for a second ask whether to close the game (sys_dialog.c, ps3_sysdlg_watch): a
 * short press asks nothing, a hold asks once, No leaves the game running, and a second hold with Yes calls the
 * renderer's quit. With system.pad_quit off nothing is asked. */
#include "../sys_dialog.c"

static int s_setting = 1;
const char* ps3_settings_str(const char* section, const char* key, const char* env, const char* def)
{
    (void)section; (void)key; (void)env;
    return def;
}
int ps3_settings_bool(const char* section, const char* key, const char* env, int def)
{
    (void)section; (void)env; (void)def;
    return strcmp(key, "pad_quit") == 0 ? s_setting : def;
}
int ps3_settings_ieq(const char* a, const char* b) { return strcmp(a, b) == 0; }

static volatile int s_quits;
static void quit(void) { __atomic_add_fetch(&s_quits, 1, __ATOMIC_ACQ_REL); }

static unsigned failures;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); failures++; } } while (0)

#define SEL_START (BTN_SELECT | BTN_START)

/* Reports every 10 ms for ms, as cellPad hands them over: to the watch, and to an open question. */
static void reports(uint32_t b, unsigned ms)
{
    for (unsigned t = 0; t < ms; t += 10) {
        ps3_sysdlg_watch(b);
        if (ps3_sysdlg_active()) ps3_sysdlg_pad(b, 128);
        sleep_ms(10);
    }
}

static int wait_open(int open, unsigned ms)
{
    for (unsigned t = 0; t < ms; t += 10) {
        if ((ps3_sysdlg_state() != 0) == open) return 1;
        sleep_ms(10);
    }
    return 0;
}

int main(void)
{
    ps3_sysdlg_drawn();
    ps3_sysdlg_set_quit(quit);

    reports(SEL_START, 400);                       /* a short press asks nothing */
    reports(0, 100);
    CHECK(ps3_sysdlg_state() == 0);

    reports(SEL_START, 1300);                      /* a hold asks */
    CHECK(wait_open(1, 1000));
    PS3SysDialog v;
    CHECK(ps3_sysdlg_view(&v) && v.focus == 1 && strcmp(v.choice[0], "Yes") == 0);
    reports(SEL_START, 1300);                      /* held on: asked once only */
    reports(0, 300);
    reports(BTN_CIRCLE, 100);                      /* No (back) */
    CHECK(wait_open(0, 1000));
    reports(0, 100);
    CHECK(s_quits == 0);
    CHECK(!ps3_sysdlg_active());                   /* the pad is the title's again */

    reports(SEL_START, 1300);                      /* again, and Yes */
    CHECK(wait_open(1, 1000));
    reports(0, 300);
    reports(BTN_LEFT, 100);
    reports(0, 100);
    reports(BTN_CROSS, 100);
    CHECK(wait_open(0, 1000));
    for (int i = 0; i < 100 && !s_quits; i++) sleep_ms(10);
    CHECK(s_quits == 1);
    reports(0, 100);

    s_quit_on = -1;                                /* system.pad_quit off: a hold asks nothing */
    s_setting = 0;
    reports(SEL_START, 1500);
    CHECK(ps3_sysdlg_state() == 0);

    printf("[%s] Select + Start: a hold asks once, No keeps the game, Yes quits, off asks nothing (%u failures)\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
