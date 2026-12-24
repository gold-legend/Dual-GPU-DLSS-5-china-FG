// Experimental Intel XeSS Frame Generation 2x on GPU 1 (the neural card).
// Wraps Prism's HWND swapchain (DComp composition swapchains are not accepted
// by XeSS-FG InitFromSwapChain, verified with the standalone probe), copies the
// GPU1-local NV motion vectors, and resamples depth to the MV resolution so
// XeSS-FG gets same-size DEPTH and MOTION_VECTOR inputs.

#include "fg_xess.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"
#include "t119_keys.hpp"
#include "xess_sdk/xell/xell_d3d12.h"
#include "xess_sdk/xess_fg/xefg_swapchain_d3d12.h"
#include "xefg_pacing.h"

namespace mgpu::xess
{
namespace
{
constexpr int kSlots = 4;

struct cfg_t
{
    bool enabled = false;
    int multiplier = 2;
    bool depth_inverted = true;
    float fov = 90.0f, near_z = 0.1f, far_z = 10000.0f;
    bool mv_pixels = true;
    bool invert_mv = false;
};

bool module_dir(wchar_t *dir, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    wcscpy_s(dir, n, mod);
    return true;
}

cfg_t load_cfg()
{
    cfg_t c{};
    wchar_t dir[MAX_PATH] = {};
    if (!module_dir(dir, MAX_PATH)) return c;
    wchar_t path[MAX_PATH] = {};
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return c;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return c;
    const char *v = mgpu::config::find(buf.data(), got, "XeSSFG");
    c.enabled = v != nullptr && atoi(v) == 1;
    v = mgpu::config::find(buf.data(), got, "XeSSMultiplier");
    c.multiplier = v != nullptr ? atoi(v) : 2;
    if (c.multiplier < 1) c.multiplier = 1;
    if (c.multiplier > 2) c.multiplier = 2;   // non-Intel XeSS-FG supports 1 generated frame (2x)
    v = mgpu::config::find(buf.data(), got, "DepthInverted");
    c.depth_inverted = v == nullptr || atoi(v) != 0;
    auto fkey = [&](const char *key, float dflt, float lo, float hi) {
        const char *x = mgpu::config::find(buf.data(), got, key);
        if (x == nullptr) return dflt;
        char *end = nullptr;
        const double d = strtod(x, &end);
        return end == x || d < lo || d > hi ? dflt : (float)d;
    };
    c.fov = fkey("FGFov", 90.0f, 20.0f, 170.0f);
    c.near_z = fkey("FGNear", 0.1f, 0.0001f, 1000.0f);
    c.far_z = fkey("FGFar", 10000.0f, 1.0f, 1.0e7f);
    v = mgpu::config::find(buf.data(), got, "FGMvUnit");
    c.mv_pixels = v == nullptr || atoi(v) != 0;
    v = mgpu::config::find(buf.data(), got, "FGInvertMV");
    c.invert_mv = v != nullptr && atoi(v) == 1;
    return c;
}

const cfg_t &C()
{
    static const cfg_t c = load_cfg();
    return c;
}

// ---- dynamically loaded XeLL / XeSS-FG entry points ----
using pfn_xell_create = xell_result_t (*)(ID3D12Device *, xell_context_handle_t *);
using pfn_xell_destroy = xell_result_t (*)(xell_context_handle_t);
using pfn_xell_sleep_mode = xell_result_t (*)(xell_context_handle_t, const xell_sleep_params_t *);
using pfn_xell_marker = xell_result_t (*)(xell_context_handle_t, uint32_t, xell_latency_marker_type_t);
using pfn_xell_set_log = xell_result_t (*)(xell_context_handle_t, xell_logging_level_t, xell_app_log_callback_t);

using pfn_create_ctx = xefg_swapchain_result_t (*)(ID3D12Device *, xefg_swapchain_handle_t *);
using pfn_set_log = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, xefg_swapchain_logging_level_t,
                                                xefg_swapchain_app_log_callback_t, void *);
using pfn_set_latency = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, void *);
using pfn_get_props = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, const xefg_swapchain_d3d12_init_params_t *,
                                                  uint32_t, uint32_t, DXGI_FORMAT, xefg_swapchain_properties_t *);
using pfn_init_from_swapchain = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, ID3D12CommandQueue *,
                                                            const xefg_swapchain_d3d12_init_params_t *);
using pfn_get_swapchain = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, REFIID, void **);
using pfn_tag_resource = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, ID3D12CommandList *, uint32_t,
                                                     const xefg_swapchain_d3d12_resource_data_t *);
using pfn_tag_constants = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t,
                                                      const xefg_swapchain_frame_constant_data_t *);
using pfn_set_present_id = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
using pfn_set_enabled = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
using pfn_set_num_interp = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
using pfn_get_last_status = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, xefg_swapchain_present_status_t *);
using pfn_destroy = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t);

HMODULE g_dll_xell = nullptr, g_dll_fg = nullptr;
pfn_xell_create p_xell_create = nullptr;
pfn_xell_destroy p_xell_destroy = nullptr;
pfn_xell_sleep_mode p_xell_sleep_mode = nullptr;
pfn_xell_marker p_xell_marker = nullptr;
pfn_xell_set_log p_xell_set_log = nullptr;
pfn_create_ctx p_create_ctx = nullptr;
pfn_set_log p_set_log = nullptr;
pfn_set_latency p_set_latency = nullptr;
pfn_get_props p_get_props = nullptr;
pfn_init_from_swapchain p_init_from_swapchain = nullptr;
pfn_get_swapchain p_get_swapchain = nullptr;
pfn_tag_resource p_tag_resource = nullptr;
pfn_tag_constants p_tag_constants = nullptr;
pfn_set_present_id p_set_present_id = nullptr;
pfn_set_enabled p_set_enabled = nullptr;
pfn_set_num_interp p_set_num_interp = nullptr;
pfn_get_last_status p_get_last_status = nullptr;
pfn_destroy p_destroy = nullptr;

void xell_log_cb(const char *msg, xell_logging_level_t lvl)
{
    if (msg == nullptr) return;
    if (strstr(msg, "Sleep") == nullptr && strstr(msg, "sleep") == nullptr &&
        strstr(msg, "FPS") == nullptr && strstr(msg, "Target") == nullptr &&
        strstr(msg, "VSync") == nullptr && strstr(msg, "interval") == nullptr &&
        strstr(msg, "Latency") == nullptr && strstr(msg, "Presentation") == nullptr &&
        strstr(msg, "FrameStats") == nullptr)
        return;
    static std::atomic<unsigned> n{0};
    const unsigned k = n.fetch_add(1, std::memory_order_relaxed);
    if (k >= 120u && (k % 200u) != 0u) return;
    char line[768];
    snprintf(line, sizeof line, "[MGPU][XELL] %s", msg);
    mgpu::diag::info(line);
}

void xess_log_cb(const char *msg, xefg_swapchain_logging_level_t lvl, void *)
{
    if (msg == nullptr) return;
    char line[1024];
    snprintf(line, sizeof line, "[MGPU][XESS] %s", msg);
    if ((int)lvl >= (int)XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING) mgpu::diag::warn(line);
    else mgpu::diag::info(line);
}

std::mutex g_mu;
xell_context_handle_t g_xell = nullptr;
xefg_swapchain_handle_t g_h = nullptr;
bool g_swap_ready = false;
bool g_enabled_state = false;
bool g_need_reset = true;
uint32_t g_present_seq = 0;
uint32_t g_last_present_id = 0;
uint32_t g_cur_present = 0;
unsigned long long g_tagged = 0, g_presented = 0, g_tag_fail = 0;
std::atomic<uint32_t> g_last_frames_per_present{1};   // XeSS status.framesPresented of the last real Present
double g_present_enter_ms = 0.0;
double g_present_cpu_sum_ms = 0.0, g_present_cpu_max_ms = 0.0;
unsigned long long g_present_cpu_n = 0;

