#include "fg_pair_flow.hpp"
#include "nvof/nvof_min.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <windows.h>

#include "diag.hpp"

// Original, independent block matcher. This is not NVIDIA Optical Flow SDK code
// and does not contain or adapt third-party optical-flow shader source.
namespace mgpu::fgpair
{
namespace
{
constexpr unsigned SLOTS = 4u;
constexpr unsigned DOWN_STRIDE = 4u;
constexpr unsigned FLOW_STRIDE = 3u;
constexpr unsigned EXPAND_STRIDE = 4u;
constexpr unsigned DOWN_BASE = 0u;
constexpr unsigned MATCH_BASE = SLOTS * DOWN_STRIDE;
constexpr unsigned EXPAND_BASE = MATCH_BASE + SLOTS * 2u * FLOW_STRIDE;
constexpr unsigned DESCRIPTORS = EXPAND_BASE + SLOTS * 2u * EXPAND_STRIDE;
constexpr unsigned OFA_BASE = DESCRIPTORS;
constexpr unsigned OFA_CUR = OFA_BASE;        // 3 contiguous SRV slots (t0..t2)
constexpr unsigned OFA_OUT = OFA_BASE + 3u;   // 3 contiguous SRV slots (t0..t2)
constexpr unsigned OFA_IN0 = OFA_BASE + 6u;   // UAV u0
constexpr unsigned OFA_IN1 = OFA_BASE + 7u;   // UAV u0
constexpr unsigned TOTAL_DESCRIPTORS = DESCRIPTORS + 8u;

ID3D12Device *g_dev = nullptr;
ID3D12RootSignature *g_rs = nullptr;
ID3D12PipelineState *g_down_pso = nullptr, *g_match_pso = nullptr, *g_expand_pso = nullptr;
ID3D12PipelineState *g_ofa_input_pso = nullptr, *g_ofa_expand_pso = nullptr;
ID3D12DescriptorHeap *g_heap = nullptr;
ID3D12Resource *g_luma[2] = {};
ID3D12Resource *g_low[2] = {};
ID3D12Resource *g_full[SLOTS] = {};
UINT g_inc = 0;
unsigned g_w = 0, g_h = 0, g_lw = 0, g_lh = 0, g_bw = 0, g_bh = 0;
DXGI_FORMAT g_fmt = DXGI_FORMAT_UNKNOWN;
bool g_active = false, g_have_previous = false;
bool g_low_srv[2] = {}, g_full_srv[SLOTS] = {};
unsigned g_parity = 0;
unsigned long long g_pairs = 0, g_fallbacks = 0;

// NVIDIA OFA backend (D3D12 hardware optical flow), one-frame-lagged launch:
// frame N records its luma conversion. At the top of frame N+1 the pair
// (N -> N-1) is submitted to OFA and the main GPU1 queue waits its output
// fence, so frame N+1's DLSSG evaluate consumes the N -> N-1 field. The
// pending pair's reference buffer is overwritten only after that wait.
ID3D12CommandQueue *g_queue = nullptr;
HMODULE g_nvof_dll = nullptr;
NV_OF_D3D12_API_FUNCTION_LIST g_nvof = {};
NvOFHandle g_nvof_h = nullptr;
ID3D12Resource *g_ofa_in[2] = {};
ID3D12Resource *g_ofa_out = nullptr;
NvOFGPUBufferHandle g_ofa_in_h[2] = {};
NvOFGPUBufferHandle g_ofa_out_h = nullptr;
ID3D12Fence *g_ofa_in_fence = nullptr, *g_ofa_out_fence = nullptr, *g_ofa_reg_fence = nullptr;
unsigned long long g_ofa_in_val = 0, g_ofa_out_val = 0;
unsigned g_ofa_filled = 0, g_ofa_last_buf = 0, g_ofa_parity = 0;
bool g_ofa_active = false, g_ofa_have_flow = false;
unsigned long long g_ofa_pairs = 0, g_ofa_errors = 0;

const char kHLSL[] = R"HLSL(
Texture2D<float4> gColor : register(t0);
Texture2D<float2> gMotion : register(t0);
Texture2D<float> gCur : register(t0);
Texture2D<float> gPrev : register(t1);
Texture2D<float2> gRealMV : register(t2);
RWTexture2D<float> gLuma : register(u0);
RWTexture2D<float2> gFlow : register(u0);
SamplerState gLinear : register(s0);

cbuffer C : register(b0)
{
    uint2 gSrcDim;
    uint2 gDstDim;
    uint gValid;
    float gSpan;
    uint2 gPadU;
    float2 gMotionScale;
    float2 gPad2;
    float2 gRealScale;
    float2 gPad3;
};

[numthreads(8, 8, 1)]
void CSDown(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gDstDim.x || id.y >= gDstDim.y) return;
    float2 uv = (float2(id.xy) + 0.5f) / float2(gDstDim);
    float2 px = 0.35f / float2(gSrcDim);
    float3 c = gColor.SampleLevel(gLinear, uv + float2(-px.x, -px.y), 0.0f).rgb;
    c += gColor.SampleLevel(gLinear, uv + float2(px.x, -px.y), 0.0f).rgb;
    c += gColor.SampleLevel(gLinear, uv + float2(-px.x, px.y), 0.0f).rgb;
    c += gColor.SampleLevel(gLinear, uv + float2(px.x, px.y), 0.0f).rgb;
    c *= 0.25f;
    gLuma[id.xy] = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float SampleCur(float2 p)
{
    float2 uv = (p + 0.5f) / float2(gSrcDim);
    return gCur.SampleLevel(gLinear, uv, 0.0f);
}
float SamplePrev(float2 p)
{
    float2 uv = (p + 0.5f) / float2(gSrcDim);
    return gPrev.SampleLevel(gLinear, uv, 0.0f);
}

// FidelityFX-style 8x8 block matching with a coarse-to-fine sampled pyramid.
float BlockCost8(float2 p0, float footprintStep, float2 d)
{
    float sum = 0.0f;
    [loop]
    for (int y = 0; y < 8; ++y)
    {
        [loop]
        for (int x = 0; x < 8; ++x)
        {
            float2 p = p0 + (float2(x, y) + 0.5f) * footprintStep - 0.5f;
            sum += abs(SampleCur(p) - SamplePrev(p + d));
        }
    }
    return sum * (1.0f / 64.0f);
}

// 4x4 subset of the same 8x8 footprint, used only for the wide coarse search.
// Covers the same area at 1/4 the sample cost so the search range can be much
// wider without making the 4K block pass heavier.
float BlockCost4(float2 p0, float footprintStep, float2 d)
{
    float sum = 0.0f;
    [loop]
    for (int y = 0; y < 4; ++y)
    {
        [loop]
        for (int x = 0; x < 4; ++x)
        {
            float2 p = p0 + (float2(x, y) * 2.0f + 1.0f) * footprintStep - 0.5f;
            sum += abs(SampleCur(p) - SamplePrev(p + d));
        }
    }
    return sum * (1.0f / 16.0f);
}

float2 Search3x3(float2 p0, float footprintStep, float2 centre, float dispStep, out float best)
{
    best = 1.0e9f;
    float2 bd = centre;
    [loop]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [loop]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float2 d = centre + float2(ox, oy) * dispStep;
            float cost = BlockCost8(p0, footprintStep, d);
            if (cost < best) { best = cost; bd = d; }
        }
    }
    return bd;
}

