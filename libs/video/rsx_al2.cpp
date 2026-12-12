/*
 * ps3recomp - AMD Anti-Lag 2 (rsx_al2.h).
 */
#include "rsx_al2.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>

#include "../../third_party/antilag2/ffx_antilag2_dx12.h"
#include "ps3emu/ps3_settings.h"

static AMD::AntiLag2DX12::Context s_ctx = {};
static int s_on;
static bool s_enable;   /* "bypass" (a test): called each frame with it off, so the driver's monitor shows the game's own latency */
static unsigned s_updates_failed;

/* The private data FSR's swap chain (3.1.1 on) reads before each present, to tell the driver whether the frame is
 * generated: the SDK's README gives the GUID and the layout. */
static const GUID IID_IFfxAntiLag2Data = {0x5083ae5b, 0x8070, 0x4fca, {0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13}};
struct AntiLag2Data {
    AMD::AntiLag2DX12::Context* context;
    bool enabled;
};

extern "C" int rsx_al2_start(void* device, unsigned vendor, const char* mode)
{
    if (!device || !mode || ps3_settings_ieq(mode, "off")) return 0;
    if (vendor != 0x1002) {
        printf("[D3D12] anti-lag 2: off, not an AMD GPU\n");
        return 0;
    }
    const HRESULT hr = AMD::AntiLag2DX12::Initialize(&s_ctx, (ID3D12Device*)device);
    if (hr != S_OK) {
        printf("[D3D12] anti-lag 2: off, %s (0x%08lX)\n",
               hr == E_HANDLE ? "the Radeon driver's amdxc64.dll is not loaded" : "this driver does not have it",
               (unsigned long)hr);
        return 0;
    }
    s_on = 1;
    s_enable = !ps3_settings_ieq(mode, "bypass");
    printf("[D3D12] anti-lag 2: %s\n", s_enable ? "on" : "bypassed (a test: called each frame, off)");
    return 1;
}

extern "C" int rsx_al2_on(void) { return s_on; }

extern "C" void rsx_al2_flip_release(int after)
{
    if (!s_on || after) return;
    const HRESULT hr = AMD::AntiLag2DX12::Update(&s_ctx, s_enable, 0);
    if (hr != S_OK && s_updates_failed++ < 4)
        printf("[D3D12] anti-lag 2: its delay failed (0x%08lX)\n", (unsigned long)hr);
}

extern "C" void rsx_al2_present(void* swap_chain, int generating)
{
    if (!s_on || !generating || !swap_chain) return;
    AntiLag2Data data = { &s_ctx, s_enable };
    ((IDXGISwapChain*)swap_chain)->SetPrivateData(IID_IFfxAntiLag2Data, sizeof data, &data);
    if (s_enable) AMD::AntiLag2DX12::MarkEndOfFrameRendering(&s_ctx);
}

extern "C" const char* rsx_al2_label(void) { return !s_on ? "" : s_enable ? "Anti-Lag 2 On" : "Anti-Lag 2 bypassed"; }

extern "C" void rsx_al2_shutdown(void)
{
    if (!s_on) return;
    s_on = 0;
    AMD::AntiLag2DX12::DeInitialize(&s_ctx);
}