ID3D12Device *g_dev = nullptr;   // borrowed
arm_info g_arm{};
bool g_arm_valid = false;

// ---- proxy resources + depth resample compute ----
ID3D12RootSignature *g_rs = nullptr;
ID3D12PipelineState *g_pso = nullptr;
ID3D12PipelineState *g_mv_pso = nullptr;
ID3D12DescriptorHeap *g_heap = nullptr;
UINT g_inc = 0;
bool g_pipe_ok = false;
unsigned g_proxy_mw = 0, g_proxy_mh = 0;
DXGI_FORMAT g_proxy_mvfmt = DXGI_FORMAT_UNKNOWN;
bool g_proxy_ok = false;

struct proxy_slot
{
    ID3D12Resource *mvec = nullptr;
    ID3D12Resource *depth = nullptr;
    D3D12_RESOURCE_STATES mvec_state = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_COMMON;
    bool valid = false;
    bool flow = false;
    uint64_t frame = 0;
    float mv_el = 1.0f;
        double qpc_ms = 0.0;
    double src_ms = 0.0;   // game render-thread submit timestamp (QPC ms)
};
proxy_slot g_slots[kSlots];
unsigned g_rec_seq = 0;
int g_pending_slot = -1;
bool g_have_pending = false;
double g_pending_ms = 0.0, g_last_tag_ms = 0.0;
uint64_t g_pending_frame = 0;
float g_pending_mv_el = 1.0f;
// Observation queued at tag_frame() and committed in after_present() ONLY when
// XeFG actually presented all multiplier frames (2RadeonNR ffx_core_reuse.cpp
// 9074-9094: ObserveFeed sits behind outFgResult==0 && outFramesPresented==mult).
bool g_obs_valid = false;
uint64_t g_obs_frame = 0;
double g_obs_src_ms = 0.0, g_obs_src_fps = 0.0;
bool g_obs_reset = false;

// 2RadeonNR pattern: frameRenderTime is the median source-arrival interval
// (9 frames), NOT the interval between frames XeSS accepted.  Feeding the
// accepted cadence back into XeSS turns a transient stall into a stable
// self-lock at half rate.
double g_source_iv[9]{};
int g_source_iv_n = 0, g_source_iv_pos = 9;
double g_last_source_ms = 0.0;
uint64_t g_last_source_game = 0;

// src_ms is the game-render-thread seal timestamp (QPC converted to ms), not
// the wall time when GPU1 happens to consume the frame. When frames are
// skipped / consumed in a burst, divide by the game-frame delta so one sample
// stays one source frame interval. Feeding the consume/present loop interval
// back into XeSS makes Present's XeLL wait self-lock at ~40fps.
void note_source_arrival_locked(double src_ms, uint64_t game_frame)
{
    if (g_last_source_ms > 0.0 && game_frame > g_last_source_game)
    {
        const uint64_t gap = game_frame - g_last_source_game;
        const double d = (src_ms - g_last_source_ms) / (double)gap;
        if (d >= 2.0 && d <= 100.0)
        {
            g_source_iv[g_source_iv_pos] = d;
            g_source_iv_pos = (g_source_iv_pos + 1) % 9;
            if (g_source_iv_n < 9) ++g_source_iv_n;
        }
    }
    g_last_source_ms = src_ms;
    g_last_source_game = game_frame;
}

double source_render_ms_locked()
{
    if (g_source_iv_n <= 0) return 16.7;
    double v[9];
    for (int i = 0; i < g_source_iv_n; ++i) v[i] = g_source_iv[i];
    for (int i = 1; i < g_source_iv_n; ++i)
    {
        const double x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; --j; }
        v[j + 1] = x;
    }
    double m = v[g_source_iv_n / 2];
    if (m < 2.0) m = 2.0;
    if (m > 100.0) m = 100.0;
    return m;
}

double now_ms()
{
    LARGE_INTEGER n{}, f{};
    QueryPerformanceCounter(&n);
    QueryPerformanceFrequency(&f);
    return f.QuadPart != 0 ? (double)n.QuadPart * 1000.0 / (double)f.QuadPart : 0.0;
}

// ---- Continuity-only auto source FPS cap (ported from 2RadeonNR GameFpsLimiter) ----
// Only a real skipped source frame (gameFrame advances by > 1 with no reset and a
// short src gap) steps the game-present cap down. Menus, loads, resets and model
// changes never lower it. Sustained continuous feed probes upward slowly.
// The target is published to t119; mgpu_frame_cap_tick() then paces the GAME
// Present, so 5060 Ti stops rendering frames the 3070 Ti XeFG cannot consume.
struct auto_fps_cap
{
    static constexpr double kMinFps = 20.0, kMaxFps = 120.0;
    static constexpr double kStepDownFps = 4.0, kProbeUpFps = 2.0, kProbeBackoffFps = 2.0;
    static constexpr double kStepDownCooldownSec = 2.0, kInitialProbeWaitSec = 10.0;
    static constexpr double kProbeStepIntervalSec = 4.0, kMaxProbeWaitSec = 30.0;

    bool have_prev = false;
    uint64_t prev_frame = 0;
    double prev_src_ms = 0.0, last_gap_ms = 0.0;
    double target_fps = 0.0, cooldown_until_s = 0.0, clean_start_s = 0.0;
    double probe_wait_s = kInitialProbeWaitSec;
    bool in_probe_up = false;
    unsigned drops = 0, probes = 0;

    void reset()
    {
        have_prev = false; prev_frame = 0; prev_src_ms = 0.0; last_gap_ms = 0.0;
        target_fps = 0.0; cooldown_until_s = 0.0; clean_start_s = 0.0;
        probe_wait_s = kInitialProbeWaitSec; in_probe_up = false;
        drops = 0; probes = 0;
    }

    // Faithful port of 2RadeonNR GameFpsLimiter::ObserveFeed (src_bform_xefg.h:1106).
    // Returns the new target (0 = uncapped).
    double observe(uint64_t frame, double src_ms, double src_fps, bool reset_history, double now_s)
    {
        bool fake = reset_history || !have_prev || frame <= prev_frame;
        const double gap_ms = have_prev ? (src_ms - prev_src_ms) : 0.0;
        if (!fake && gap_ms >= 250.0) fake = true;
        last_gap_ms = gap_ms;
        const bool real_drop = !fake && frame > prev_frame + 1;
        have_prev = true; prev_frame = frame; prev_src_ms = src_ms;

        if (fake)
        {
            // Fake discontinuity: NEVER step down; give a 1 s settle window.
            clean_start_s = now_s + 1.0;
            in_probe_up = false;
            return target_fps;
        }
        if (real_drop)
        {
            if (now_s < cooldown_until_s) return target_fps;
            ++drops;
            if (target_fps <= 0.5)
            {
                // First real drop while uncapped: engage just below source FPS.
                const double seed = (src_fps >= 24.0 && src_fps <= 240.0) ? src_fps : 60.0;
                target_fps = std::clamp(std::floor(seed) - kStepDownFps, kMinFps, kMaxFps);
                probe_wait_s = kInitialProbeWaitSec;
                in_probe_up = false;
            }
            else if (in_probe_up)
            {
                // Hit a drop after probing up: back off gently, lengthen next wait.
                target_fps = std::clamp(target_fps - kProbeBackoffFps, kMinFps, kMaxFps);
                probe_wait_s = (std::min)(kMaxProbeWaitSec, probe_wait_s * 1.5);
                in_probe_up = false;
            }
            else
            {
                target_fps = std::clamp(target_fps - kStepDownFps, kMinFps, kMaxFps);
                probe_wait_s = kInitialProbeWaitSec;
            }
            cooldown_until_s = now_s + kStepDownCooldownSec;
            clean_start_s = cooldown_until_s;
            return target_fps;
        }

        // Continuous frame fed to XeFG.
        if (target_fps <= 0.5) return 0.0;
        if (now_s < cooldown_until_s) { clean_start_s = cooldown_until_s; return target_fps; }
        if (clean_start_s <= 0.0) { clean_start_s = now_s; return target_fps; }
        if (src_fps > 1.0 && src_fps < target_fps - 4.0) { clean_start_s = now_s; return target_fps; }
        const double need = in_probe_up ? kProbeStepIntervalSec : probe_wait_s;
        if (now_s - clean_start_s >= need)
        {
            if (target_fps >= kMaxFps - 0.5)
            {
                target_fps = 0.0; in_probe_up = false; probe_wait_s = kInitialProbeWaitSec;
            }
            else
            {
                target_fps = std::clamp(target_fps + kProbeUpFps, kMinFps, kMaxFps);
                in_probe_up = true; ++probes; clean_start_s = now_s;
            }
        }
        return target_fps;
    }
};
auto_fps_cap g_auto_cap;