float2 Search3x3_4(float2 p0, float footprintStep, float2 centre, float dispStep, out float best)
{
    best = 1.0e9f;
    float2 bd = centre;
    [loop]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [loop]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float2 d = centre + float2(ox, oy) * dispStep;
            float cost = BlockCost4(p0, footprintStep, d);
            if (cost < best) { best = cost; bd = d; }
        }
    }
    return bd;
}

float Subpixel(float minus, float centre, float plus)
{
    float den = minus + plus - 2.0f * centre;
    return abs(den) > 1.0e-6f ? clamp(0.5f * (minus - plus) / den, -0.5f, 0.5f) : 0.0f;
}

[numthreads(8, 8, 1)]
void CSMatch(uint3 id : SV_DispatchThreadID)
{
    // One thread = one 8x8 block of the luma pyramid base (FFX OF block grid).
    if (id.x >= gDstDim.x || id.y >= gDstDim.y) return;
    float2 p0 = float2(id.xy * 8u);
    float2 result = float2(0.0f, 0.0f);
    if (gValid != 0)
    {
        const float span = max(gSpan, 1.0f);
        // Cost of not moving at all. Static scenes / flat sky / repeated
        // windows can make a shifted candidate marginally beat zero on NR
        // noise alone; requiring a real improvement over staying still keeps
        // optical flow quiet on still pixels and stops false large matches
        // (which XeSS turns into static flicker and grey shake patches).
        const float c0 = BlockCost8(p0, 1.0f, float2(0.0f, 0.0f));
        float2 d = float2(0.0f, 0.0f);
        float best = 1.0e9f;
        // Coarse: 4 rounds over the sampled 64x64 footprint. Four 3x3 rounds
        // at 16*span reach +/-64*span luma pixels (+/-128 output pixels at 4K
        // for span 1), covering fast camera swings that previously fell out of
        // range and collapsed the whole field to zero.
        [loop]
        for (int i = 0; i < 4; ++i)
            d = Search3x3_4(p0, 8.0f, d, 16.0f * span, best);
        // Medium levels refine the candidate around the coarse vector.
        [loop]
        for (int j = 0; j < 2; ++j)
            d = Search3x3(p0, 4.0f, d, 4.0f * span, best);
        d = Search3x3(p0, 2.0f, d, 2.0f, best);
        // Full-resolution local refinement.
        [loop]
        for (int k = 0; k < 2; ++k)
            d = Search3x3(p0, 1.0f, d, 1.0f, best);

        // Keep the best coarse-to-fine candidate even when the residual is high
        // (motion blur / fast pan / occlusion). The old hard zero below 0.10
        // zeroed most of the frame during a big shake, which made XeSS receive
        // a static field while the image moved. Only the sub-pixel refinement
        // remains confidence-gated; the final 1.5 px dead-zone in CSExpand
        // removes static block-matching noise.
        result = d;
        // Zero-motion preference: a block only moves when the match is
        // clearly better than staying put (and its zero-motion residual is
        // not already flat/noiseless). Flat regions return zero here and are
        // filled from moving neighbours in CSExpand instead of aliasing.
        if (c0 <= 0.05f || best >= c0 * 0.72f) result = float2(0.0f, 0.0f);
        if (best <= 0.10f && length(result) > 0.0f)
        {
            float xm = BlockCost8(p0, 1.0f, d + float2(-1.0f, 0.0f));
            float xp = BlockCost8(p0, 1.0f, d + float2( 1.0f, 0.0f));
            float ym = BlockCost8(p0, 1.0f, d + float2(0.0f, -1.0f));
            float yp = BlockCost8(p0, 1.0f, d + float2(0.0f,  1.0f));
            float2 fine = float2(Subpixel(xm, best, xp), Subpixel(ym, best, yp));
            result = d + fine;
        }
    }
    gFlow[id.xy] = result;
}
float2 Median9(float2 v[9])
{
    float a[9];
    [loop] for (int ix = 0; ix < 9; ++ix) a[ix] = v[ix].x;
    [loop] for (int iy = 1; iy < 9; ++iy)
    {
        float key = a[iy]; int jy = iy - 1;
        [loop] while (jy >= 0 && a[jy] > key) { a[jy + 1] = a[jy]; --jy; }
        a[jy + 1] = key;
    }
    float mx = a[4];
    [loop] for (int iz = 0; iz < 9; ++iz) a[iz] = v[iz].y;
    [loop] for (int iw = 1; iw < 9; ++iw)
    {
        float key = a[iw]; int jw = iw - 1;
        [loop] while (jw >= 0 && a[jw] > key) { a[jw + 1] = a[jw]; --jw; }
        a[jw + 1] = key;
    }
    return float2(mx, a[4]);
}

