/* gcc -std=gnu17 -I include -I runtime/settings -ffunction-sections -Wl,--gc-sections -pthread
 *   libs/system/tests/test_no_syscache.c libs/system/cellSysutil.c runtime/settings/ps3_settings.c
 *   -o /tmp/test_no_syscache && /tmp/test_no_syscache */
#include "../cellSysutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockline_lock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void np_psnr_pump(void) {}
void ps3_np_eula_tick(void) {}
void cellMsgDialog_tick(void) {}
/* cellSysutil.c declares vm_write32 extern (the runtime defines it); the test stores the word big-endian like the runtime. */
void vm_write32(uint64_t a, uint32_t v) { for (int i = 0; i < 4; i++) vm_base[a + i] = (uint8_t)(v >> (24 - 8 * i)); }
void vm_write8(uint64_t a, uint8_t v) { vm_base[a] = v; }

static unsigned failures;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); failures++; \
} } while (0)

int main(void)
{
    vm_base = calloc(1, 65536);
    if (!vm_base) return 2;
    unsetenv("PS3_HDD1_ROOT");
    memcpy(vm_base + 0x100, "BCES01741", 10);

    g_ps3_no_syscache = 1;
    CHECK(cellSysCacheMount((char*)0x100) == (s32)CELL_SYSCACHE_ERROR_ACCESS_ERROR);
    CHECK(vm_base[0x120] == 0);                            /* no path handed out */
    CHECK(cellSysCacheMount(NULL) != CELL_OK);

    g_ps3_no_syscache = 0;
    CHECK(cellSysCacheMount((char*)0x100) == CELL_OK);
    CHECK(!strcmp((const char*)vm_base + 0x120, "/dev_hdd1/cache/BCES01741"));
    if (failures) return 1;
    puts("PASS: cellSysCacheMount refuses when the port has no cache, and mounts otherwise");
    return 0;
}