void rel(IUnknown *&p)
{
    if (p != nullptr) { p->Release(); p = nullptr; }
}

void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (r == nullptr || before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}

const char *kDepthResampleHLSL =
    "cbuffer K : register(b0) { uint OW; uint OH; uint IW; uint IH; };\n"
    "Texture2D<float> DIn : register(t0);\n"
    "RWTexture2D<float> DOut : register(u0);\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) {\n"
    "  if (id.x >= OW || id.y >= OH) return;\n"
    "  uint ix = (uint)(((float)id.x + 0.5) * (float)IW / (float)OW);\n"
    "  uint iy = (uint)(((float)id.y + 0.5) * (float)IH / (float)OH);\n"
    "  ix = min(ix, IW - 1u); iy = min(iy, IH - 1u);\n"
    "  DOut[id.xy] = DIn.Load(int3((int)ix, (int)iy, 0));\n"
    "}\n";

// PairFlow is full output resolution (3840x2160 RG16F, output pixels). XeSS
// is armed for its proxy MV size (1920x1080 RG16F), so resample the flow into
// the proxy with a sampling artifact-free 2x2 box average. Flow values stay
// in full-output pixels; tag_frame uses motionVectorScale=1 for this source.
const char *kMvResampleHLSL =
    "cbuffer K : register(b0) { uint OW; uint OH; uint IW; uint IH; };\n"
    "Texture2D<float2> MIn : register(t0);\n"
    "RWTexture2D<float2> MOut : register(u0);\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) {\n"
    "  if (id.x >= OW || id.y >= OH) return;\n"
    "  float sx = (float)IW / (float)OW, sy = (float)IH / (float)OH;\n"
    "  float fx0 = (float)id.x * sx, fy0 = (float)id.y * sy;\n"
    "  int x0 = clamp((int)floor(fx0), 0, (int)IW - 1);\n"
    "  int y0 = clamp((int)floor(fy0), 0, (int)IH - 1);\n"
    "  int x1 = clamp((int)floor(fx0 + sx - 1.0f), 0, (int)IW - 1);\n"
    "  int y1 = clamp((int)floor(fy0 + sy - 1.0f), 0, (int)IH - 1);\n"
    "  float2 a = MIn.Load(int3(x0, y0, 0));\n"
    "  float2 b = MIn.Load(int3(x1, y0, 0));\n"
    "  float2 c = MIn.Load(int3(x0, y1, 0));\n"
    "  float2 d = MIn.Load(int3(x1, y1, 0));\n"
    "  MOut[id.xy] = (a + b + c + d) * 0.25f;\n"
    "}\n";

typedef HRESULT (WINAPI *pfn_d3dcompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                         ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                         ID3DBlob **, ID3DBlob **);

bool ensure_pipeline_locked(ID3D12Device *dev)
{
    if (g_pipe_ok) return true;
    if (dev == nullptr) return false;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 0;
    params[1].Constants.RegisterSpace = 0;
    params[1].Constants.Num32BitValues = 4;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 0;
    rsd.pStaticSamplers = nullptr;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob *sig = nullptr, *err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr) || sig == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] D3D12SerializeRootSignature failed");
        if (err != nullptr) err->Release();
        return false;
    }
    hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rs));
    sig->Release();
    if (FAILED(hr) || g_rs == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] CreateRootSignature failed");
        return false;
    }

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    pfn_d3dcompile compile = dc != nullptr ? (pfn_d3dcompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (compile == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] d3dcompiler_47.dll / D3DCompile unavailable - depth resample disabled");
        return false;
    }
    ID3DBlob *cs = nullptr;
    err = nullptr;
    hr = compile(kDepthResampleHLSL, strlen(kDepthResampleHLSL), "xess_depth_resample", nullptr, nullptr,
                 "main", "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        char line[512];
        snprintf(line, sizeof line, "[MGPU][XESS] depth resample HLSL compile failed hr=0x%08X %s",
                 (unsigned)hr, err != nullptr ? (const char *)err->GetBufferPointer() : "");
        mgpu::diag::error(line);
        if (err != nullptr) err->Release();
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.CS.pShaderBytecode = cs->GetBufferPointer();
    pd.CS.BytecodeLength = cs->GetBufferSize();
    hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso));
    cs->Release();
    if (FAILED(hr) || g_pso == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] CreateComputePipelineState failed");
        return false;
    }

    cs = nullptr;
    err = nullptr;
    hr = compile(kMvResampleHLSL, strlen(kMvResampleHLSL), "xess_mv_resample", nullptr, nullptr,
                 "main", "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        char line[512];
        snprintf(line, sizeof line, "[MGPU][XESS] MV resample HLSL compile failed hr=0x%08X %s",
                 (unsigned)hr, err != nullptr ? (const char *)err->GetBufferPointer() : "");
        mgpu::diag::error(line);
        if (err != nullptr) err->Release();
        return false;
    }
    pd.CS.pShaderBytecode = cs->GetBufferPointer();
    pd.CS.BytecodeLength = cs->GetBufferSize();
    hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_mv_pso));
    cs->Release();
    if (FAILED(hr) || g_mv_pso == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] CreateComputePipelineState(MV resample) failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSlots * 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    if (FAILED(hr) || g_heap == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] descriptor heap creation failed");
        return false;
    }
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_pipe_ok = true;
    mgpu::diag::info("[MGPU][XESS] depth/MV resample compute pipelines ready (cs_5_0)");
    return true;
}

void release_proxies_locked()
{
    for (int i = 0; i < kSlots; ++i)
    {
        rel(reinterpret_cast<IUnknown *&>(g_slots[i].mvec));
        rel(reinterpret_cast<IUnknown *&>(g_slots[i].depth));
        g_slots[i] = proxy_slot{};
    }
    g_proxy_mw = g_proxy_mh = 0;
    g_proxy_mvfmt = DXGI_FORMAT_UNKNOWN;
    g_proxy_ok = false;
}

void make_depth_uav(ID3D12Device *dev, int slot_i)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE uav = g_heap->GetCPUDescriptorHandleForHeapStart();
    uav.ptr += (size_t)(slot_i * 2 + 1) * g_inc;
    dev->CreateUnorderedAccessView(g_slots[slot_i].depth, nullptr, &ud, uav);
}

void make_proxy_mvec_uav(ID3D12Device *dev, int slot_i)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = g_proxy_mvfmt;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE uav = g_heap->GetCPUDescriptorHandleForHeapStart();
    uav.ptr += (size_t)(slot_i * 2 + 1) * g_inc;
    dev->CreateUnorderedAccessView(g_slots[slot_i].mvec, nullptr, &ud, uav);
}