[numthreads(8, 8, 1)]
void CSExpand(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gDstDim.x || id.y >= gDstDim.y) return;
    float2 uv = (float2(id.xy) + 0.5f) / float2(gDstDim);
    float2 raw = gMotion.SampleLevel(gLinear, uv, 0.0f);
    float2 flow = raw * gMotionScale;
    float2 result = flow;
    // Real MV is the primary field. If this frame supplied a real MV texture,
    // use it outright, including legitimate zero vectors: zero must stay zero,
    // otherwise static frames get filled with block-flow noise and DLSSG
    // generated frames alternate against the still real frames as static
    // flicker. Optical flow is only used when the game supplied no real MV
    // frame at all (or a non-finite/insane vector at an individual pixel).
    const bool have_real = (abs(gRealScale.x) + abs(gRealScale.y)) > 0.0f;
    if (have_real)
    {
        const float2 rmv = gRealMV.SampleLevel(gLinear, uv, 0.0f) * gRealScale;
        const bool finite = isfinite(rmv.x) && isfinite(rmv.y);
        const bool sane = finite && abs(rmv.x) <= (float)gDstDim.x && abs(rmv.y) <= (float)gDstDim.y;
        if (sane) result = rmv;
    }
    else
    {
        // Pure block-flow path. Post-process the block grid in this pass:
        //  1) component-wise median over the 3x3 block neighbourhood removes
        //     isolated false matches (static NR noise / repeated textures);
        //  2) blocks that matched zero in a uniformly textured or flat area
        //     (sky, walls, motion blur) inherit the coherent median motion of
        //     their neighbours when most of the neighbourhood is moving.
        // Without this XeSS saw a zero/hole field in the sky during a fast
        // camera swing and filled the uncovered region with grey.
        const float2 bs = 8.0f * gMotionScale;             // output px per block
        const int2 bc = int2(floor(float2(id.xy) / bs));
        const int2 bdim = int2(gSrcDim);
        float2 v[9];
        int moving = 0;
        int k = 0;
        [loop]
        for (int oy = -1; oy <= 1; ++oy)
        {
            [loop]
            for (int ox = -1; ox <= 1; ++ox)
            {
                int2 q = clamp(bc + int2(ox, oy), int2(0, 0), bdim - 1);
                float2 x = gMotion.Load(int3(q, 0));
                v[k++] = x;
                if (length(x) >= 1.25f) ++moving;
            }
        }
        float2 med = Median9(v);
        const float rl = length(raw);
        if (moving < 3)
        {
            // Sparse/no isolated vectors in a still neighbourhood are block
            // noise, not motion. Previously a 1-4 luma-pixel false match next
            // to still blocks slipped through and XeSS interpolated it into a
            // static flicker.
            raw = float2(0.0f, 0.0f);
        }
        else if (rl < 1.25f)
        {
            if (moving >= 4 && length(med) >= 1.25f) raw = med;
            else raw = float2(0.0f, 0.0f);
        }
        else if (length(raw - med) > 3.0f)
        {
            raw = med;
        }
        result = raw * gMotionScale;
        // Kill sub-2-output-pixel noise only in the pure-flow path; a real
        // MV path is never touched here (zero stays zero).
        if (dot(result, result) < 4.0f) result = float2(0.0f, 0.0f);
    }
    gFlow[id.xy] = result;
}

Texture2D<int2> gOfaFlow : register(t0);
RWTexture2D<float4> gOfaLuma : register(u0);

[numthreads(8, 8, 1)]
void CSOfaInput(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gDstDim.x || id.y >= gDstDim.y) return;
    float2 uv = (float2(id.xy) + 0.5f) / float2(gDstDim);
    float3 c = gColor.SampleLevel(gLinear, uv, 0.0f).rgb;
    float y = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    gOfaLuma[id.xy] = float4(y, y, y, 1.0f);
}

[numthreads(8, 8, 1)]
void CSOfaExpand(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gDstDim.x || id.y >= gDstDim.y) return;
    float2 flow = float2(0.0f, 0.0f);
    if (gValid != 0)
    {
        int2 q = gOfaFlow.Load(int3(id.xy, 0));
        flow = float2(q) * (1.0f / 32.0f);
    }
    gFlow[id.xy] = flow;
}
)HLSL";