bool ensure_proxies_sized_locked(ID3D12Device *dev, unsigned mw, unsigned mh,
                                 DXGI_FORMAT mvfmt, ID3D12Resource *depth)
{
    if (depth == nullptr || mw == 0 || mh == 0 || mw > 16384 || mh > 16384) return false;
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    if (dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    // The XeSS-FG swapchain context is armed for ONE MV resolution. Never
    // release and recreate the proxy ring at a different size mid-run: when a
    // single MV-invalid frame handed in the full-size zero field (tex_mvec_fg)
    // this rebuilt every proxy at 4K while XeSS still expected 1080p, and GPU 1
    // hung (DXGI_ERROR_DEVICE_HUNG at 13:03:06 on 2026-12-20). Reject the
    // mismatched frame and let the caller pause interpolation for that Present.
    if (g_proxy_ok)
    {
        if (mw == g_proxy_mw && mh == g_proxy_mh && mvfmt == g_proxy_mvfmt) return true;
        static unsigned long long rejected = 0;
        if (++rejected == 1ull || (rejected % 120ull) == 0ull)
        {
            char line[260];
            snprintf(line, sizeof line,
                     "[MGPU][XESS] skipped frame: MV %ux%u fmt=%u != proxy %ux%u fmt=%u (x%llu) - proxy ring not rebuilt",
                     mw, mh, (unsigned)mvfmt, g_proxy_mw, g_proxy_mh, (unsigned)g_proxy_mvfmt, rejected);
            mgpu::diag::warn(line);
        }
        return false;
    }
    if (g_arm_valid && g_arm.mvec_w != 0u && g_arm.mvec_h != 0u &&
        (mw != g_arm.mvec_w || mh != g_arm.mvec_h))
    {
        static unsigned long long rejected = 0;
        if (++rejected == 1ull || (rejected % 120ull) == 0ull)
        {
            char line[260];
            snprintf(line, sizeof line,
                     "[MGPU][XESS] skipped frame: MV %ux%u != armed %ux%u (x%llu) - proxy ring not created",
                     mw, mh, g_arm.mvec_w, g_arm.mvec_h, rejected);
            mgpu::diag::warn(line);
        }
        return false;
    }

    release_proxies_locked();
    for (int i = 0; i < kSlots; ++i)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC rm{};
        rm.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rm.Width = mw; rm.Height = mh; rm.DepthOrArraySize = 1; rm.MipLevels = 1;
        rm.Format = mvfmt; rm.SampleDesc = {1, 0}; rm.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rm.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rm,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&g_slots[i].mvec));
        if (FAILED(hr)) { release_proxies_locked(); mgpu::diag::error("[MGPU][XESS] proxy MV allocation failed"); return false; }

        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = mw; rd.Height = mh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R32_FLOAT; rd.SampleDesc = {1, 0}; rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                          D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&g_slots[i].depth));
        if (FAILED(hr)) { release_proxies_locked(); mgpu::diag::error("[MGPU][XESS] proxy depth allocation failed"); return false; }

        g_slots[i].mvec_state = D3D12_RESOURCE_STATE_COMMON;
        g_slots[i].depth_state = D3D12_RESOURCE_STATE_COMMON;
    }
    g_proxy_mw = mw; g_proxy_mh = mh; g_proxy_mvfmt = mvfmt; g_proxy_ok = true;
    for (int i = 0; i < kSlots; ++i)
        make_depth_uav(dev, i);
    char line[256];
    snprintf(line, sizeof line, "[MGPU][XESS] proxy textures created: MVs %ux%u fmt=%u (copy/flow resample), depth -> %ux%u R32_FLOAT (resample)",
             mw, mh, (unsigned)mvfmt, mw, mh);
    mgpu::diag::info(line);
    return true;
}

bool ensure_proxies_locked(ID3D12Device *dev, ID3D12Resource *mvec, ID3D12Resource *depth)
{
    if (mvec == nullptr || depth == nullptr) return false;
    const D3D12_RESOURCE_DESC md = mvec->GetDesc();
    if (md.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        md.Width == 0 || md.Height == 0 || md.Width > 16384 || md.Height > 16384)
        return false;
    return ensure_proxies_sized_locked(dev, (unsigned)md.Width, (unsigned)md.Height,
                                       md.Format, depth);
}

bool ensure_flow_proxies_locked(ID3D12Device *dev, ID3D12Resource *flow, ID3D12Resource *depth)
{
    if (flow == nullptr || depth == nullptr) return false;
    const D3D12_RESOURCE_DESC fd = flow->GetDesc();
    if (fd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        fd.Format != DXGI_FORMAT_R16G16_FLOAT || fd.Width == 0 || fd.Height == 0)
        return false;
    unsigned mw = (g_arm_valid && g_arm.mvec_w != 0u) ? g_arm.mvec_w : (unsigned)fd.Width;
    unsigned mh = (g_arm_valid && g_arm.mvec_h != 0u) ? g_arm.mvec_h : (unsigned)fd.Height;
    return ensure_proxies_sized_locked(dev, mw, mh, DXGI_FORMAT_R16G16_FLOAT, depth);
}

bool load_dlls_locked()
{
    if (g_dll_fg != nullptr) return true;
    wchar_t dir[MAX_PATH] = {};
    if (!module_dir(dir, MAX_PATH)) return false;
    struct cand { const wchar_t *a; const wchar_t *b; };
    const cand cands[] = {
        { L"033-runtime\\033-xemfg\\libxell.dll", L"033-runtime\\033-xemfg\\libxess_fg.dll" },
        { L"libxell.dll", L"libxess_fg.dll" },
    };
    for (const auto &c : cands)
    {
        wchar_t px[MAX_PATH] = {}, pf[MAX_PATH] = {};
        _snwprintf_s(px, MAX_PATH, _TRUNCATE, L"%ls%ls", dir, c.a);
        _snwprintf_s(pf, MAX_PATH, _TRUNCATE, L"%ls%ls", dir, c.b);
        if (GetFileAttributesW(px) == INVALID_FILE_ATTRIBUTES || GetFileAttributesW(pf) == INVALID_FILE_ATTRIBUTES)
            continue;
        HMODULE hx = LoadLibraryExW(px, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (hx == nullptr)
        {
            char line[512]; snprintf(line, sizeof line, "[MGPU][XESS] LoadLibrary(libxell) failed err=%lu", (unsigned long)GetLastError());
            mgpu::diag::warn(line);
            continue;
        }
        HMODULE hf = LoadLibraryExW(pf, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (hf == nullptr)
        {
            char line[512]; snprintf(line, sizeof line, "[MGPU][XESS] LoadLibrary(libxess_fg) failed err=%lu", (unsigned long)GetLastError());
            mgpu::diag::warn(line);
            continue;
        }
        g_dll_xell = hx; g_dll_fg = hf;
        break;
    }
    if (g_dll_fg == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] libxell.dll / libxess_fg.dll not found beside the game (Win64 or 033-runtime\\033-xemfg)");
        return false;
    }
#define RESOLVE(var, type, mod, name) \
    var = reinterpret_cast<type>(GetProcAddress((mod), name)); \
    if (var == nullptr) { mgpu::diag::error("[MGPU][XESS] missing export " name); return false; }
    RESOLVE(p_xell_create, pfn_xell_create, g_dll_xell, "xellD3D12CreateContext");
    RESOLVE(p_xell_destroy, pfn_xell_destroy, g_dll_xell, "xellDestroyContext");
    RESOLVE(p_xell_sleep_mode, pfn_xell_sleep_mode, g_dll_xell, "xellSetSleepMode");
    RESOLVE(p_xell_marker, pfn_xell_marker, g_dll_xell, "xellAddMarkerData");
    p_xell_set_log = reinterpret_cast<pfn_xell_set_log>(GetProcAddress(g_dll_xell, "xellSetLoggingCallback"));
    if (p_xell_set_log == nullptr)
        mgpu::diag::warn("[MGPU][XESS] missing export xellSetLoggingCallback (diagnostic only)");
    RESOLVE(p_create_ctx, pfn_create_ctx, g_dll_fg, "xefgSwapChainD3D12CreateContext");
    RESOLVE(p_set_log, pfn_set_log, g_dll_fg, "xefgSwapChainSetLoggingCallback");
    RESOLVE(p_set_latency, pfn_set_latency, g_dll_fg, "xefgSwapChainSetLatencyReduction");
    RESOLVE(p_get_props, pfn_get_props, g_dll_fg, "xefgSwapChainD3D12GetProperties");
    RESOLVE(p_init_from_swapchain, pfn_init_from_swapchain, g_dll_fg, "xefgSwapChainD3D12InitFromSwapChain");
    RESOLVE(p_get_swapchain, pfn_get_swapchain, g_dll_fg, "xefgSwapChainD3D12GetSwapChainPtr");
    RESOLVE(p_tag_resource, pfn_tag_resource, g_dll_fg, "xefgSwapChainD3D12TagFrameResource");
    RESOLVE(p_tag_constants, pfn_tag_constants, g_dll_fg, "xefgSwapChainTagFrameConstants");
    RESOLVE(p_set_present_id, pfn_set_present_id, g_dll_fg, "xefgSwapChainSetPresentId");
    RESOLVE(p_set_enabled, pfn_set_enabled, g_dll_fg, "xefgSwapChainSetEnabled");
    RESOLVE(p_set_num_interp, pfn_set_num_interp, g_dll_fg, "xefgSwapChainSetNumInterpolatedFrames");
    RESOLVE(p_get_last_status, pfn_get_last_status, g_dll_fg, "xefgSwapChainGetLastPresentStatus");
    RESOLVE(p_destroy, pfn_destroy, g_dll_fg, "xefgSwapChainDestroy");
#undef RESOLVE
    return true;
}

}   // namespace

bool cfg_enabled() { return C().enabled; }
int cfg_multiplier() { return C().multiplier; }
uint32_t frames_per_present() { return g_last_frames_per_present.load(std::memory_order_relaxed); }

bool wrap_swapchain(ID3D12Device *dev, ID3D12CommandQueue *queue,
                    IDXGISwapChain1 *&sc1, UINT width, UINT height,
                    DXGI_FORMAT fmt, bool &fatal)
{
    fatal = false;
    if (!C().enabled) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (dev == nullptr || queue == nullptr || sc1 == nullptr) return false;
    // Keep lowLatencyMode=1 (XeSS FG requires latency reduction), but disable
    // XeLL's CPU sleep so it cannot pace the whole pipeline to ~40fps.
    SetEnvironmentVariableW(L"XELL_DISABLE_SLEEP", L"1");
    mgpu::diag::info("[MGPU][XESS] XELL_DISABLE_SLEEP=1 set before XeLL context");
    if (!load_dlls_locked()) return false;
    // 2RadeonNR: repair libxess_fg 1.3.1.78's own scheduler/timestamp thunks
    // before creating the context (same build, TimeDateStamp 0x69CB0F4D).
    XeFGPacing::SetLogger([](const char *msg) { mgpu::diag::info(msg); });
    XeFGPacing::Install(reinterpret_cast<uint8_t *>(g_dll_fg));

    xell_result_t xr = p_xell_create(dev, &g_xell);
    if (xr != XELL_RESULT_SUCCESS || g_xell == nullptr)
    {
        char line[256]; snprintf(line, sizeof line, "[MGPU][XESS] xellD3D12CreateContext failed result=%d", (int)xr);
        mgpu::diag::error(line);
        g_xell = nullptr;
        return false;
    }
    if (p_xell_set_log != nullptr) p_xell_set_log(g_xell, XELL_LOGGING_LEVEL_DEBUG, xell_log_cb);
    // 2RadeonNR sets sleep mode BEFORE xefgSwapChainD3D12CreateContext; keep
    // lowLatencyMode=1 (required for interpolation) with minimumIntervalUs=0.
    xell_sleep_params_t sp{};
    sp.bLowLatencyMode = 1;
    sp.bLowLatencyBoost = 0;
    sp.minimumIntervalUs = 0;
    p_xell_sleep_mode(g_xell, &sp);
    xefg_swapchain_result_t r = p_create_ctx(dev, &g_h);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || g_h == nullptr)
    {
        char line[256]; snprintf(line, sizeof line, "[MGPU][XESS] xefgSwapChainD3D12CreateContext failed result=%d", (int)r);
        mgpu::diag::error(line);
        g_h = nullptr;
        p_xell_destroy(g_xell); g_xell = nullptr;
        return false;
    }
    p_set_log(g_h, XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG, xess_log_cb, nullptr);

    // 2RadeonNR (XeFG.cpp / bform_xefg.h): after CreateContext, force
    // XefgSettings.maxFrames=5 and OverrideModel(18) on non-Intel GPUs.  Without
    // this, maxInterpolatedFrames=1 keeps libxess_fg 1.3.1 on the old 2x model
    // path; the reference build uses the multi-frame-capable generic DP4a model
    // 18 even for 2x (SetNumInterpolatedFrames(1) later still selects 2x).
    bool model18 = false;
    {
        const uint8_t *base = reinterpret_cast<const uint8_t *>(g_dll_fg);
        if (base != nullptr)
        {
            const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
            const IMAGE_NT_HEADERS64 *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
            if (dos->e_magic == IMAGE_DOS_SIGNATURE && nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->FileHeader.TimeDateStamp == 0x69CB0F4Du && nt->OptionalHeader.SizeOfImage == 0x015ED000u)
            {
                using fn_settings = uint8_t *(*)();
                auto fn = reinterpret_cast<fn_settings>(const_cast<uint8_t *>(base + 0x1A4610u));
                uint8_t *s = fn();
                float sanity = 0.0f;
                if (s != nullptr)
                {
                    memcpy(&sanity, s + 112, sizeof(float));
                    if (sanity == 0.7f)
                    {
                        const int32_t mid = 18;
                        const uint32_t mf = 5u;
                        s[77] = 1;                          // allowModelOverride
                        s[100] = 1;                         // modelOverrideSet
                        memcpy(s + 104, &mid, sizeof(mid)); // modelOverride
                        s[360] = 1;                         // maxFramesSet
                        memcpy(s + 364, &mf, sizeof(mf));   // maxFrames
                        model18 = true;
                        mgpu::diag::info("[MGPU][XESS] XeFG settings patched like 2RadeonNR: maxFrames=5 OverrideModel(18)");
                    }
                }
            }
        }
        if (!model18)
            mgpu::diag::info("[MGPU][XESS] XeFG model override skipped (build/layout mismatch); staying on default 2x model");
    }

    r = p_set_latency(g_h, g_xell);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        mgpu::diag::warn("[MGPU][XESS] xefgSwapChainSetLatencyReduction failed; continuing");

    xefg_swapchain_d3d12_init_params_t params{};
    params.maxInterpolatedFrames = model18 ? 5u : 1u;   // 2RadeonNR: allocate for multi-frame, then SetNumInterpolatedFrames(1) = 2x
    params.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    if (C().depth_inverted) params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
    xefg_swapchain_properties_t props{};
    r = p_get_props(g_h, &params, width, height, fmt, &props);
    {
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] properties r=%d descriptors=%u maxInterp=%u bufHeap=%llu texHeap=%llu (chain %ux%u fmt=%u, inverted_depth=%d)",
                 (int)r, props.requiredDescriptorCount, props.maxSupportedInterpolations,
                 (unsigned long long)props.tempBufferHeapSize, (unsigned long long)props.tempTextureHeapSize,
                 width, height, (unsigned)fmt, C().depth_inverted ? 1 : 0);
        mgpu::diag::info(line);
    }
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        p_destroy(g_h); g_h = nullptr;
        p_xell_destroy(g_xell); g_xell = nullptr;
        return false;
    }

    // Ownership of the native swapchain transfers to XeSS here.
    params.pApplicationSwapChain = sc1;
    r = p_init_from_swapchain(g_h, queue, &params);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] InitFromSwapChain failed result=%d - XeSS-FG cannot wrap this chain (DComp composition chains are unsupported; Prism must use its HWND bridge window)",
                 (int)r);
        mgpu::diag::error(line);
        sc1 = nullptr;   // ownership was transferred; do not release/use it
        fatal = true;
        p_destroy(g_h); g_h = nullptr;
        p_xell_destroy(g_xell); g_xell = nullptr;
        return false;
    }
    IDXGISwapChain1 *proxy = nullptr;
    r = p_get_swapchain(g_h, __uuidof(IDXGISwapChain1), reinterpret_cast<void **>(&proxy));
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || proxy == nullptr)
    {
        mgpu::diag::error("[MGPU][XESS] GetSwapChainPtr failed after InitFromSwapChain");
        sc1 = nullptr;
        fatal = true;
        p_destroy(g_h); g_h = nullptr;
        p_xell_destroy(g_xell); g_xell = nullptr;
        return false;
    }
    sc1 = proxy;   // owns one reference from GetSwapChainPtr
    p_set_num_interp(g_h, 1);
    p_set_enabled(g_h, 0);
    g_swap_ready = true;
    g_enabled_state = false;
    g_need_reset = true;
    g_present_seq = 0;
    g_cur_present = 0;
    g_dev = dev;
    g_last_source_ms = 0.0;
    g_last_source_game = 0;
    g_source_iv_n = 0;
    g_source_iv_pos = 0;
    g_auto_cap.reset();
    mgpu::t119::set_auto_frame_cap(0);
    g_tagged = g_presented = g_tag_fail = 0;
    g_present_enter_ms = 0.0;
    g_present_cpu_sum_ms = g_present_cpu_max_ms = 0.0;
    g_present_cpu_n = 0;
    g_last_frames_per_present.store(1u, std::memory_order_relaxed);
    mgpu::diag::info("[MGPU][XESS] XeSS-FG 2x wrapped the bridge HWND swapchain on GPU 1 (proxy returned)");
    return true;
}