template <typename T> void rel(T *&p)
{
    if (p != nullptr) { p->Release(); p = nullptr; }
}

void reset()
{
    g_active = false;
    g_ofa_active = false;
    g_ofa_have_flow = false;
    g_have_previous = false;
    g_parity = 0;
    g_pairs = g_fallbacks = 0;
    g_ofa_pairs = 0; g_ofa_errors = 0;
    g_ofa_filled = 0; g_ofa_last_buf = 0; g_ofa_parity = 0;
    g_ofa_in_val = g_ofa_out_val = 0;
    if (g_nvof_h != nullptr)
    {
        if (g_ofa_in_h[0] != nullptr && g_nvof.nvOFUnregisterResourceD3D12 != nullptr)
        { NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 u{}; u.hOFGpuBuffer = g_ofa_in_h[0]; g_nvof.nvOFUnregisterResourceD3D12(&u); }
        if (g_ofa_in_h[1] != nullptr && g_nvof.nvOFUnregisterResourceD3D12 != nullptr)
        { NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 u{}; u.hOFGpuBuffer = g_ofa_in_h[1]; g_nvof.nvOFUnregisterResourceD3D12(&u); }
        if (g_ofa_out_h != nullptr && g_nvof.nvOFUnregisterResourceD3D12 != nullptr)
        { NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 u{}; u.hOFGpuBuffer = g_ofa_out_h; g_nvof.nvOFUnregisterResourceD3D12(&u); }
        if (g_nvof.nvOFDestroy != nullptr) g_nvof.nvOFDestroy(g_nvof_h);
        g_nvof_h = nullptr;
    }
    g_ofa_in_h[0] = g_ofa_in_h[1] = nullptr;
    g_ofa_out_h = nullptr;
    rel(g_ofa_in[0]); rel(g_ofa_in[1]); rel(g_ofa_out);
    rel(g_ofa_in_fence); rel(g_ofa_out_fence); rel(g_ofa_reg_fence);
    std::memset(&g_nvof, 0, sizeof(g_nvof));
    if (g_nvof_dll != nullptr) { FreeLibrary(g_nvof_dll); g_nvof_dll = nullptr; }
    // g_queue is a borrowed queue supplied before arm(); reset() must keep it.
    std::fill(std::begin(g_low_srv), std::end(g_low_srv), false);
    std::fill(std::begin(g_full_srv), std::end(g_full_srv), false);
    for (auto &p : g_full) rel(p);
    for (auto &p : g_low) rel(p);
    for (auto &p : g_luma) rel(p);
    rel(g_heap);
    rel(g_ofa_expand_pso); rel(g_ofa_input_pso);
    rel(g_expand_pso); rel(g_match_pso); rel(g_down_pso);
    rel(g_rs);
    if (g_dev != nullptr) { g_dev->Release(); g_dev = nullptr; }
    g_inc = 0; g_w = g_h = g_lw = g_lh = g_bw = g_bh = 0;
    g_fmt = DXGI_FORMAT_UNKNOWN;
}

void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu(unsigned index)
{
    auto h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)index * g_inc;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE gpu(unsigned index)
{
    auto h = g_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += (UINT64)index * g_inc;
    return h;
}

void srv(ID3D12Resource *r, DXGI_FORMAT fmt, unsigned index)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(r, &d, cpu(index));
}

void uav(ID3D12Resource *r, DXGI_FORMAT fmt, unsigned index)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(r, nullptr, &d, cpu(index));
}

HRESULT texture(ID3D12Device *dev, unsigned w, unsigned h, DXGI_FORMAT fmt,
                D3D12_RESOURCE_STATES initial, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
        initial, nullptr, IID_PPV_ARGS(out));
}

typedef HRESULT (WINAPI *compile_fn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
    ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

HRESULT make_pso(compile_fn compile, const char *entry, ID3D12PipelineState **out)
{
    ID3DBlob *cs = nullptr, *err = nullptr;
    HRESULT hr = compile(kHLSL, sizeof(kHLSL) - 1u, "fg_pair_flow", nullptr, nullptr,
        entry, "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        char line[1000];
        std::snprintf(line, sizeof line, "[MGPU][FG][PairFlow] %s compile failed 0x%08X: %s",
            entry, (unsigned)hr, err != nullptr ? (const char *)err->GetBufferPointer() : "no shader blob");
        mgpu::diag::warn(line);
        rel(err); rel(cs);
        return FAILED(hr) ? hr : E_FAIL;
    }
    rel(err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.CS.pShaderBytecode = cs->GetBufferPointer();
    pd.CS.BytecodeLength = cs->GetBufferSize();
    hr = g_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(out));
    rel(cs);
    return hr;
}

bool ofa_texture(unsigned w, unsigned h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    return SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out)));
}