void arm(const arm_info &i)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_arm = i;
    g_arm_valid = i.ndev != nullptr && i.w != 0 && i.h != 0;
    g_need_reset = true;
    if (C().enabled)
    {
        char line[360];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] arm: neural %ux%u fmt=%u MV=%ux%u depth=%ux%u inv=%d scale=%.3f,%.3f XeSSFG=1 mult=%d",
                 i.w, i.h, (unsigned)i.fmt, i.mvec_w, i.mvec_h, i.depth_w, i.depth_h,
                 i.depth_inverted ? 1 : 0, (double)i.mvec_scale_x, (double)i.mvec_scale_y, C().multiplier);
        mgpu::diag::info(line);
    }
}

bool on()
{
    return C().enabled && g_swap_ready;
}

bool record(ID3D12GraphicsCommandList *cl, ID3D12Resource *mvec,
            ID3D12Resource *depth, float mv_el, uint64_t game_frame,
            uint64_t src_qpc_submit)
{
    if (!C().enabled || cl == nullptr || mvec == nullptr || depth == nullptr) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_swap_ready || g_dev == nullptr || !g_arm_valid) return false;
    if (!ensure_pipeline_locked(g_dev)) return false;
    if (!ensure_proxies_locked(g_dev, mvec, depth)) return false;

    const unsigned slot_i = g_rec_seq++ % kSlots;
    proxy_slot &s = g_slots[slot_i];
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();

    // MV copy (GPU1-local source, NPSR -> COPY_SOURCE -> back).
    barrier(cl, mvec, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, s.mvec, s.mvec_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(s.mvec, mvec);
    barrier(cl, s.mvec, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.mvec_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barrier(cl, mvec, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // Depth SRV at this slot's descriptor, then resample to MV resolution.
    DXGI_FORMAT srv_fmt = dd.Format;
    if (srv_fmt == DXGI_FORMAT_R32_TYPELESS) srv_fmt = DXGI_FORMAT_R32_FLOAT;
    else if (srv_fmt == DXGI_FORMAT_R16_TYPELESS) srv_fmt = DXGI_FORMAT_R16_FLOAT;
    else if (srv_fmt == DXGI_FORMAT_D32_FLOAT) srv_fmt = DXGI_FORMAT_R32_FLOAT;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE srv = g_heap->GetCPUDescriptorHandleForHeapStart();
    srv.ptr += (size_t)(slot_i * 2) * g_inc;
    g_dev->CreateShaderResourceView(depth, &sd, srv);

    barrier(cl, s.depth, s.depth_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    make_depth_uav(g_dev, (int)slot_i);   // flow MV resample shares descriptor slot_i*2+1
    cl->SetDescriptorHeaps(1, &g_heap);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += (size_t)(slot_i * 2) * g_inc;
    cl->SetComputeRootDescriptorTable(0, gpu);
    UINT dims[4] = { g_proxy_mw, g_proxy_mh, (UINT)dd.Width, (UINT)dd.Height };
    cl->SetComputeRoot32BitConstants(1, 4, dims, 0);
    cl->Dispatch((g_proxy_mw + 7u) / 8u, (g_proxy_mh + 7u) / 8u, 1);
    barrier(cl, s.depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    s.frame = game_frame;
    s.flow = false;
    s.mv_el = mv_el != 0.0f && std::isfinite(mv_el) ? mv_el : 1.0f;
    s.qpc_ms = now_ms();
    double src_ms = s.qpc_ms;
    if (src_qpc_submit != 0)
    {
        LARGE_INTEGER fq{};
        if (QueryPerformanceFrequency(&fq) && fq.QuadPart > 0)
            src_ms = (double)src_qpc_submit * 1000.0 / (double)fq.QuadPart;
    }
    s.src_ms = src_ms;
    note_source_arrival_locked(src_ms, game_frame);
    s.valid = true;
    g_pending_slot = (int)slot_i;
    g_have_pending = true;
    g_pending_frame = game_frame;
    g_pending_mv_el = s.mv_el;
    g_pending_ms = s.qpc_ms;
    static bool said = false;
    if (!said)
    {
        said = true;
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] first proxy capture frame=%llu MV %ux%u fmt=%u depth %ux%u fmt=%u -> %ux%u",
                 (unsigned long long)game_frame, (unsigned)g_proxy_mw, (unsigned)g_proxy_mh, (unsigned)g_proxy_mvfmt,
                 (unsigned)dd.Width, (unsigned)dd.Height, (unsigned)dd.Format, g_proxy_mw, g_proxy_mh);
        mgpu::diag::info(line);
    }
    return true;
}

bool record_flow(ID3D12GraphicsCommandList *cl, ID3D12Resource *flow,
                 ID3D12Resource *depth, uint64_t game_frame,
                 uint64_t src_qpc_submit)
{
    if (!C().enabled || cl == nullptr || flow == nullptr || depth == nullptr) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_swap_ready || g_dev == nullptr || !g_arm_valid) return false;
    if (!ensure_pipeline_locked(g_dev)) return false;
    if (!ensure_flow_proxies_locked(g_dev, flow, depth)) return false;

    const unsigned slot_i = g_rec_seq++ % kSlots;
    proxy_slot &s = g_slots[slot_i];
    const D3D12_RESOURCE_DESC fd = flow->GetDesc();
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();

    // Resample the validated PairFlow field (full-output pixels) into the
    // existing armed-size proxy MV. Descriptor slot_i*2 is the SRV, slot_i*2+1
    // is reused as this dispatch's UAV (depth UAV is recreated later).
    D3D12_SHADER_RESOURCE_VIEW_DESC msd{};
    msd.Format = fd.Format;
    msd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    msd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    msd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE msrv = g_heap->GetCPUDescriptorHandleForHeapStart();
    msrv.ptr += (size_t)(slot_i * 2) * g_inc;
    g_dev->CreateShaderResourceView(flow, &msd, msrv);

    make_proxy_mvec_uav(g_dev, (int)slot_i);
    barrier(cl, s.mvec, s.mvec_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetDescriptorHeaps(1, &g_heap);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_mv_pso);
    D3D12_GPU_DESCRIPTOR_HANDLE mgpu = g_heap->GetGPUDescriptorHandleForHeapStart();
    mgpu.ptr += (size_t)(slot_i * 2) * g_inc;
    cl->SetComputeRootDescriptorTable(0, mgpu);
    UINT mdims[4] = { g_proxy_mw, g_proxy_mh, (UINT)fd.Width, (UINT)fd.Height };
    cl->SetComputeRoot32BitConstants(1, 4, mdims, 0);
    cl->Dispatch((g_proxy_mw + 7u) / 8u, (g_proxy_mh + 7u) / 8u, 1);
    barrier(cl, s.mvec, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.mvec_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // Depth SRV + depth resample (same path as record()).
    DXGI_FORMAT srv_fmt = dd.Format;
    if (srv_fmt == DXGI_FORMAT_R32_TYPELESS) srv_fmt = DXGI_FORMAT_R32_FLOAT;
    else if (srv_fmt == DXGI_FORMAT_R16_TYPELESS) srv_fmt = DXGI_FORMAT_R16_FLOAT;
    else if (srv_fmt == DXGI_FORMAT_D32_FLOAT) srv_fmt = DXGI_FORMAT_R32_FLOAT;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE srv = g_heap->GetCPUDescriptorHandleForHeapStart();
    srv.ptr += (size_t)(slot_i * 2) * g_inc;
    g_dev->CreateShaderResourceView(depth, &sd, srv);

    make_depth_uav(g_dev, (int)slot_i);
    barrier(cl, s.depth, s.depth_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetDescriptorHeaps(1, &g_heap);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += (size_t)(slot_i * 2) * g_inc;
    cl->SetComputeRootDescriptorTable(0, gpu);
    UINT dims[4] = { g_proxy_mw, g_proxy_mh, (UINT)dd.Width, (UINT)dd.Height };
    cl->SetComputeRoot32BitConstants(1, 4, dims, 0);
    cl->Dispatch((g_proxy_mw + 7u) / 8u, (g_proxy_mh + 7u) / 8u, 1);
    barrier(cl, s.depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    s.frame = game_frame;
    s.flow = true;
    s.mv_el = 1.0f;
    s.qpc_ms = now_ms();
    double src_ms = s.qpc_ms;
    if (src_qpc_submit != 0)
    {
        LARGE_INTEGER fq{};
        if (QueryPerformanceFrequency(&fq) && fq.QuadPart > 0)
            src_ms = (double)src_qpc_submit * 1000.0 / (double)fq.QuadPart;
    }
    s.src_ms = src_ms;
    note_source_arrival_locked(src_ms, game_frame);
    s.valid = true;
    g_pending_slot = (int)slot_i;
    g_have_pending = true;
    g_pending_frame = game_frame;
    g_pending_mv_el = 1.0f;
    g_pending_ms = s.qpc_ms;
    static bool said_flow = false;
    if (!said_flow)
    {
        said_flow = true;
        char line[360];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] first PairFlow capture frame=%llu flow %ux%u RG16F -> proxy MV %ux%u, scale=1 (game MV bypassed)",
                 (unsigned long long)game_frame, (unsigned)fd.Width, (unsigned)fd.Height,
                 (unsigned)g_proxy_mw, (unsigned)g_proxy_mh);
        mgpu::diag::info(line);
    }
    return true;
}

bool tag_frame(ID3D12GraphicsCommandList *cl)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_cur_present = 0;
    if (!g_swap_ready || g_h == nullptr || cl == nullptr || !g_have_pending || g_pending_slot < 0)
        return false;
    proxy_slot &s = g_slots[g_pending_slot];
    if (!s.valid || s.mvec == nullptr || s.depth == nullptr) return false;

    const uint32_t pid = ++g_present_seq;
    if (pid == 0) { g_present_seq = 1; }
    const uint32_t use_pid = g_present_seq;
    if (p_xell_marker != nullptr) p_xell_marker(g_xell, use_pid, XELL_SIMULATION_START);
    if (p_xell_marker != nullptr) p_xell_marker(g_xell, use_pid, XELL_SIMULATION_END);
    if (p_xell_marker != nullptr) p_xell_marker(g_xell, use_pid, XELL_RENDERSUBMIT_START);

    xefg_swapchain_result_t r = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    xefg_swapchain_d3d12_resource_data_t rdata{};
    rdata.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    rdata.resourceBase = { 0, 0 };
    rdata.resourceSize = { g_proxy_mw, g_proxy_mh };
    rdata.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    rdata.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
    rdata.pResource = s.mvec;
    r = p_tag_resource(g_h, cl, use_pid, &rdata);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        if (++g_tag_fail == 1ull || (g_tag_fail % 120ull) == 0ull)
        {
            char line[256]; snprintf(line, sizeof line, "[MGPU][XESS] TagFrameResource(MV) failed result=%d (x%llu)", (int)r, g_tag_fail);
            mgpu::diag::warn(line);
        }
        return false;
    }
    rdata.type = XEFG_SWAPCHAIN_RES_DEPTH;
    rdata.pResource = s.depth;
    r = p_tag_resource(g_h, cl, use_pid, &rdata);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        if (++g_tag_fail == 1ull || (g_tag_fail % 120ull) == 0ull)
        {
            char line[256]; snprintf(line, sizeof line, "[MGPU][XESS] TagFrameResource(depth) failed result=%d (x%llu)", (int)r, g_tag_fail);
            mgpu::diag::warn(line);
        }
        return false;
    }

    xefg_swapchain_frame_constant_data_t cd{};
    const float ident[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    memcpy(cd.viewMatrix, ident, sizeof ident);
    const float aspect = g_arm.h != 0u ? (float)g_arm.w / (float)g_arm.h : 16.0f / 9.0f;
    const float hrad = C().fov * 3.14159265f / 180.0f;
    const float vfov = 2.0f * atanf(tanf(hrad * 0.5f) / aspect);
    const float ys = 1.0f / tanf(vfov * 0.5f), xs = ys / aspect;
    const float n = C().near_z, fa = C().far_z;
    const bool inv = C().depth_inverted;
    const float A = inv ? n / (n - fa) : fa / (fa - n);
    const float B = inv ? -fa * n / (n - fa) : -n * fa / (fa - n);
    const float pm[16] = { xs,0,0,0, 0,ys,0,0, 0,0,A,1, 0,0,B,0 };
    memcpy(cd.projectionMatrix, pm, sizeof pm);
    cd.jitterOffsetX = cd.jitterOffsetY = 0.0f;
    const float sign = C().invert_mv ? -1.0f : 1.0f;
    if (s.flow)
    {
        // PairFlow is already current->previous in full output pixels over the
        // actual real-frame pair; no game-MV unit, sign or elapsed scaling.
        cd.motionVectorScaleX = 1.0f;
        cd.motionVectorScaleY = 1.0f;
    }
    else
    {
        cd.motionVectorScaleX = sign * g_arm.mvec_scale_x * g_pending_mv_el / (C().mv_pixels ? 1.0f : (float)g_proxy_mw);
        cd.motionVectorScaleY = sign * g_arm.mvec_scale_y * g_pending_mv_el / (C().mv_pixels ? 1.0f : (float)g_proxy_mh);
    }
    cd.resetHistory = g_need_reset ? 1u : 0u;
    cd.frameRenderTime = (float)source_render_ms_locked();

    r = p_tag_constants(g_h, use_pid, &cd);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        if (++g_tag_fail == 1ull || (g_tag_fail % 120ull) == 0ull)
        {
            char line[256]; snprintf(line, sizeof line, "[MGPU][XESS] TagFrameConstants failed result=%d (x%llu)", (int)r, g_tag_fail);
            mgpu::diag::warn(line);
        }
        return false;
    }

    // Auto source-FPS cap: queue the fed source frame here; after_present()
    // commits it only when XeSS reports multiplier frames actually presented
    // (matches 2RadeonNR ffx_core_reuse.cpp:9069-9094).
    g_obs_valid = false;
    if (mgpu::t119::frame_cap_auto() && C().multiplier >= 2)
    {
        g_obs_valid = true;
        g_obs_frame = g_pending_frame;
        g_obs_src_ms = s.src_ms > 0.0 ? s.src_ms : g_pending_ms;
        const double ac_period_ms = std::clamp(source_render_ms_locked(), 2.0, 100.0);
        g_obs_src_fps = 1000.0 / ac_period_ms;
        g_obs_reset = cd.resetHistory != 0u;
    }

    g_cur_present = use_pid;
    g_last_present_id = use_pid;
    ++g_tagged;
    g_have_pending = false;
    s.valid = false;
    g_need_reset = false;
    if (g_tagged == 1ull || (g_tagged % 300ull) == 0ull)
    {
        char line[360];
        snprintf(line, sizeof line,
                 "[MGPU][XESS] tagged real frame #%llu (presentId=%u, gameFrame=%llu): mv=%.4f,%.4f src=%s reset=%u dt=%.1fms autoCap=%dFPS",
                 (unsigned long long)g_tagged, use_pid, (unsigned long long)g_pending_frame,
                 (double)cd.motionVectorScaleX, (double)cd.motionVectorScaleY, s.flow ? "flow" : "game",
                 (unsigned)cd.resetHistory, (double)cd.frameRenderTime, mgpu::t119::auto_frame_cap());
        mgpu::diag::info(line);
    }
    return true;
}