bool setup_ofa(unsigned w, unsigned h)
{
    if (g_queue == nullptr)
    {
        mgpu::diag::warn("[MGPU][FG][PairFlow] NVIDIA OFA requested but no GPU1 queue was supplied; using software block flow.");
        return false;
    }
    g_nvof_dll = LoadLibraryA("nvofapi64.dll");
    if (g_nvof_dll == nullptr)
    {
        mgpu::diag::warn("[MGPU][FG][PairFlow] nvofapi64.dll not loadable; using software block flow.");
        return false;
    }
    auto get_ver = (NV_OF_STATUS(NVOFAPI *)(uint32_t *))GetProcAddress(g_nvof_dll, "NvOFGetMaxSupportedApiVersion");
    auto create = (NV_OF_STATUS(NVOFAPI *)(uint32_t, NV_OF_D3D12_API_FUNCTION_LIST *))GetProcAddress(g_nvof_dll, "NvOFAPICreateInstanceD3D12");
    uint32_t ver = 0;
    NV_OF_STATUS st = NV_OF_ERR_GENERIC;
    if (get_ver != nullptr) st = get_ver(&ver);
    if (create == nullptr || ver < NV_OF_API_VERSION)
    {
        char l[220];
        std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] NVIDIA OFA unavailable: create=%p api=0x%X status=%d",
            (void *)create, ver, (int)st);
        mgpu::diag::warn(l);
        return false;
    }
    st = create(NV_OF_API_VERSION, &g_nvof);
    if (st != NV_OF_SUCCESS || g_nvof.nvCreateOpticalFlowD3D12 == nullptr)
    {
        char l[220];
        std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] NvOFAPICreateInstanceD3D12 failed status=%d", (int)st);
        mgpu::diag::warn(l);
        return false;
    }
    st = g_nvof.nvCreateOpticalFlowD3D12(g_dev, &g_nvof_h);
    if (st != NV_OF_SUCCESS || g_nvof_h == nullptr)
    {
        char l[220];
        std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] nvCreateOpticalFlowD3D12 failed status=%d", (int)st);
        mgpu::diag::warn(l);
        return false;
    }
    // Confirm the exact D3D12 formats we will create are accepted by this driver.
    bool in_ok = false, out_ok = false;
    for (int usage = 1; usage <= 2; ++usage)
    {
        uint32_t cnt = 0;
        if (g_nvof.nvOFGetSurfaceFormatCountD3D12(g_nvof_h, (NV_OF_BUFFER_USAGE)usage, NV_OF_MODE_OPTICALFLOW, &cnt) != NV_OF_SUCCESS ||
            cnt == 0 || cnt > 32u) continue;
        DXGI_FORMAT fmts[32] = {};
        if (g_nvof.nvOFGetSurfaceFormatD3D12(g_nvof_h, (NV_OF_BUFFER_USAGE)usage, NV_OF_MODE_OPTICALFLOW, fmts) != NV_OF_SUCCESS) continue;
        for (uint32_t i = 0; i < cnt; ++i)
        {
            if (usage == 1 && fmts[i] == DXGI_FORMAT_B8G8R8A8_UNORM) in_ok = true;
            if (usage == 2 && fmts[i] == DXGI_FORMAT_R16G16_SINT) out_ok = true;
        }
    }
    if (!in_ok || !out_ok)
    {
        char l[220];
        std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] NVIDIA OFA lacks required formats: input87=%d output38=%d", in_ok ? 1 : 0, out_ok ? 1 : 0);
        mgpu::diag::warn(l);
        return false;
    }
    NV_OF_INIT_PARAMS ip{};
    ip.width = w; ip.height = h;
    ip.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_1;
    ip.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_1;
    ip.mode = NV_OF_MODE_OPTICALFLOW;
    ip.perfLevel = NV_OF_PERF_LEVEL_FAST;
    ip.enableExternalHints = NV_OF_FALSE;
    ip.enableOutputCost = NV_OF_FALSE;
    ip.hPrivData = nullptr;
    ip.disparityRange = NV_OF_STEREO_DISPARITY_RANGE_UNDEFINED;
    ip.enableRoi = NV_OF_FALSE;
    ip.predDirection = NV_OF_PRED_DIRECTION_FORWARD;
    ip.enableGlobalFlow = NV_OF_FALSE;
    ip.inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
    st = g_nvof.nvOFInit(g_nvof_h, &ip);
    if (st != NV_OF_SUCCESS)
    {
        char err[128] = {}; uint32_t sz = sizeof err;
        if (g_nvof.nvOFGetLastError != nullptr) g_nvof.nvOFGetLastError(g_nvof_h, err, &sz);
        char l[360];
        std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] NVIDIA OFA nvOFInit %ux%u grid1 ABGR8 failed status=%d: %s", w, h, (int)st, err);
        mgpu::diag::warn(l);
        return false;
    }
    bool ok = ofa_texture(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &g_ofa_in[0]) &&
              ofa_texture(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &g_ofa_in[1]) &&
              ofa_texture(w, h, DXGI_FORMAT_R16G16_SINT, D3D12_RESOURCE_FLAG_NONE, &g_ofa_out);
    if (ok) ok = SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ofa_in_fence)));
    if (ok) ok = SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ofa_out_fence)));
    if (ok) ok = SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ofa_reg_fence)));
    if (ok)
    {
        auto reg = [&](ID3D12Resource *r, NvOFGPUBufferHandle *h) -> bool {
            NV_OF_REGISTER_RESOURCE_PARAMS_D3D12 rp{};
            rp.resource = r;
            rp.inputFencePoint.fence = g_ofa_reg_fence; rp.inputFencePoint.value = 0;
            rp.outputFencePoint.fence = g_ofa_reg_fence; rp.outputFencePoint.value = 1;
            rp.hOFGpuBuffer = h;
            return g_nvof.nvOFRegisterResourceD3D12(g_nvof_h, &rp) == NV_OF_SUCCESS;
        };
        ok = reg(g_ofa_in[0], &g_ofa_in_h[0]) && reg(g_ofa_in[1], &g_ofa_in_h[1]) && reg(g_ofa_out, &g_ofa_out_h);
    }
    if (!ok)
    {
        mgpu::diag::warn("[MGPU][FG][PairFlow] NVIDIA OFA resource/fence registration failed; using software block flow.");
        return false;
    }
    // OFA descriptor slots: null placeholders around the two real SRV tables.
    for (unsigned i = 0; i < 8u; ++i) srv(nullptr, DXGI_FORMAT_R16G16_FLOAT, OFA_BASE + i);
    uav(g_ofa_in[0], DXGI_FORMAT_B8G8R8A8_UNORM, OFA_IN0);
    uav(g_ofa_in[1], DXGI_FORMAT_B8G8R8A8_UNORM, OFA_IN1);
    srv(g_ofa_out, DXGI_FORMAT_R16G16_SINT, OFA_OUT);
    g_ofa_active = true;
    char l[360];
    std::snprintf(l, sizeof l,
        "[MGPU][FG][PairFlow] NVIDIA OFA ARMED on GPU1: API 5.0, %ux%u grid=1x1, input B8G8R8A8(87), output R16G16_SINT(38), perf=FAST, lag=1 pair.",
        w, h);
    mgpu::diag::info(l);
    return true;
}
}

bool arm(ID3D12Device *dev, bool enabled, unsigned w, unsigned h, DXGI_FORMAT fmt)
{
    reset();
    if (!enabled || dev == nullptr || w == 0 || h == 0 || fmt == DXGI_FORMAT_UNKNOWN) return false;
    g_dev = dev; g_dev->AddRef(); g_w = w; g_h = h; g_fmt = fmt;
    g_lw = (std::min)(1920u, w); g_lh = (std::max)(16u, (h * g_lw / w) & ~1u);
    g_bw = (g_lw + 7u) / 8u; g_bh = (g_lh + 7u) / 8u;

    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 3; ranges[0].BaseShaderRegister = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[2].Constants.ShaderRegister = 0; rp[2].Constants.Num32BitValues = 16;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ShaderRegister = 0; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rd{};
    rd.NumParameters = 3; rd.pParameters = rp;
    rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;

    ID3DBlob *sig = nullptr, *err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    rel(err);
    if (SUCCEEDED(hr)) hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rs));
    rel(sig);
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc != nullptr ? (compile_fn)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (SUCCEEDED(hr) && compile == nullptr) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = make_pso(compile, "CSDown", &g_down_pso);
    if (SUCCEEDED(hr)) hr = make_pso(compile, "CSMatch", &g_match_pso);
    if (SUCCEEDED(hr)) hr = make_pso(compile, "CSExpand", &g_expand_pso);
    if (SUCCEEDED(hr)) hr = make_pso(compile, "CSOfaInput", &g_ofa_input_pso);
    if (SUCCEEDED(hr)) hr = make_pso(compile, "CSOfaExpand", &g_ofa_expand_pso);

    // Luma starts readable so the first (zero-motion) pair never binds an SRV
    // still in UAV state. All later states are explicit in record().
    for (unsigned p = 0; p < 2 && SUCCEEDED(hr); ++p)
        hr = texture(dev, g_lw, g_lh, DXGI_FORMAT_R16_FLOAT,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &g_luma[p]);
    for (unsigned p = 0; p < 2 && SUCCEEDED(hr); ++p)
        hr = texture(dev, g_bw, g_bh, DXGI_FORMAT_R16G16_FLOAT,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &g_low[p]);
    for (unsigned s = 0; s < SLOTS && SUCCEEDED(hr); ++s)
        hr = texture(dev, w, h, DXGI_FORMAT_R16G16_FLOAT,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &g_full[s]);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = TOTAL_DESCRIPTORS;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    if (FAILED(hr))
    {
        char line[280];
        std::snprintf(line, sizeof line,
            "[MGPU][FG][PairFlow] setup failed 0x%08X; FG keeps the existing zero-vector path.", (unsigned)hr);
        mgpu::diag::warn(line);
        reset();
        return false;
    }
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    for (unsigned s = 0; s < SLOTS; ++s)
    {
        const unsigned db = DOWN_BASE + s * DOWN_STRIDE;
        // Colour is rebound for each set only at arm; set.real is immutable until drain.
        srv(nullptr, fmt, db + 1); // unused t1 placeholder
        uav(g_luma[0], DXGI_FORMAT_R16_FLOAT, db + 2);
        uav(g_luma[1], DXGI_FORMAT_R16_FLOAT, db + 3);
        for (unsigned p = 0; p < 2; ++p)
        {
            const unsigned mb = MATCH_BASE + (s * 2u + p) * FLOW_STRIDE;
            srv(g_luma[p], DXGI_FORMAT_R16_FLOAT, mb);
            srv(g_luma[1u - p], DXGI_FORMAT_R16_FLOAT, mb + 1);
            uav(g_low[p], DXGI_FORMAT_R16G16_FLOAT, mb + 2);
            const unsigned eb = EXPAND_BASE + (s * 2u + p) * EXPAND_STRIDE;
            srv(g_low[p], DXGI_FORMAT_R16G16_FLOAT, eb);
            srv(nullptr, DXGI_FORMAT_R16G16_FLOAT, eb + 1);
            srv(nullptr, DXGI_FORMAT_R16G16_FLOAT, eb + 2);   // real MV, rebound per record
            uav(g_full[s], DXGI_FORMAT_R16G16_FLOAT, eb + 3);
        }
    }
    // Rolled-back path: use the software FFX-style block flow. The OFA lag-1
    // fence wait was proven to serialize DLSSG and cost too much performance.
    (void)setup_ofa;
    g_active = true;
    char line[520];
    std::snprintf(line, sizeof line,
        "[MGPU][FG][PairFlow] ARMED (%s): %ux%u -> luma %ux%u -> block %ux%u RG16F pixels %ux%u. "
        "OFA pairs lag one pair; software path uses 8x8 sampled pyramid, no CPU readback.",
        g_ofa_active ? "NVIDIA OFA D3D12" : "FFX-style 8x8 block flow",
        w, h, g_lw, g_lh, g_bw, g_bh, w, h);
    mgpu::diag::info(line);
    return true;
}