void before_present()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_present_enter_ms = now_ms();
    if (!g_swap_ready || g_h == nullptr) return;
    const bool have_tag = g_cur_present != 0u;
    const bool on = have_tag || (g_enabled_state && g_last_present_id != 0u);
    const uint32_t pid = have_tag ? g_cur_present : g_last_present_id;
    if (on != g_enabled_state)
    {
        p_set_enabled(g_h, on ? 1u : 0u);
        g_enabled_state = on;
        if (!on) g_last_frames_per_present.store(1u, std::memory_order_relaxed);
        char line[160];
        snprintf(line, sizeof line, "[MGPU][XESS] interpolation %s", on ? "ENABLED" : "PAUSED (real frames only)");
        mgpu::diag::info(line);
    }
    if (on)
    {
        p_set_present_id(g_h, pid);
        if (p_xell_marker != nullptr)
        {
            p_xell_marker(g_xell, pid, XELL_RENDERSUBMIT_END);
            p_xell_marker(g_xell, pid, XELL_PRESENT_START);
            p_xell_marker(g_xell, pid, XELL_INPUT_SAMPLE);
        }
    }
}

void after_present(HRESULT present_hr)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_swap_ready || g_h == nullptr) return;
    if (g_cur_present != 0u)
    {
        ++g_presented;
        if (p_xell_marker != nullptr) p_xell_marker(g_xell, g_cur_present, XELL_PRESENT_END);
        xefg_swapchain_present_status_t st{};
        const xefg_swapchain_result_t sr = p_get_last_status(g_h, &st);
        // 2RadeonNR ffx_core_reuse.cpp:9074-9094: feed the auto limiter ONLY
        // for a successfully presented real frame with every interpolated frame
        // actually emitted. Failed/partial presents are not source drops.
        if (g_obs_valid && sr == XEFG_SWAPCHAIN_RESULT_SUCCESS &&
            st.frameGenResult == XEFG_SWAPCHAIN_RESULT_SUCCESS &&
            SUCCEEDED(present_hr) && st.framesPresented == (uint32_t)C().multiplier)
        {
            const double ac_target = g_auto_cap.observe(g_obs_frame, g_obs_src_ms, g_obs_src_fps,
                                                         g_obs_reset, now_ms() / 1000.0);
            const int ac_i = (int)std::lround(ac_target);
            if (ac_i != mgpu::t119::auto_frame_cap())
            {
                mgpu::t119::set_auto_frame_cap(ac_i);
                char line[320];
                snprintf(line, sizeof line,
                         "[MGPU][XESS] AUTO-CAP target=%dFPS (src=%.1ffps frame=%llu srcGap=%.1fms drops=%u probes=%u)",
                         ac_i, g_obs_src_fps, (unsigned long long)g_obs_frame,
                         g_auto_cap.last_gap_ms, g_auto_cap.drops, g_auto_cap.probes);
                mgpu::diag::info(line);
            }
        }
        g_obs_valid = false;
        // Only report extra frames when XeSS says interpolation succeeded.
        if (sr == XEFG_SWAPCHAIN_RESULT_SUCCESS && st.frameGenResult == XEFG_SWAPCHAIN_RESULT_SUCCESS &&
            SUCCEEDED(present_hr) && st.framesPresented > 0u)
            g_last_frames_per_present.store(std::min<uint32_t>(st.framesPresented, 4u), std::memory_order_relaxed);
        else
            g_last_frames_per_present.store(1u, std::memory_order_relaxed);
        const double present_ms = g_present_enter_ms > 0.0 ? now_ms() - g_present_enter_ms : 0.0;
        g_present_cpu_sum_ms += present_ms;
        if (present_ms > g_present_cpu_max_ms) g_present_cpu_max_ms = present_ms;
        ++g_present_cpu_n;
        if ((g_presented == 1ull || (g_presented % 300ull) == 0ull || (sr == XEFG_SWAPCHAIN_RESULT_SUCCESS && st.frameGenResult != XEFG_SWAPCHAIN_RESULT_SUCCESS)))
        {
            const double p_avg = g_present_cpu_n ? g_present_cpu_sum_ms / (double)g_present_cpu_n : 0.0;
            char line[460];
            snprintf(line, sizeof line,
                     "[MGPU][XESS] present #%llu hr=0x%08X status=%d framesPresented=%u enabled=%u genResult=%d presentCpu avg=%.2fms max=%.2fms n=%llu",
                     (unsigned long long)g_presented, (unsigned)present_hr, (int)sr,
                     st.framesPresented, st.isFrameGenEnabled, (int)st.frameGenResult,
                     p_avg, g_present_cpu_max_ms, (unsigned long long)g_present_cpu_n);
            g_present_cpu_sum_ms = g_present_cpu_max_ms = 0.0; g_present_cpu_n = 0;
            if (sr == XEFG_SWAPCHAIN_RESULT_SUCCESS && st.frameGenResult == XEFG_SWAPCHAIN_RESULT_SUCCESS)
                mgpu::diag::info(line);
            else
                mgpu::diag::warn(line);
        }
        g_cur_present = 0;
    }
    else
        g_last_frames_per_present.store(1u, std::memory_order_relaxed);
}