bool active() { return g_active; }
bool ofa_active() { return g_ofa_active; }
void set_queue(ID3D12CommandQueue *q) { g_queue = q; }

ID3D12Resource *ofa_record(ID3D12GraphicsCommandList *cl, ID3D12Resource *current,
                           unsigned slot, bool *estimated)
{
    const unsigned p = g_ofa_parity, old = 1u - p;
    g_ofa_have_flow = false;
    if (g_ofa_filled >= 2u)
    {
        const unsigned in_buf = g_ofa_last_buf, ref_buf = 1u - in_buf;
        ++g_ofa_in_val;
        HRESULT qh = g_queue->Signal(g_ofa_in_fence, g_ofa_in_val);
        NV_OF_EXECUTE_INPUT_PARAMS_D3D12 ep{};
        ep.inputFrame = g_ofa_in_h[in_buf];
        ep.referenceFrame = g_ofa_in_h[ref_buf];
        ep.disableTemporalHints = NV_OF_TRUE;
        NV_OF_FENCE_POINT in_fp{};
        in_fp.fence = g_ofa_in_fence; in_fp.value = g_ofa_in_val;
        ep.numFencePoints = 1; ep.fencePoint = &in_fp;
        NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12 op{};
        op.outputBuffer = g_ofa_out_h;
        ++g_ofa_out_val;
        NV_OF_FENCE_POINT out_fp{};
        out_fp.fence = g_ofa_out_fence; out_fp.value = g_ofa_out_val;
        op.fencePoint = &out_fp;
        NV_OF_STATUS st = SUCCEEDED(qh)
            ? g_nvof.nvOFExecuteD3D12(g_nvof_h, &ep, &op) : NV_OF_ERR_GENERIC;
        if (st == NV_OF_SUCCESS)
        {
            if (SUCCEEDED(g_queue->Wait(g_ofa_out_fence, g_ofa_out_val)))
            { g_ofa_have_flow = true; ++g_ofa_pairs; ++g_pairs; }
            else ++g_ofa_errors;
        }
        else
        {
            ++g_ofa_errors;
            if (g_ofa_errors <= 3u)
            {
                char err[128] = {}; uint32_t sz = sizeof err;
                if (g_nvof.nvOFGetLastError != nullptr) g_nvof.nvOFGetLastError(g_nvof_h, err, &sz);
                char l[360];
                std::snprintf(l, sizeof l, "[MGPU][FG][PairFlow] NvOFExecuteD3D12 failed status=%d qh=0x%08X: %s",
                    (int)st, (unsigned)qh, err);
                mgpu::diag::warn(l);
            }
        }
    }

    // Append this frame's luma conversion to the main GPU1 list. The pair is
    // launched at the top of the NEXT frame, after this list has been submitted.
    if (g_ofa_out_h == nullptr) return nullptr;
    ID3D12DescriptorHeap *heaps[1] = {g_heap};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);
    srv(current, g_fmt, OFA_CUR);
    barrier(cl, g_ofa_in[p], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetPipelineState(g_ofa_input_pso);
    cl->SetComputeRootDescriptorTable(0, gpu(OFA_CUR));
    cl->SetComputeRootDescriptorTable(1, gpu(p == 0u ? OFA_IN0 : OFA_IN1));
    UINT c[16] = {g_w, g_h, g_w, g_h, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    cl->SetComputeRoot32BitConstants(2, 16, c, 0);
    cl->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1u);
    barrier(cl, g_ofa_in[p], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

    // Expand the previous pair's hardware flow into this slot's RG16F MVec field.
    if (g_full_srv[slot])
        barrier(cl, g_full[slot], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl, g_ofa_out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cl->SetPipelineState(g_ofa_expand_pso);
    cl->SetComputeRootDescriptorTable(0, gpu(OFA_OUT));
    const unsigned uav_i = EXPAND_BASE + (slot * 2u + p) * EXPAND_STRIDE + 3u;
    cl->SetComputeRootDescriptorTable(1, gpu(uav_i));
    c[0] = g_w; c[1] = g_h; c[2] = g_w; c[3] = g_h; c[4] = g_ofa_have_flow ? 1u : 0u;
    cl->SetComputeRoot32BitConstants(2, 16, c, 0);
    cl->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1u);
    barrier(cl, g_ofa_out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(cl, g_full[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_full_srv[slot] = true;

    if (g_ofa_have_flow) { if (estimated != nullptr) *estimated = true; }
    else ++g_fallbacks;
    g_ofa_last_buf = p;
    if (g_ofa_filled < 2u) ++g_ofa_filled;
    g_ofa_parity = old;
    return g_full[slot];
}

ID3D12Resource *record(ID3D12GraphicsCommandList *cl, ID3D12Resource *current,
                       unsigned slot, ID3D12Resource *real_mv, float elapsed,
                       float real_scale_x, float real_scale_y,
                       bool *estimated)
{
    if (estimated != nullptr) *estimated = false;
    if (!g_active || cl == nullptr || current == nullptr || slot >= SLOTS) return nullptr;
    const auto desc = current->GetDesc();
    if (desc.Width != g_w || desc.Height != g_h || desc.Format != g_fmt) return nullptr;
    if (g_ofa_active) return ofa_record(cl, current, slot, estimated);
    const auto mdesc = real_mv != nullptr ? real_mv->GetDesc() : D3D12_RESOURCE_DESC{};
    const bool use_real = real_mv != nullptr &&
        mdesc.Width == g_w && mdesc.Height == g_h &&
        mdesc.Format == DXGI_FORMAT_R16G16_FLOAT;

    // The set's real texture is immutable while its present/evaluation lease is
    // live. Rebinding its descriptor at each use also avoids any external import.
    srv(current, g_fmt, DOWN_BASE + slot * DOWN_STRIDE);
    const unsigned p = g_parity, old = 1u - p;
    const bool valid = g_have_previous;
    ID3D12DescriptorHeap *heaps[1] = {g_heap};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);

    // Downsample current colour into this parity's luma target.
    barrier(cl, g_luma[p], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetPipelineState(g_down_pso);
    const unsigned db = DOWN_BASE + slot * DOWN_STRIDE;
    cl->SetComputeRootDescriptorTable(0, gpu(db));
    cl->SetComputeRootDescriptorTable(1, gpu(db + 2u + p));
    UINT c[16] = {g_w, g_h, g_lw, g_lh, valid ? 1u : 0u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const float span = elapsed > 1.0f ? elapsed : 1.0f;
    std::memcpy(&c[5], &span, sizeof(span));   // search-span multiplier in CSMatch
    cl->SetComputeRoot32BitConstants(2, 16, c, 0);
    cl->Dispatch((g_lw + 7u) / 8u, (g_lh + 7u) / 8u, 1u);
    barrier(cl, g_luma[p], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // Estimate current -> previous in low-resolution pixels. On the first frame
    // both history textures are readable and gValid=0 makes the shader emit zero.
    if (g_low_srv[p])
        barrier(cl, g_low[p], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetPipelineState(g_match_pso);
    const unsigned mb = MATCH_BASE + (slot * 2u + p) * FLOW_STRIDE;
    cl->SetComputeRootDescriptorTable(0, gpu(mb));
    cl->SetComputeRootDescriptorTable(1, gpu(mb + 2));
    c[0] = g_lw; c[1] = g_lh; c[2] = g_bw; c[3] = g_bh;
    cl->SetComputeRoot32BitConstants(2, 16, c, 0);
    cl->Dispatch((g_bw + 7u) / 8u, (g_bh + 7u) / 8u, 1u);
    barrier(cl, g_low[p], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_low_srv[p] = true;

    // Expand to the exact full-resolution RG16F extent expected by DLSSG.
    if (g_full_srv[slot])
        barrier(cl, g_full[slot], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetPipelineState(g_expand_pso);
    const unsigned eb = EXPAND_BASE + (slot * 2u + p) * EXPAND_STRIDE;
    if (use_real) srv(real_mv, DXGI_FORMAT_R16G16_FLOAT, eb + 2);
    else srv(g_low[p], DXGI_FORMAT_R16G16_FLOAT, eb + 2);
    cl->SetComputeRootDescriptorTable(0, gpu(eb));      // t0 flow, t1 pad, t2 real MV
    cl->SetComputeRootDescriptorTable(1, gpu(eb + 3));  // u0 full-res output
    // Block matching works on the luma pyramid (g_lw x g_lh), so d is in LUMA
    // pixels. Convert to full output pixels for the expand pass: at 4K this is
    // 3840/1920 = 2.0. Passing 1.0 made the pure-flow field half-speed, which
    // left fast camera swings under-warped / grey.
    c[0] = g_bw; c[1] = g_bh; c[2] = g_w; c[3] = g_h;
    const float msx = (float)g_w / (float)g_lw;
    const float msy = (float)g_h / (float)g_lh;
    std::memcpy(&c[8], &msx, sizeof(msx)); std::memcpy(&c[9], &msy, sizeof(msy));
    const float rsx = use_real ? real_scale_x : 0.0f;
    const float rsy = use_real ? real_scale_y : 0.0f;
    std::memcpy(&c[12], &rsx, sizeof(rsx)); std::memcpy(&c[13], &rsy, sizeof(rsy));
    c[14] = 0; c[15] = 0;
    cl->SetComputeRoot32BitConstants(2, 16, c, 0);
    cl->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1u);
    barrier(cl, g_full[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_full_srv[slot] = true;

    if (valid) { ++g_pairs; if (estimated != nullptr) *estimated = true; }
    else ++g_fallbacks;
    g_have_previous = true;
    g_parity = old;
    return g_full[slot];
}

void stats(unsigned long long &pairs, unsigned long long &fallbacks)
{
    pairs = g_pairs; fallbacks = g_fallbacks;
}

void release() { reset(); }
}