void notify_resize()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_need_reset = true;
    g_cur_present = 0;
    g_obs_valid = false;
    g_have_pending = false;
    g_last_frames_per_present.store(1u, std::memory_order_relaxed);
}

void reset_auto_cap()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_auto_cap.reset();
    g_obs_valid = false;
    mgpu::t119::set_auto_frame_cap(0);
    mgpu::diag::info("[MGPU][XESS] AUTO-CAP reset (neural stage changed)");
}

void shutdown()
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_h != nullptr)
    {
        if (g_enabled_state) p_set_enabled(g_h, 0);
        const xefg_swapchain_result_t r = p_destroy(g_h);
        char line[160]; snprintf(line, sizeof line, "[MGPU][XESS] xefgSwapChainDestroy result=%d", (int)r);
        mgpu::diag::info(line);
        g_h = nullptr;
    }
    if (g_xell != nullptr && p_xell_destroy != nullptr)
    {
        (void)p_xell_destroy(g_xell);
        g_xell = nullptr;
    }
    release_proxies_locked();
    rel(reinterpret_cast<IUnknown *&>(g_pso));
    rel(reinterpret_cast<IUnknown *&>(g_mv_pso));
    rel(reinterpret_cast<IUnknown *&>(g_rs));
    rel(reinterpret_cast<IUnknown *&>(g_heap));
    g_inc = 0;
    g_pipe_ok = false;
    g_swap_ready = false;
    g_enabled_state = false;
    g_need_reset = true;
    g_present_seq = 0;
    g_cur_present = 0;
    g_have_pending = false;
    g_pending_slot = -1;
    g_dev = nullptr;
    g_arm_valid = false;
    g_last_frames_per_present.store(1u, std::memory_order_relaxed);
}

}   // namespace mgpu::xess
