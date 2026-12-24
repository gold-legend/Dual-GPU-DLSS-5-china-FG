// NR detail reuse (OptiScaler F5 style) using the stable 69A70CC5 shader.
// Supports cadence 2 (1 full NR + 1 reuse) and cadence 3 (1 full + 2 reuse).
#include "prism_reuse.hpp"
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "diag.hpp"

namespace mgpu::reuse {
namespace {
std::atomic<bool> g_active{false};
ID3D12Device *g_dev=nullptr; ID3D12RootSignature *g_rs=nullptr; ID3D12PipelineState *g_pso=nullptr;
ID3D12PipelineState *g_pso_prism=nullptr; ID3D12PipelineState *g_pso_shake=nullptr;
ID3D12PipelineState *g_pso_overlay=nullptr;
ID3D12DescriptorHeap *g_ov_heap=nullptr;
bool g_prism=false, g_p_real_mv=false, g_landed_valid=false, g_landed_prev_valid=false;
unsigned long long g_mv_pair_reject=0;
float g_p_stability=0.30f, g_p_steady=0.50f, g_p_band=0.06f;
ID3D12DescriptorHeap *g_heap=nullptr; ID3D12Resource *g_out=nullptr;
ID3D12Resource *g_edit[2]={}; ID3D12Resource *g_guide[2]={}; ID3D12Resource *g_shown[2]={};
ID3D12Resource *g_warpL[2]={};
ID3D12Resource *g_luma[2]={};
ID3D12Resource *g_static[2]={};
ID3D12Resource *g_prevout[2]={};
// Lumenite-style optical flow ladder: 0=/128 1=/64 2=/32 3=/16 4=/8, final /4 output.
constexpr int kFL=5;
constexpr unsigned kFlGroups=48;
unsigned g_fl_grp_off=0;
ID3D12Resource *g_fl_luma[2][kFL]={}; ID3D12Resource *g_fl_raw[kFL]={}; ID3D12Resource *g_fl_filt[kFL]={};
ID3D12Resource *g_fl_atmp=nullptr; ID3D12Resource *g_fl_fin8=nullptr;
ID3D12Resource *g_flow_out[2]={}; ID3D12Resource *g_flow_conf[2]={};
// Full-resolution refinement + confidence (reused by Prism shader t8/t12).
ID3D12Resource *g_fl_fullLuma[2]={}; ID3D12Resource *g_flow_conf_full[2]={}; ID3D12Resource *g_fl_upfull=nullptr;
unsigned g_fl_lw[kFL]={},g_fl_lh[kFL]={},g_ow=0,g_oh=0,g_fl_cur_luma=0,g_fl_cur_out=0; bool g_fl_have_prev=false;
// resource state: 0=UNORDERED_ACCESS, 1=NON_PIXEL_SHADER_RESOURCE
unsigned char g_st_luma[2][kFL]={}, g_st_raw[kFL]={}, g_st_filt[kFL]={}, g_st_atmp=0, g_st_fin8=0, g_st_conf[2]={}, g_st_out[2]={};
unsigned char g_st_full_luma[2]={}, g_st_conf_full[2]={}, g_st_upfull=0;
ID3D12PipelineState *g_pso_fl_luma=nullptr; ID3D12PipelineState *g_pso_fl_coarse=nullptr; ID3D12PipelineState *g_pso_fl_up=nullptr;
ID3D12PipelineState *g_pso_fl_med=nullptr; ID3D12PipelineState *g_pso_fl_conf=nullptr; ID3D12PipelineState *g_pso_fl_atr=nullptr; ID3D12PipelineState *g_pso_fl_fin=nullptr;
ID3D12PipelineState *g_pso_fl_ref=nullptr; ID3D12PipelineState *g_pso_fl_fconf=nullptr;
ID3D12Resource *g_drop=nullptr; ID3D12Resource *g_drop_rb=nullptr; ID3D12Resource *g_shake=nullptr; ID3D12Resource *g_shake_rb=nullptr;
ID3D12DescriptorHeap *g_fl_heap=nullptr;
ID3D12Resource *g_mv_acc[2]={}; ID3D12Resource *g_mv_out=nullptr;
bool g_srv_edit[2]={}, g_srv_guide[2]={}, g_srv_shown[2]={}, g_srv_warpL[2]={}, g_srv_luma[2]={}, g_srv_static[2]={}, g_srv_prevout[2]={}, g_out_srv=false;
bool g_landed_pending=false; unsigned g_lcur=0;
bool g_mv_acc_srv[2]={}, g_mv_out_srv=false;
UINT g_inc=0; unsigned g_w=0,g_h=0; DXGI_FORMAT g_fmt=DXGI_FORMAT_UNKNOWN;
unsigned g_mv_w=0,g_mv_h=0; DXGI_FORMAT g_mv_fmt=DXGI_FORMAT_UNKNOWN;
unsigned g_mv_cur=0; bool g_mv_have=false, g_mv_composed=false; unsigned g_mv_run=0, g_mv_last_frames=0;
bool g_hold=false; float g_guard_max=0.10f, g_last_share=-1.0f;
double g_guard_calm=0.0; std::chrono::steady_clock::time_point g_guard_time{};
unsigned long long g_guard_reads=0;
unsigned g_cur=0; bool g_valid=false; unsigned g_since_capture=0; unsigned g_last_kind=0; unsigned g_cadence=3u;
unsigned long long g_captures=0,g_composes=0,g_mv_ops=0,g_mv_composes=0,g_flow_frames=0;
bool g_drop_reset=true;
unsigned long long g_stat_cap0=0,g_stat_comp0=0;
unsigned long long g_last_base_frame=0;
float g_depth_tol=0.051f, g_colour_tol=0.25f, g_steady=0.0f;
constexpr UINT kSrv=14, kUav=10, kSlots=kSrv+kUav;

struct consts_t {
    unsigned w,h,mw,mh;
    unsigned dw,dh,history,depth_valid;
    float mvx,mvy,depth_tol,colour_tol;
    unsigned depth_inv,mode,have_shown,pad0;
    float spread_amount,f0,f1,f2;
};
static_assert(sizeof(consts_t)==20*4,"20 root constants");

const char kShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gBase : register(t0);
Texture2D<float4> gPrevEditOrNeural : register(t1);
Texture2D<float4> gPrevGuide : register(t2);
Texture2D<float4> gMotion : register(t3);
Texture2D<float4> gDepth : register(t4);
Texture2D<float4> gPrevShown : register(t5);
Texture2D<float4> gMvPrev : register(t6);
RWTexture2D<float4> gOut : register(u0);
RWTexture2D<float4> gOutEdit : register(u1);
RWTexture2D<float4> gOutGuide : register(u2);
RWTexture2D<float4> gOutShown : register(u3);
RWStructuredBuffer<uint> gDrop : register(u4);
RWTexture2D<float4> gOutMv : register(u5);

float3 Dec(float3 c)
{
  c = max(c, 0.0);
  return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
float3 Enc(float3 c)
{
  c = max(c, 0.0);
  return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float LogLuma(float3 c) { return log2(max(Luma(c), 1e-4)); }
float LinDepth(float d)
{
  return gDepthInv != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7);
}
float RelDepth(float a, float b) { return abs(a - b) / max(min(a, b), 1e-7); }
float Outside(float v, float lo, float hi) { return max(max(lo - v, v - hi), 0.0); }
int2 ClampPx(int2 p) { return clamp(p, int2(0, 0), int2(gW, gH) - int2(1, 1)); }
int2 DepthPx(float2 uv)
{
  return clamp(int2(uv * float2(gDW, gDH)), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
}
int2 MotionPx(float2 uv)
{
  return clamp(int2(uv * float2(gMW, gMH)), int2(0, 0), int2(gMW, gMH) - int2(1, 1));
}
float CurrentDepth(float2 uv)
{
  return gDepthValid != 0 ? LinDepth(gDepth.Load(int3(DepthPx(uv), 0)).r) : 1.0;
}
float2 MotionUv(float2 uv)
{
  float2 mv = float2(0.0, 0.0);
  if (gDepthValid == 0)
  {
    mv = gMotion.Load(int3(MotionPx(uv), 0)).xy;
  }
  else
  {
    const int2 centre = DepthPx(uv);
    int2 best = centre;
    float nearD = 3.4e38;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
      [unroll] for (int x = -1; x <= 1; ++x)
      {
        int2 p = clamp(centre + int2(x, y), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
        float d = LinDepth(gDepth.Load(int3(p, 0)).r);
        if (d < nearD) { nearD = d; best = p; }
      }
    }
    float2 bestUv = (float2(best) + 0.5) / float2(gDW, gDH);
    mv = gMotion.Load(int3(MotionPx(bestUv), 0)).xy;
  }
  return mv * float2(gMvX, gMvY) / float2(gMW, gMH);
}

struct Warped
{
  float3 norm; // edit value when fully trusted, clamped
  float trust; // 0..1 effective trust (own + fill)
  float movedTrust; // own moved trust BEFORE Fill: 1 - this is F5's dropped share
};

// Move the saved edit from previousUv here and validate it with depth, colour
// and motion. A movement contribution is NEVER shown at a weight larger than
// its trust: own edit * trust, plus trusted same-surface neighbours where the
// moved edit was dropped (F5 Fill).
Warped WarpEdit(int2 p, float2 uv, float2 q, float curD, float yLo, float yHi, bool fromShown)
{
  Warped r;
  r.norm = float3(0.0, 0.0, 0.0);
  r.trust = 0.0;
  r.movedTrust = 0.0;
  if (gHistory == 0) return r;
  bool onScreen = all(q >= 0.0) && all(q <= 1.0);
  if (!onScreen) return r;

  float2 hp = q * float2(gW, gH) - 0.5;
  int2 h0 = int2(floor(hp));
  float2 hf = hp - floor(hp);
  float3 sum = float3(0.0, 0.0, 0.0);
  float wsum = 0.0;
  [unroll] for (int k = 0; k < 4; ++k)
  {
    int2 o = int2(k & 1, k >> 1);
    int2 t = ClampPx(h0 + o);
    float wb = (o.x ? hf.x : 1.0 - hf.x) * (o.y ? hf.y : 1.0 - hf.y);
    float2 g = gPrevGuide.Load(int3(t, 0)).rg;
    float4 he = fromShown ? gPrevShown.Load(int3(t, 0)) : gPrevEditOrNeural.Load(int3(t, 0));
    float wd = gDepthValid != 0
        ? saturate((2.0 * gDepthTol - RelDepth(g.x, curD)) / max(gDepthTol, 1e-5)) : 1.0;
    float outside = Outside(g.y, yLo, yHi);
    float wc = saturate((gColourTol - outside) / max(0.5 * gColourTol, 1e-4));
    float w = wb * wd * wc * saturate(he.a);
    sum += he.rgb * w;
    wsum += w;
  }
  float trust = saturate(wsum);
  float3 own = wsum > 1e-4 ? sum / wsum : float3(0.0, 0.0, 0.0);
  own = clamp(own, -65504.0, 65504.0);

  float3 norm = own;
  float totalTrust = trust;
  if (trust < 0.999)
  {
    // F5 Fill: 16 golden-angle taps on the same surface around this pixel.
    float scale = clamp(sqrt((float)gW * (float)gH / (1920.0 * 1080.0)), 0.5, 2.0);
    float radiusMax = 24.0 * scale;
    float fillTol = 3.0 * gDepthTol;
    float3 fillSum = float3(0.0, 0.0, 0.0);
    float fillW = 0.0;
    [unroll] for (int k = 0; k < 16; ++k)
    {
      float r = lerp(2.0, radiusMax, sqrt((k + 0.5) / 16.0));
      float a = 2.39996323 * k;
      int2 t = ClampPx(p + int2(round(r * float2(cos(a), sin(a)))));
      float4 he = fromShown ? gPrevShown.Load(int3(t, 0)) : gPrevEditOrNeural.Load(int3(t, 0));
      float ta = saturate(he.a);
      if (ta <= 0.0) continue;
      float dw = 1.0;
      if (gDepthValid != 0)
      {
        float2 g = gPrevGuide.Load(int3(t, 0)).rg;
        dw = 1.0 - smoothstep(fillTol, 2.0 * fillTol, RelDepth(g.x, curD));
      }
      float w = ta * dw;
      fillSum += he.rgb * w;
      fillW += w;
    }
    float cov = saturate(fillW / 2.0);
    float fillAmt = (1.0 - trust) * cov;
    if (fillAmt > 0.0 && fillW > 1e-4)
    {
      float3 fill = clamp(fillSum / fillW, -65504.0, 65504.0);
      norm = own * trust + fill * fillAmt;
      totalTrust = trust + fillAmt;
      if (totalTrust > 1e-4) norm /= totalTrust;
    }
    else
    {
      norm = own;
      totalTrust = trust;
    }
  }
  r.norm = clamp(norm, -65504.0, 65504.0);
  r.trust = saturate(totalTrust);
  r.movedTrust = trust;
  return r;
}

groupshared uint s_drop;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
  // F5 ComposeMotion passes: mode 2 = save current MV, 3 = accumulate onto
  // previous saved MV at the current vector's source, 4 = full-frame compose
  // (current + accumulated saved). Kept in the same PSO/shader.
  if (gMode >= 2u)
  {
    if (id.x < gMW && id.y < gMH)
    {
      int2 mp = int2(id.xy);
      float2 raw = gMotion.Load(int3(mp, 0)).xy;
      bool rv = (raw.x == raw.x) && (raw.y == raw.y) && abs(raw.x) < 1e20 && abs(raw.y) < 1e20;
      if (!rv) raw = float2(0.0, 0.0);
      float2 o = raw;
      if (gMode >= 3u)
      {
        float2 uv = (float2(mp) + 0.5) / float2(gMW, gMH);
        float2 disp = raw * float2(gMvX, gMvY) / float2(gMW, gMH);
        float2 q = clamp(uv + disp, float2(0.0, 0.0), float2(1.0, 1.0));
        int2 sp = clamp(int2(q * float2(gMW, gMH)), int2(0, 0), int2(gMW, gMH) - int2(1, 1));
        float2 prior = gMvPrev.Load(int3(sp, 0)).xy;
        bool pv = (prior.x == prior.x) && (prior.y == prior.y) && abs(prior.x) < 1e20 && abs(prior.y) < 1e20;
        if (pv)
        {
          float2 sum = raw + prior;
          float2 sd = sum * float2(gMvX, gMvY) / float2(gMW, gMH);
          if (abs(sd.x) <= 1.0 && abs(sd.y) <= 1.0) o = sum;
        }
      }
      gOutMv[mp] = float4(o, 0.0, 0.0);
    }
    return;
  }
  if (tid.x == 0 && tid.y == 0 && tid.z == 0) s_drop = 0;
  GroupMemoryBarrierWithGroupSync();
  uint drop_local = 0;
  if (id.x < gW && id.y < gH)
  {
    int2 p = int2(id.xy);
    float2 uv = (float2(p) + 0.5) / float2(gW, gH);
    float3 base = Dec(max(gBase.Load(int3(p, 0)).rgb, 0.0));
    float curD = CurrentDepth(uv);
    float2 guide = float2(curD, LogLuma(base));

    float3 newNorm = float3(0.0, 0.0, 0.0);
    float newTrust = 0.0;
    if (gMode == 0)
    {
      // Full NR frame: F5 additive detail = neural_linear - base_linear.
      float3 n = Dec(max(gPrevEditOrNeural.Load(int3(p, 0)).rgb, 0.0));
      float by = Luma(base), ny = Luma(n);
      float ok = (by > 8.0 / 512.0 && ny < 0.05 * by) ? 0.0 : 1.0;
      float3 e = clamp(n - base, -65504.0, 65504.0);
      if (ok < 0.5) e = float3(0.0, 0.0, 0.0);
      newNorm = clamp(e, -65504.0, 65504.0);
      newTrust = ok;
    }

    float2 q = uv;
    float yLo = 1e9, yHi = -1e9;
    bool histReady = gHistory != 0;
    if (histReady)
    {
      q = uv + MotionUv(uv);
      if (gHaveShown != 0)
      {
        [unroll] for (int ry = -1; ry <= 1; ++ry)
        {
          [unroll] for (int rx = -1; rx <= 1; ++rx)
          {
            float cy = LogLuma(Dec(max(gBase.Load(int3(ClampPx(p + int2(rx, ry)), 0)).rgb, 0.0)));
            yLo = min(yLo, cy);
            yHi = max(yHi, cy);
          }
        }
      }
    }
    float movedTrust = 0.0;
    if (gMode != 0)
    {
      Warped w = WarpEdit(p, uv, q, curD, yLo, yHi, false);
      newNorm = w.norm;
      newTrust = w.trust;
      movedTrust = w.movedTrust;
    }

    // F5 Spread: spread the full frame's step on the DISPLAY over the 3-frame
    // cycle. The saved edit above stays unblended; only the shown edit blends.
    float3 dispEff = newNorm * newTrust;
    float shownTrust = newTrust;
    bool steadyOn = false;
    if (histReady && gHaveShown != 0)
    {
      if (gMode == 0)
      {
        // Captured frames also measure dropped detail while MotionGuard holds
        // reuse off (full model every frame): WarpEdit of the previous shown
        // answer tells how much of this picture had detail to move.
        Warped ps = WarpEdit(p, uv, q, curD, yLo, yHi, true);
        movedTrust = ps.movedTrust;
        float a = saturate(gSpreadAmount) * ps.trust;
        if (a > 1e-4)
        {
          dispEff = lerp(dispEff, ps.norm * ps.trust, a);
          shownTrust = lerp(newTrust, ps.trust, a);
        }
        else if (gF0 > 0.0 && ps.trust > 1e-4)
        {
          // F5 Steady (full frames): pull the fresh answer toward the moved
          // previous detail, with a one-8-bit-step dead zone, so full and
          // reused frames differ less and the picture does not pump.
          float amount = saturate(gF0) * ps.trust;
          float3 estimate = ps.norm * ps.trust;
          float dead = saturate(gF1);
          float3 apart = dead > 0.0
              ? smoothstep(dead, 2.0 * dead, abs(estimate - dispEff)) : float3(1.0, 1.0, 1.0);
          float3 pull = lerp(float3(ps.trust, ps.trust, ps.trust), float3(amount, amount, amount), apart);
          dispEff = lerp(dispEff, estimate, pull);
          steadyOn = true;
        }
      }
      else if (gSpreadAmount > 0.0)
      {
        Warped ps = WarpEdit(p, uv, q, curD, yLo, yHi, true);
        float a = saturate(gSpreadAmount) * ps.trust;
        if (a > 1e-4)
        {
          dispEff = lerp(dispEff, ps.norm * ps.trust, a);
          shownTrust = lerp(newTrust, ps.trust, a);
        }
      }
    }
    dispEff = clamp(dispEff, -65504.0, 65504.0);
    float3 shownNorm = shownTrust > 1e-4 ? clamp(dispEff / shownTrust, -65504.0, 65504.0)
                                         : float3(0.0, 0.0, 0.0);

    gOutEdit[p] = float4(clamp(steadyOn ? shownNorm : newNorm, -65504.0, 65504.0),
                         saturate(steadyOn ? shownTrust : newTrust));
    gOutShown[p] = float4(shownNorm, saturate(shownTrust));
    gOutGuide[p] = float4(guide, 0.0, 1.0);
    float3 outLin = max(base + dispEff, 0.0);
    gOut[p] = float4(Enc(outLin), 1.0);

    drop_local = (uint)(saturate(1.0 - movedTrust) * 1024.0 + 0.5);
  }
  InterlockedAdd(s_drop, drop_local);
  GroupMemoryBarrierWithGroupSync();
  if (tid.x == 0 && tid.y == 0 && tid.z == 0 && s_drop > 0)
    InterlockedAdd(gDrop[0], s_drop);
}
)SHADER";

// ExperimentalFG pixel overlay: pass1 (gTop, every-frame NR) goes on top of
// pass2 (gBottom, every-2-frame NR) where the real motion vectors or a depth
// silhouette say the second pass may be temporally stale. Static pixels keep
// pass2's refined result. Same 20-constant layout as g_rs.
const char kOverlayShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gBottom : register(t0);
Texture2D<float4> gTop : register(t1);
Texture2D<float4> gMotion : register(t2);
Texture2D<float4> gDepth : register(t3);
RWTexture2D<float4> gOut : register(u0);

float LinDepth(float d)
{
  return gDepthInv != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7);
}
float Smooth01(float x)
{
  x = saturate(x);
  return x * x * (3.0 - 2.0 * x);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float2 uv = (float2(p) + 0.5) / float2(gW, gH);
  float4 bottom = gBottom.Load(int3(p, 0));
  float4 top = gTop.Load(int3(p, 0));

  int2 mp = clamp(int2(uv * float2(gMW, gMH)), int2(0, 0), int2(gMW, gMH) - int2(1, 1));
  float2 mv = gMotion.Load(int3(mp, 0)).xy;
  if (!(mv.x == mv.x) || !(mv.y == mv.y) || abs(mv.x) > 1e20 || abs(mv.y) > 1e20)
    mv = float2(0.0, 0.0);
  // MotionUv convention from the reuse shader: raw * scale / mvec extent,
  // then convert to output pixels using the 4K output extent.
  float2 disp = mv * float2(gMvX, gMvY) / float2(gMW, gMH);
  float magPx = length(disp * float2(gW, gH));
  float motionMask = Smooth01((magPx - 0.35) / 1.50);

  float edgeMask = 0.0;
  if (gDepthValid != 0)
  {
    int2 dp = clamp(int2(uv * float2(gDW, gDH)), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
    float dc = LinDepth(gDepth.Load(int3(dp, 0)).r);
    float dmin = dc, dmax = dc;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
      [unroll] for (int x = -1; x <= 1; ++x)
      {
        int2 q = clamp(dp + int2(x, y), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
        float dq = LinDepth(gDepth.Load(int3(q, 0)).r);
        dmin = min(dmin, dq);
        dmax = max(dmax, dq);
      }
    }
    float rel = (dmax - dmin) / max(dmin, 1e-7);
    edgeMask = Smooth01((rel - 0.02) / 0.10);
  }

  float a = saturate(max(motionMask, edgeMask));
  float4 r = lerp(bottom, top, a);
  gOut[p] = float4(r.rgb, 1.0);
}
)SHADER";

// Port of Prism Core 1.5.1 (prism-nr dl-1.10.1) Carry/Fill/Steady:
//   edit = log2(neural / base) in linear light, applied as base * exp2(edit);
//   landed edit is kept apart; every reuse frame follows the previous carried
//   edit and its warp back to the launch frame, resamples the landed edit once
//   through that warp (depth-checked), and fills holes from same-depth neighbours.
const char kPrismShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0; // bit0: flow conf valid; bit1: real MV + flow hybrid; bit3: pure real MV (no flow fallback)
  float gBlend, gSteadyW, gSteadyBand, gFrameGap;
};
// Mode: 0 launch (spread fresh landed into carried edit, save new landed, reset in-flight warp),
//       1 landing (in-flight warp becomes landed warp, blend the landed edit),
//       2 carry (follow carry + landed warp).
Texture2D<float4> gBase : register(t0);
Texture2D<float4> gCarry : register(t1);   // last frame's carried edit + depth
Texture2D<float4> gLanded : register(t2);  // landed edit + launch depth (old on launch, new on landing)
Texture2D<float4> gMotion : register(t3);
Texture2D<float4> gDepth : register(t4);
Texture2D<float4> gWarp : register(t5);    // last frame's in-flight warp (xy offset, z depth, w valid)
Texture2D<float4> gWarpL : register(t6);   // last frame's warp to the landed launch frame
Texture2D<float4> gNeural : register(t7);  // launch only
Texture2D<float> gFlowConf : register(t8); // /8 flow confidence, 0..1
Texture2D<float> gPrevLuma : register(t9); // previous frame base log2 luma for colour validation
Texture2D<float> gPrevStatic : register(t10); // previous frame static-lock decision
Texture2D<float4> gPrevOut : register(t11); // previous displayed colour (gamma RGB) + depth
Texture2D<float4> gFlow : register(t12);    // optical flow, pixels of gW x gH, only for skip detection
Texture2D<float4> gLandedPrev : register(t13); // previous capture's landed edit + launch depth, motion fallback only
RWTexture2D<float4> gOut : register(u0);
RWTexture2D<float4> gOutCarry : register(u1);
RWTexture2D<float4> gOutWarp : register(u2);
RWTexture2D<float4> gOutWarpL : register(u3);
RWTexture2D<float4> gOutLanded : register(u4);
RWTexture2D<float> gOutLuma : register(u6);
RWTexture2D<float> gOutStatic : register(u7);
RWTexture2D<float4> gOutPrev : register(u8);
RWStructuredBuffer<uint> gShake : register(u9); // per-dispatch sum of clipped raw MV px*64 (cleared each dispatch)
RWStructuredBuffer<uint> gDrop : register(u5); // [1]=hybrid k, [2]=staticZero, [3]=staticFreeze, [4]=staticNow, [5]=flowConf<0.5, [6]=colorTrust<0.9, [7]=gate<0.5
groupshared uint gsK;
groupshared uint gsZ;
groupshared uint gsF;
groupshared uint gsN;
groupshared uint gsFc;
groupshared uint gsC;
groupshared uint gsG;
groupshared uint gsRawFc;
groupshared uint gsMvMiss;
groupshared uint gsFill;
groupshared uint gsRepair;
groupshared uint gsFlowFail;
groupshared uint gsFlowTest;
groupshared uint gsFlowConfHi;
groupshared uint gsMvBad;
groupshared uint gsFlowGood;
groupshared uint gsLandMiss;
groupshared uint gsPrevHit;
groupshared uint gsShake;

float3 Dec(float3 c)
{
  c = max(c, 0.0);
  return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
float3 Enc(float3 c)
{
  c = max(c, 0.0);
  return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float LogLuma(float3 c) { return log2(max(Luma(c), 1e-4)); }
float LinDepth(float d)
{
  return gDepthInv != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7);
}
int2 ClampPx(int2 p) { return clamp(p, int2(0, 0), int2(gW, gH) - int2(1, 1)); }
int2 DepthPx(float2 uv)
{
  return clamp(int2(uv * float2(gDW, gDH)), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
}
int2 MotionPx(float2 uv)
{
  return clamp(int2(uv * float2(gMW, gMH)), int2(0, 0), int2(gMW, gMH) - int2(1, 1));
}
)SHADER"
R"SHADER(
float PrevLumaAt(float2 pos)
{
  const float2 q = pos - 0.5;
  const int2 b = int2(floor(q));
  const float2 f = q - float2(b);
  const int2 last = int2(gW, gH) - int2(1, 1);
  const int2 p00 = clamp(b, int2(0, 0), last);
  const int2 p10 = clamp(b + int2(1, 0), int2(0, 0), last);
  const int2 p01 = clamp(b + int2(0, 1), int2(0, 0), last);
  const int2 p11 = clamp(b + int2(1, 1), int2(0, 0), last);
  const float a = lerp(gPrevLuma.Load(int3(p00, 0)), gPrevLuma.Load(int3(p10, 0)), f.x);
  const float c = lerp(gPrevLuma.Load(int3(p01, 0)), gPrevLuma.Load(int3(p11, 0)), f.x);
  return lerp(a, c, f.y);
}
float CurrentDepth(float2 uv)
{
  if (gDepthValid == 0) return 1.0;
  return clamp(LinDepth(gDepth.Load(int3(DepthPx(uv), 0)).r), 0.0001, 60000.0);
}
float FlowConfAt(int2 p);
float2 MotionUv(float2 uv, out uint kScaled, out uint flowFlags, out float rawMotionPxLen)
{
  kScaled = 0u;
  flowFlags = 0u;
  rawMotionPxLen = 0.0;
  float2 mv = float2(0.0, 0.0);
  if (gDepthValid == 0)
  {
    mv = gMotion.Load(int3(MotionPx(uv), 0)).xy;
  }
  else
  {
    const int2 centre = DepthPx(uv);
    int2 best = centre;
    float nearD = 3.4e38;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
      [unroll] for (int x = -1; x <= 1; ++x)
      {
        int2 p = clamp(centre + int2(x, y), int2(0, 0), int2(gDW, gDH) - int2(1, 1));
        float d = LinDepth(gDepth.Load(int3(p, 0)).r);
        if (d < nearD) { nearD = d; best = p; }
      }
    }
    float2 bestUv = (float2(best) + 0.5) / float2(gDW, gDH);
    mv = gMotion.Load(int3(MotionPx(bestUv), 0)).xy;
  }
  float2 mvUv = mv * float2(gMvX, gMvY) / float2(gMW, gMH);
  rawMotionPxLen = length(mvUv * float2(gW, gH));
  // R87/Prism motion projection: the game's real MV describes ONE game frame.
  // Prism calls can be 2, 3 or 8+ game frames apart (gFrameGap), so using the
  // raw 1-frame MV under-warps the carried edit and leaves it behind moving
  // objects. Scale only moving pixels; sub-0.75px pixels stay byte-identical
  // so staticNow / staticTrust / steady behaviour is untouched. Only the warp
  // vector is scaled: motion gates (staticPix/identityStill/moveGate/
  // realMvGood/fallbacks) must use the unscaled per-frame length, otherwise an
  // irregular gap (R87: 2/3/8+ frames) toggles their state every Prism call
  // and produces 2-frame motion flicker independent of the actual movement.
  if (((gPad0 & 2u) != 0u || (gPad0 & 8u) != 0u) && gFrameGap > 1.5)
  {
    if (rawMotionPxLen >= 0.75)
    {
      const float gap = clamp(round(gFrameGap), 1.0, 8.0);
      mvUv *= gap;
    }
  }
  // Hybrid: both real MV and optical flow are live. Real MV is the primary
  // motion source: the motion log shows flowLow~33% and hybridK only ~4% in a
  // moving scene, so the software flow mostly disagrees with the game vectors.
  // Flow is therefore only a high-confidence fallback when real MV is missing
  // (~zero), plus the rare multi-frame skip scale when it strongly agrees.
  // Never blend a valid real MV 50/50 with a disagreeing software flow: that
  // drags the carried edit along the wrong vector and is a direct trail source.
  if ((gPad0 & 2u) != 0u)
  {
    const int2 p = clamp(int2(uv * float2(gW, gH)), int2(0, 0), int2(gW, gH) - int2(1, 1));
    const int2 fp = p;
    const float2 flUv = gFlow.Load(int3(fp, 0)).xy / float2(gW, gH);
    const float2 mvPx = mvUv * float2(gW, gH);
    const float2 flPx = flUv * float2(gW, gH);
    const float ml2 = dot(mvPx, mvPx);
    const float fl2 = dot(flPx, flPx);
    const float conf = FlowConfAt(fp);
    const bool prevStatic = (gHistory != 0u) && (gPrevStatic.Load(int3(p, 0)) > 0.5);
    if (ml2 <= 0.25) flowFlags |= 4u; // raw real MV missing at this pixel
    // Diagnostics: distinguish "no flow candidate" from "low flow confidence"
    // from "flow confident but photometry worse". Only counted for moving pixels
    // that actually have a real MV, so percentages are comparable with mvMissing.
    const bool flowCand = !prevStatic && fl2 > 0.25 && ml2 > 0.25;
    if (flowCand) flowFlags |= 8u;
    // Real MV is the primary candidate. Software flow is a per-pixel fallback:
    // only take it over when it is high-confidence, the pixel is not static,
    // and (a) real MV is missing or (b) the real-MV warp fails the centre-luma
    // photometric test while the flow warp clearly passes it. Never blend.
    if (conf > 0.65 && fl2 > 0.25 && !prevStatic)
    {
      const float curL = LogLuma(Dec(max(gBase.Load(int3(p, 0)).rgb, 0.0)));
      const float eMv = abs(PrevLumaAt(float2(p) + mvPx) - curL);
      const float eFl = abs(PrevLumaAt(float2(p) + flPx) - curL);
      if (ml2 <= 0.25)
      {
        // Real MV missed this moving pixel: flow fills it.
        mvUv = flUv; kScaled = 1u; flowFlags |= 1u;
      }
      else
      {
        flowFlags |= 16u; // tested with real flow confidence > 0.65
        if (eMv > 0.30)
        {
          flowFlags |= 32u; // real MV photometric failure
          if (eFl < 0.20) flowFlags |= 64u; // flow passes photometric instead
        }
        if (eMv > 0.30 && eFl < 0.20 && eFl + 0.10 < eMv)
        {
          // Real MV has a value but lands on the wrong photometry; flow is a
          // clearly better match, so repair this pixel with flow.
          mvUv = flUv; kScaled = 1u; flowFlags |= 2u;
        }
        else if (fl2 > 0.25 && gFrameGap >= 1.5)
        {
          const float align = dot(flPx, mvPx) / max(sqrt(ml2 * fl2), 1e-6);
          const float kEst = dot(flPx, mvPx) / ml2;
          const float kmax = clamp(floor(gFrameGap + 0.5), 2.0, 8.0);
          if (align > 0.80 && kEst > 1.45 && kEst <= kmax + 0.5)
          {
            const float k = clamp(round(kEst), 2.0, kmax);
            mvUv *= k;
            kScaled = 1u;
          }
        }
      }
    }
  }
  return mvUv;
}
float FlowConfAt(int2 p)
{
  if ((gPad0 & 1u) == 0u) return 1.0;
  const int2 cd = max(int2((int)gW, (int)gH), int2(16, 16));
  const int2 q = clamp(p, int2(0, 0), cd - int2(1, 1));
  return gFlowConf.Load(int3(q, 0)).r;
}
float StoredDepth(float a) { return a >= 0.0 ? a : -1.0 - a; }
float Outside(float v, float lo, float hi) { return max(max(lo - v, v - hi), 0.0); }
// Fresh launch edit at a neighbour, used for despeckle.
float3 FreshEditAt(int2 q, out bool okOut)
{
  const float3 b = Dec(max(gBase.Load(int3(q, 0)).rgb, 0.0));
  const float3 nn = Dec(max(gNeural.Load(int3(q, 0)).rgb, 0.0));
  const float by = Luma(b), ny = Luma(nn);
  const float ok = (by > 8.0 / 512.0 && ny < 0.05 * by) ? 0.0 : 1.0;
  float3 e = clamp(log2(max(nn, 1.0 / 512.0) / max(b, 1.0 / 512.0)), -3.0, 3.0);
  if (ok < 0.5) e = float3(0.0, 0.0, 0.0);
  okOut = ok >= 0.5;
  return e;
}

// Landed edit reached through a warp: 4 bilinear taps, each admitted where the
// launch depth at the tap matches the surface's launch depth.
bool SampleLanded(int2 p, float4 w, float3 curBase, out float3 n)
{
  n = float3(0.0, 0.0, 0.0);
  if (w.w < 0.5) return false;
  const int2 last = int2(gW, gH) - int2(1, 1);
  const float2 pos = float2(p) + w.xy;
  const int2 b = int2(floor(pos));
  const float2 f = pos - float2(b);
  const float tol = gDepthTol * max(abs(w.z), 1e-4);
  float nsum = 0.0;
  [unroll] for (int j = 0; j <= 1; ++j)
  {
    [unroll] for (int i = 0; i <= 1; ++i)
    {
      const int2 t = clamp(b + int2(i, j), int2(0, 0), last);
      const float wb = (i ? f.x : 1.0 - f.x) * (j ? f.y : 1.0 - f.y);
      const float4 le = gLanded.Load(int3(t, 0));
      const float wt = wb * ((le.a >= 0.0 && abs(le.a - w.z) <= tol) ? 1.0 : 0.0);
      n += le.rgb * wt; nsum += wt;
    }
  }
  const bool inside = all(pos >= -0.5) && all(pos <= float2(last) + 0.5);
  if (!inside || nsum <= 1e-3) return false;
  n /= nsum;
  return true;
}

// Motion-only fallback: the same bilinear + launch-depth test against the
// previous capture's landed edit. Used only when the current landed edit
// cannot be reached (landMiss) on a moving pixel; static flow is untouched.
bool SampleLandedPrev(int2 p, float4 w, out float3 n)
{
  n = float3(0.0, 0.0, 0.0);
  if (w.w < 0.5) return false;
  const int2 last = int2(gW, gH) - int2(1, 1);
  const float2 pos = float2(p) + w.xy;
  const int2 b = int2(floor(pos));
  const float2 f = pos - float2(b);
  const float tol = gDepthTol * max(abs(w.z), 1e-4);
  float nsum = 0.0;
  [unroll] for (int j = 0; j <= 1; ++j)
  {
    [unroll] for (int i = 0; i <= 1; ++i)
    {
      const int2 t = clamp(b + int2(i, j), int2(0, 0), last);
      const float wb = (i ? f.x : 1.0 - f.x) * (j ? f.y : 1.0 - f.y);
      const float4 le = gLandedPrev.Load(int3(t, 0));
      const float wt = wb * ((le.a >= 0.0 && abs(le.a - w.z) <= tol) ? 1.0 : 0.0);
      n += le.rgb * wt; nsum += wt;
    }
  }
  const bool inside = all(pos >= -0.5) && all(pos <= float2(last) + 0.5);
  if (!inside || nsum <= 1e-3) return false;
  n /= nsum;
  return true;
}

// Low-frequency part of the landed edit: same-surface 3x3 blur sampled at the
// current screen position. High-frequency detail is n - low; only the low band
// is carried through fills. Kept in screen coordinates because warping all
// neighbours with a slightly wrong ground flow dragged dark low-band patches
// across the floor as dirty shadows.
float3 LowLandedEdit(int2 p, float3 centerN)
{
  const int2 last = int2(gW, gH) - int2(1, 1);
  static const int2 kOff[8] = {
    int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
    int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
  };
  const float4 c = gLanded.Load(int3(p, 0));
  const float refD = (c.a >= 0.0) ? c.a : 1.0;
  const float tol = 2.0 * gDepthTol * max(abs(refD), 1e-4);
  float3 sum = centerN;
  float wsum = 1.0;
  [unroll] for (int k = 0; k < 8; ++k)
  {
    const int2 q = clamp(p + kOff[k] * 2, int2(0, 0), last);
    const float4 le = gLanded.Load(int3(q, 0));
    const bool same = le.a >= 0.0 && (gDepthValid == 0u || abs(le.a - refD) <= tol);
    if (same) { sum += le.rgb; wsum += 1.0; }
  }
  return sum / wsum;
}

// Feeder-style full-resolution per-pixel check: 3x3 zero-mean SAD between
// current and warped previous luma, plus the static lock and its 4 px wide
// companion. This is the GitHub main static-lock recipe.
void FullPatchStats(int2 p, float2 mvPx, int2 last, out float distrust, out float staticNow)
{
  distrust = 0.0; staticNow = 0.0;
  static const int2 off[9] = {
    int2(-1,-1), int2(0,-1), int2(1,-1),
    int2(-1, 0), int2(0, 0), int2(1, 0),
    int2(-1, 1), int2(0, 1), int2(1, 1)
  };
  const int2 pos = clamp(int2(round(float2(p) + mvPx)), int2(0, 0), last);
  float c[9], p0[9], pm[9];
  float mc = 0.0, m0 = 0.0, mm = 0.0;
  [unroll] for (int i = 0; i < 9; ++i)
  {
    const int2 q = clamp(p + off[i], int2(0, 0), last);
    const int2 q0 = clamp(p + off[i], int2(0, 0), last);
    const int2 qm = clamp(pos + off[i], int2(0, 0), last);
    c[i]  = Luma(Dec(max(gBase.Load(int3(q, 0)).rgb, 0.0)));
    p0[i] = exp2(gPrevLuma.Load(int3(q0, 0)));
    pm[i] = exp2(gPrevLuma.Load(int3(qm, 0)));
    mc += c[i]; m0 += p0[i]; mm += pm[i];
  }
  mc /= 9.0; m0 /= 9.0; mm /= 9.0;
  float tBest = 0.0, detail = 0.0, meanAbs = 0.0;
  [unroll] for (int i = 0; i < 9; ++i)
  {
    tBest += abs((c[i] - mc) - (pm[i] - mm));
    detail += abs(c[i] - mc);
    meanAbs += abs(c[i] - p0[i]);
  }
  tBest /= 9.0; detail /= 9.0; meanAbs /= 9.0;
  const float noise = 0.0015;
  distrust = saturate((tBest - 2.0 * noise) / (0.5 * detail + 4.0 * noise) - 0.5);
  // Wide 4 px patch at five points (matches Feeder's 4 px cell mip). Average
  // instead of worst-sample: one noisy pixel must not veto the whole lock at
  // 2K, where the native base is noisier than 4K even at the same work size.
  float wideSum = 0.0;
  static const int2 woff[5] = { int2(0, 0), int2(-4, 0), int2(4, 0), int2(0, -4), int2(0, 4) };
  [unroll] for (int i = 0; i < 5; ++i)
  {
    const int2 q = clamp(p + woff[i], int2(0, 0), last);
    const float cur = Luma(Dec(max(gBase.Load(int3(q, 0)).rgb, 0.0)));
    const float prv = exp2(gPrevLuma.Load(int3(q, 0)));
    wideSum += abs(cur - prv);
  }
  const float wideAvg = wideSum / 5.0;
  // Resolution-aware tolerance: 2K display native base is noisier per pixel
// than 4K, so scale the luma patch tolerances by 3840/gW (1.0 at 4K,
// 1.5 at 2560x1440). The previous 1689/gW always clamped to 1.0 for both
// 2K and 4K and left 2K staticZero/staticTrust flipping on noise.
const float resScale = clamp(3840.0 / max((float)gW, 1.0), 1.0, 1.6);
  // Pure-flow mode has no exact-zero real MV: the NR neural output's own
  // frame-to-frame micro noise keeps meanAbs around 1-2/255 on still pixels,
  // so the real-MV threshold only flipped staticNow on ~85% of a still frame
  // (staticLock ~65%). Those pixels fell in and out of the freeze every frame,
  // making the freeze boundary itself flicker. Keep moving pixels out via the
  // motionPxLen/depth gates below, but widen the luma test only for pure flow.
  const float flowScale = ((gPad0 & 10u) == 0u) ? 2.2 : 1.0;
  staticNow = (meanAbs <= 0.0045 * resScale * flowScale && wideAvg <= 0.0012 * resScale * flowScale) ? 1.0 : 0.0;
}
)SHADER"
R"SHADER(
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
  if (gi == 0u) { gsK = 0u; gsZ = 0u; gsF = 0u; gsN = 0u; gsFc = 0u; gsC = 0u; gsG = 0u;
                 gsRawFc = 0u; gsMvMiss = 0u; gsFill = 0u; gsRepair = 0u; gsFlowFail = 0u;
                 gsFlowTest = 0u; gsFlowConfHi = 0u; gsMvBad = 0u; gsFlowGood = 0u; gsLandMiss = 0u; gsPrevHit = 0u; gsShake = 0u; }
  GroupMemoryBarrierWithGroupSync();
  if (id.x < gW && id.y < gH)
  {
  const int2 p = int2(id.xy);
  // Quarter-rate stats sampling: 600 shader frames at 4K is 4.976B pixels,
  // above uint32 max; at >86% staticNow the counter wrapped to 0.324% in the
  // 13:27 window. C++ multiplies these counters by 4 for unbiased percentages.
  const bool statSample = ((p.x & 1) == 0) && ((p.y & 1) == 0);
  const int2 last = int2(gW, gH) - int2(1, 1);
  const float2 uv = (float2(p) + 0.5) / float2(gW, gH);
  const float3 base = Dec(max(gBase.Load(int3(p, 0)).rgb, 0.0));
  const float curD = CurrentDepth(uv);
  uint kScaled = 0u, flowFlags = 0u;
  float rawMotionPxLen = 0.0;
  float2 mvUv = MotionUv(uv, kScaled, flowFlags, rawMotionPxLen);
  if (kScaled != 0u && statSample) InterlockedAdd(gsK, 1u);
  if ((flowFlags & 1u) != 0u && statSample) InterlockedAdd(gsFill, 1u);
  if ((flowFlags & 2u) != 0u && statSample) InterlockedAdd(gsRepair, 1u);
  if ((flowFlags & 8u) != 0u && statSample) InterlockedAdd(gsFlowTest, 1u);
  if ((flowFlags & 16u) != 0u && statSample) InterlockedAdd(gsFlowConfHi, 1u);
  if ((flowFlags & 32u) != 0u && statSample) InterlockedAdd(gsMvBad, 1u);
  if ((flowFlags & 64u) != 0u && statSample) InterlockedAdd(gsFlowGood, 1u);
  float2 mvPx = mvUv * float2(gW, gH);
  const float tol = gDepthTol * max(abs(curD), 1e-4);
  float distrust = 0.0, staticNow = 0.0;
  if (gHistory != 0u) FullPatchStats(p, mvPx, last, distrust, staticNow);
  // Static hold: Feeder two-frame patch lock, near-zero flow + matching depth,
  // OR identity depth + matching previous luma. The last test does not depend
  // on the optical-flow estimate, which carries sub-pixel noise at rest.
  const float curLogL = LogLuma(base);
  float curLumLo = curLogL, curLumHi = curLogL;
  [unroll] for (int yy = -1; yy <= 1; ++yy)
  {
    [unroll] for (int xx = -1; xx <= 1; ++xx)
    {
      if (xx == 0 && yy == 0) continue;
      const int2 q = ClampPx(p + int2(xx, yy));
      const float l = LogLuma(Dec(max(gBase.Load(int3(q, 0)).rgb, 0.0)));
      curLumLo = min(curLumLo, l);
      curLumHi = max(curLumHi, l);
    }
  }
  bool staticPix = false, depthSame = false;
  const float motionPxLen = rawMotionPxLen;
  if (gHistory != 0u && gDepthValid != 0u)
  {
    const float4 hc = gCarry.Load(int3(p, 0));
    depthSame = hc.a >= 0.0 && (abs(StoredDepth(hc.a) - curD) <= tol);
    staticPix = depthSame && motionPxLen < 0.75;
  }
  // Pure-flow static hysteresis: once a pixel has been detected still, keep it
  // still through single-frame NR/flow noise as long as depth matches, flow
  // stays below 1.25 px and the same-pixel luma did not visibly change. Without
  // this, staticNow -> staticZero -> staticLock oscillated every frame and the
  // 2K/4K static lock boundary flickered even on a frozen camera.
  const bool flowOnly = ((gPad0 & 10u) == 0u);
  if (flowOnly && gHistory != 0u && staticNow < 0.5 &&
      gPrevStatic.Load(int3(p, 0)) > 0.5 && depthSame && motionPxLen < 1.25 &&
      (curLumHi - curLumLo) > 0.04 &&
      abs(gPrevLuma.Load(int3(p, 0)) - curLogL) < 0.06)
    staticNow = 1.0;
  // Identity test for textured still pixels only: low-contrast sky/fog has
  // matching far depth and tiny luma drift even while the camera pans, so
  // without a texture floor it freezes a stale edit in the sky (motion ghost).
  // Also require near-zero motion: a slow pan or small moving object can keep
  // luma drift under 0.02 stop for two frames while still moving a pixel or
  // two; freezing it leaves a stale edit trail. 0.75 px/frame is the same
  // near-zero gate staticPix already uses.
  const bool identityStill = depthSame && (curLumHi - curLumLo) > 0.04 &&
                             motionPxLen < 0.75 &&
                             abs(gPrevLuma.Load(int3(p, 0)) - curLogL) < 0.02;
  // Freeze only textured pixels whose depth still matches and whose real MV
  // says they are actually stationary. Without the MV gate staticNow can pass
  // on low-contrast moving textures, zero their motion and freeze a stale
  // frame into the moving surface - the visible motion ghost.
  // Luma-only staticNow can pass on low-texture surfaces while the camera is
  // moving. Only call it truly static when depth matches and real/flow MV is
  // below 1.5 px; otherwise distrust history and admit the fresh edit.
  const bool staticTrust = (staticNow > 0.5 &&
                           (gDepthValid == 0u || depthSame) &&
                           motionPxLen < 1.5) || identityStill;
  if ((flowFlags & 4u) != 0u && !staticTrust && statSample) InterlockedAdd(gsMvMiss, 1u);
  const bool lumaSame = (gHistory != 0u) &&
                        (curLumHi - curLumLo) > 0.06 &&
                        abs(gPrevLuma.Load(int3(p, 0)) - curLogL) < 0.04;
  const bool staticZero = staticNow > 0.5 && gPrevStatic.Load(int3(p, 0)) > 0.5 &&
                          (curLumHi - curLumLo) > 0.04 &&
                          (gDepthValid == 0u || depthSame) &&
                          (motionPxLen < 1.5 || lumaSame);
  const bool staticFreeze = false; // output freeze disabled; staticZero detection kept for motion zeroing/log
  if (staticZero && statSample) InterlockedAdd(gsZ, 1u);
  // (staticLock is computed just below; its coverage is counted there.)
  // Do not zero mvPx on staticZero: with freezeOut disabled it is no longer
  // needed and on a false static pixel during camera motion it turned a moving
  // surface into a zero-motion warp, causing the severe motion trail.
  if (staticTrust)
  {
    distrust = 0.0;
  }
  else if (staticNow > 0.5)
  {
    // staticNow passed on luma only, but depth/MV says the surface is moving:
    // reject stale history instead of trusting the failed warp.
    distrust = 1.0;
  }
  const bool staticHold = (curLumHi - curLumLo) > 0.04 && staticFreeze;
  // 2K static profile: staticZero already requires two consecutive static
  // luma patches, same depth and a textured pixel. Snap the warp to identity
  // when either the flow is already near zero (<0.35 px), or the same-pixel
  // previous luma matches (identity lock under strong texture). The second arm
  // catches 2K optical-flow noise in the 0.35-1.5 px range without zeroing a
  // slow pan: a pan changes the same-pixel luma, so it cannot pass lumaSame.
  const float lockMovePx = flowOnly ? 1.25 : 0.65;
  const bool staticLock = staticZero && (motionPxLen < lockMovePx || lumaSame);
  if (staticLock && statSample) InterlockedAdd(gsF, 1u);
  if (staticLock) mvPx = float2(0.0, 0.0);
  gOutStatic[p] = staticNow;
  // Optical-flow reliability drives how much fresh detail is admitted per frame.
  // High confidence: F5 Spread (uniform per-frame alpha across the whole cadence).
  // Low confidence/occlusion: admit more of the fresh edit, never trail the failed warp.
  const float rawFlowConf = FlowConfAt(p);
  if (rawFlowConf < 0.5 && !staticTrust && statSample) InterlockedAdd(gsRawFc, 1u);
  float flowConf = rawFlowConf;
  flowConf *= (1.0 - 0.85 * saturate(distrust));
  )SHADER"
R"SHADER(
  // Logs with distrust cleared still kept flowLow~13.6% in an identical
  // static window (staticNow~79.9%, colorLow~8.3%). That proves the remaining
  // low trust is raw FlowConfAt at rest, not FullPatchStats distrust. Once two
  // consecutive frames pass staticNow, history is stable: give flowConf full
  // confidence so launchFresh + band-split + display filter do not switch to
  // the asymmetric low-trust path and flicker in 2-frame cadence.
  if (staticTrust) flowConf = 1.0;
  const float flowTrust0 = smoothstep(0.05, 0.45, flowConf);
  float flowTrust = flowTrust0;
  float alpha = lerp(saturate(gBlend + 0.30), saturate(gBlend), flowTrust);
  // Cadence2 motion trail control: full NR evaluates are fresh (NGX history is
  // reset), so in motion the launch frame must show that fresh edit instead of
  // replaying the previous carried edit. Keep the temporal stabiliser only for
  // near-static pixels where it removes cadence pumping without leaving a ghost.
  const float moveGate = staticLock ? 0.0f : smoothstep(0.75, 2.5, motionPxLen);
  const float steadyGuard = 1.0 - moveGate;
  float colorTrust = 1.0;

  float3 e = float3(0.0, 0.0, 0.0);
  float4 warp = float4(0.0, 0.0, curD, 0.0);
  float4 warpL = float4(0.0, 0.0, curD, 0.0);
  float4 warpDepth = float4(0.0, 0.0, curD, 0.0);
  float4 warpPrevLanded = float4(0.0, 0.0, curD, 0.0);
  bool reached = false;

  )SHADER"
R"SHADER(
  // Follow last frame's carried edit and both warps.
  if (gHistory != 0u)
  {
    const float2 pos = float2(p) + mvPx;
    const int2 b = int2(floor(pos));
    const float2 f = pos - float2(b);
    float wsum = 0.0, qsum = 0.0, lsum = 0.0, wraw = 0.0, wcol = 0.0;
    float dsum = 0.0, psum = 0.0;
    float3 q = float3(0.0, 0.0, 0.0), ql = float3(0.0, 0.0, 0.0);
    float3 qd = float3(0.0, 0.0, 0.0), qp = float3(0.0, 0.0, 0.0);
    [unroll] for (int j = 0; j <= 1; ++j)
    {
      [unroll] for (int i = 0; i <= 1; ++i)
      {
        const int2 t = clamp(b + int2(i, j), int2(0, 0), last);
        const float wb = (i ? f.x : 1.0 - f.x) * (j ? f.y : 1.0 - f.y);
        const float4 hv = gCarry.Load(int3(t, 0));
        const bool good = hv.a >= 0.0 && (gDepthValid == 0u || abs(StoredDepth(hv.a) - curD) <= tol);
        const float rawW = wb * (good ? 1.0 : 0.0);
        // Photometric fingerprint against this pixel's current luma. The old
        // 3x3 min/max range was too wide in textured motion: almost any warped
        // previous luma fell inside it and colorTrust stayed 1 even on a wrong
        // warp, admitting a ghost. Full trust within 0.15 stop of the current
        // centre luma, zero at 0.35 stop; depth already gates each tap.
        float wc = 1.0;
        if (rawW > 0.0)
        {
          const float prevL = gPrevLuma.Load(int3(t, 0));
          const float dL = abs(prevL - curLogL);
          wc = staticTrust ? 1.0 : saturate((0.35 - dL) / 0.20);
        }
        const float wt = rawW * wc;
        wraw += rawW; wcol += wt;
        e += hv.rgb * wt; wsum += wt;
        const float4 wp = gWarp.Load(int3(t, 0));
        const float wq = wt * saturate(wp.w);
        q += float3(float2(t) + wp.xy, wp.z) * wq; qsum += wq;
        const float4 wl = gWarpL.Load(int3(t, 0));
        const float wlq = wt * saturate(wl.w);
        ql += float3(float2(t) + wl.xy, wl.z) * wlq; lsum += wlq;
        // Depth-only variants for the previous-landed fallback chain: keep
        // geometry alive when the texture/luma photometric weight wc is zero
        // during fast motion, otherwise both landing warps die together.
        const float wqd = rawW * saturate(wp.w);
        qd += float3(float2(t) + wp.xy, wp.z) * wqd; dsum += wqd;
        const float wlp = rawW * saturate(wl.w);
        qp += float3(float2(t) + wl.xy, wl.z) * wlp; psum += wlp;
      }
    }
    const bool inside = all(pos >= -0.5) && all(pos <= float2(last) + 0.5);
    colorTrust = wraw > 1e-4 ? saturate(wcol / wraw) : 0.0;
    if ((flowFlags & 3u) != 0u && colorTrust < 0.5 && statSample) InterlockedAdd(gsFlowFail, 1u);
    reached = inside && wsum > 1e-3 &&
              (flowTrust0 > 0.01 || (((gPad0 & 2u) != 0u || (gPad0 & 8u) != 0u) && colorTrust > 0.5));
    e = reached ? e / wsum : float3(0.0, 0.0, 0.0);
    warp = (inside && qsum > 1e-3) ? float4(q.xy / qsum - float2(p), q.z / qsum, 1.0)
                                   : float4(0.0, 0.0, curD, 0.0);
    warpL = (inside && lsum > 1e-3) ? float4(ql.xy / lsum - float2(p), ql.z / lsum, 1.0)
                                    : float4(0.0, 0.0, curD, 0.0);
    warpDepth = (inside && dsum > 1e-3) ? float4(qd.xy / dsum - float2(p), qd.z / dsum, 1.0)
                                        : float4(0.0, 0.0, curD, 0.0);
    warpPrevLanded = (inside && psum > 1e-3) ? float4(qp.xy / psum - float2(p), qp.z / psum, 1.0)
                                             : float4(0.0, 0.0, curD, 0.0);
  }

  // Hybrid (real MV + flow): with a valid real MV, software flow confidence is
  // not proof of a correct warp. In the live motion sample flowConf stayed high
  // (flowLow~5%) while the tight centre-luma check rejected ~27% of moving
  // pixels (colorLow~27%), yet gateLow was only ~12% because max() let flow
  // overrule the photometric rejection. That 15% gap is the residual wrong
  // carry/trail. Trust the depth-gated centre-luma match directly; software
  // flow remains only as the high-confidence per-pixel fallback when real MV
  // is missing (MotionUv) and for the pure FLOW mode without real MV.
  if (gHistory != 0u && ((gPad0 & 2u) != 0u || (gPad0 & 8u) != 0u))
  {
    // Fast camera motion legitimately changes luma at warped taps: live motion
    // logs show colorLow 55% / gateLow 45% while real MV is present (mvMissing
    // <0.2%) and software flow confidence is almost never high (rawFlowLow 96%).
    // When the pixel really uses a valid non-zero real MV (no flow-fill/repair
    // bits, real MV not missing), geometry and depth remain trustworthy even if
    // photometric match is weak; floor colourTrust so launch and carry keep
    // spreading instead of freezing into a 2-frame step on half the screen.
    const bool realMvGood = ((flowFlags & 7u) == 0u) && motionPxLen >= 1.0;
    if (realMvGood) colorTrust = max(colorTrust, 0.85);
    flowConf = colorTrust;
    // Steep photometric gate: the previous 0.05..0.45 ramp was already full
    // trust long before colorLow's 0.9 threshold, leaving ~15.7% of moving
    // pixels in the 0.5..0.9 band carrying partial old-edit detail (residual
    // trail). Keep flow tied to colorTrust, but only admit high-frequency carry
    // once the centre-luma match is strong (0.55 -> 0.90). Static pixels still
    // force colorTrust=1 via staticTrust, so static quality is unchanged.
    flowTrust = smoothstep(0.55, 0.90, flowConf);
    alpha = lerp(saturate(gBlend + 0.30), saturate(gBlend), flowTrust);
  }

  // Distribution telemetry for cadence=2 static flicker diagnosis.
  if (staticNow > 0.5 && statSample) InterlockedAdd(gsN, 1u);
  if (flowConf < 0.5 && statSample) InterlockedAdd(gsFc, 1u);
  if (colorTrust < 0.9 && statSample) InterlockedAdd(gsC, 1u);
  if (flowTrust * colorTrust < 0.5 && statSample) InterlockedAdd(gsG, 1u);

  // On a landing frame the in-flight warp becomes the landed warp.
  // warpPrevLanded is accumulated above with depth-only weights so it keeps
  // working even when colorTrust/wc is zero in fast motion.
  if (gMode == 1u) warpL = warp;

  // On landing/carry frames sample the landed edit through warpL and admit it
  // with the same per-frame spread alpha. A launch frame does not re-anchor the
  // old landed edit: it spreads the freshly computed landed edit instead, so the
  // whole cadence cycle moves toward the new answer in equal steps (no 70% pop
  // on the landing frame and no sawtooth back to the old landed value).
  float3 n = float3(0.0, 0.0, 0.0);
  bool haveLanded = false;
  if (gMode != 0u && gHaveShown != 0u)
  {
    if (SampleLanded(p, warpL, base, n)) haveLanded = true;
    else
    {
      // Motion-only delayed-landed fallback: when the current landed edit
      // cannot be reached on a moving landing frame, try the previous
      // capture's landed edit through its own warp chain (gLandedPrev t13).
      // Static pixels keep the exact old fill path below.
      bool prevHit = false;
      if (gMode == 1u && (gPad0 & 4u) != 0u && motionPxLen >= 1.0)
      {
        float3 np = float3(0.0, 0.0, 0.0);
        if (SampleLandedPrev(p, warpPrevLanded, np))
        {
          n = np; haveLanded = true; prevHit = true;
          if (statSample) InterlockedAdd(gsPrevHit, 1u);
        }
      }
      if (!prevHit && motionPxLen < 1.0)
      {
      // Prism Fill fallback: when the warp chain cannot reach the launch frame
      // (broken/out-of-range MV or depth gate), borrow the landed edit on the
      // same surface from rings 2..32 in last-resort screen space, then keep the
      // same pixel's landed edit so a cadence 2/3 frame never drops to raw.
      const float fillTol = 2.0 * gDepthTol * max(abs(curD), 1e-4);
      static const int kRingF[5] = {2, 4, 8, 16, 32};
      static const int2 kDirF[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
                                    int2(1, 1), int2(1, -1), int2(-1, 1), int2(-1, -1)};
      [loop] for (uint r = 0; r < 5; ++r)
      {
        float3 acc = float3(0.0, 0.0, 0.0);
        float cnt = 0.0;
        [unroll] for (int k = 0; k < 8; ++k)
        {
          const int2 t = clamp(p + kDirF[k] * kRingF[r], int2(0, 0), last);
          const float4 le = gLanded.Load(int3(t, 0));
          if (le.a >= 0.0 && (gDepthValid == 0u || abs(le.a - curD) <= fillTol))
          { acc += le.rgb; cnt += 1.0; }
        }
        if (cnt > 0.0) { n = acc / cnt; haveLanded = true; break; }
      }
      if (!haveLanded)
      {
        const float4 le = gLanded.Load(int3(p, 0));
        if (le.a >= 0.0) { n = le.rgb; haveLanded = true; }
      }
      }
    }
  }
  if (gMode != 0u && haveLanded)
  {
    // Band split: carry the broad lighting/tone band unconditionally, but gate
    // the synthesised detail band by flow confidence. With full confidence this
    // is exactly lerp(e, n, alpha); when confidence drops the pixel falls back
    // to the same-surface low band instead of trailing detail.
    const float3 low = LowLandedEdit(p, n);
    const float3 highN = n - low;
    const float highConf = saturate(flowTrust * colorTrust);
    // Motion trail control: in real movement the carried high band is a
      // stale copy warped through an imperfect MV, while highN is the landed
      // target from the latest NR. Keep the static path identical (moveGate=0)
      // but let motion bias the carry frame toward the landed detail so old
      // edges fade instead of trailing behind the object.
      const float landShare = saturate(alpha * highConf + 0.55 * moveGate);
      if (reached)
      {
        const float3 highE = e - low;
        // Trust selects how much landed detail replaces carried detail; it must
        // NOT scale the whole high band to zero. Live motion logs show colorLow
        // 54-57% and gateLow 44-46% on a moving camera (real MV valid, mvMissing
        // <0.2%), so multiplying by highConf deleted the detail band on ~45% of
        // pixels on carry frames while the launch frame showed full fresh edit:
        // that is the 2-frame motion detail flicker. Keep the carried high band
        // as the fallback and blend toward landed detail by alpha * highConf,
        // plus a motion-only bias toward landed detail to suppress residual trail.
        e = low + lerp(highE, highN, landShare);
      }
      else
      {
        e = low + highN * landShare;
        reached = true;
      }
  }

  // In motion a reuse frame whose landed edit cannot be reached used to drop
  // the pixel straight to raw base. Since the next capture frame shows the full
  // fresh edit, every landed miss flipped NR -> raw -> NR every cadence, which
  // is the visible 2-frame motion flicker. The carried edit is already gated by
  // depth + photometric weight while sampling gCarry (not a screen-space
  // borrow), so keep it when `reached`; only an unreachable history stays raw.
  if (gMode != 0u && !haveLanded && motionPxLen >= 1.0)
  {
    if (statSample) InterlockedAdd(gsLandMiss, 1u);
    if (!reached) e = float3(0.0, 0.0, 0.0);
    reached = true;
  }

  // On a launch frame the in-flight warp starts here.
  if (gMode == 0u) warp = float4(0.0, 0.0, curD, 1.0);

  )SHADER"
R"SHADER(
  // Newly revealed surfaces: rings 2..32 px, eight directions, same depth.
  if (!reached && gHistory != 0u && motionPxLen < 1.0)
  {
    const float2 pos = float2(p) + mvPx;
    const float fillTol = 2.0 * gDepthTol * max(abs(curD), 1e-4);
    static const int kRing[5] = {2, 4, 8, 16, 32};
    static const int2 kDir[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
                                 int2(1, 1), int2(1, -1), int2(-1, 1), int2(-1, -1)};
    [loop] for (uint r = 0; r < 5; ++r)
    {
      float3 acc = float3(0.0, 0.0, 0.0);
      float3 wacc = float3(0.0, 0.0, 0.0), wlacc = float3(0.0, 0.0, 0.0);
      float cnt = 0.0, wcnt = 0.0, wlcnt = 0.0;
      [unroll] for (int k = 0; k < 8; ++k)
      {
        const int2 t = clamp(int2(round(pos)) + kDir[k] * kRing[r], int2(0, 0), last);
        const float4 hv = gCarry.Load(int3(t, 0));
        if (hv.a >= 0.0 && (gDepthValid == 0u || abs(StoredDepth(hv.a) - curD) <= fillTol))
        {
          acc += hv.rgb; cnt += 1.0;
          const float4 wp = gWarp.Load(int3(t, 0));
          if (wp.w > 0.5) { wacc += float3(float2(t) + wp.xy, wp.z); wcnt += 1.0; }
          const float4 wl = gWarpL.Load(int3(t, 0));
          if (wl.w > 0.5) { wlacc += float3(float2(t) + wl.xy, wl.z); wlcnt += 1.0; }
        }
      }
      if (cnt > 0.0)
      {
        e = acc / cnt; reached = true;
        if (wcnt > 0.0) warp = float4(wacc.xy / wcnt - float2(p), wacc.z / wcnt, 1.0);
        if (wlcnt > 0.0) warpL = float4(wlacc.xy / wlcnt - float2(p), wlacc.z / wlcnt, 1.0);
        break;
      }
    }
  }

  // Launch: compute the new landed edit = log2(neural / base), with Prism's
  // narrow-band Steady against the carried edit, and save it for next frame.
  if (gMode == 0u)
  {
    const float3 neural = Dec(max(gNeural.Load(int3(p, 0)).rgb, 0.0));
    const float by = Luma(base), ny = Luma(neural);
    const float ok = (by > 8.0 / 512.0 && ny < 0.05 * by) ? 0.0 : 1.0;
    float3 ne = clamp(log2(max(neural, 1.0 / 512.0) / max(base, 1.0 / 512.0)), -3.0, 3.0);
    if (ok < 0.5) ne = float3(0.0, 0.0, 0.0);

    // Despeckle: bound this fresh edit's luma to its eight neighbours (+0.1 stop).
    float3 nlo = float3(1e9, 1e9, 1e9), nhi = float3(-1e9, -1e9, -1e9);
    float lmin = 1e9, lmax = -1e9;
    int nvalid = 0;
    [unroll] for (int yy = -1; yy <= 1; ++yy)
    {
      [unroll] for (int xx = -1; xx <= 1; ++xx)
      {
        if (xx == 0 && yy == 0) continue;
        bool okq = false;
        const float3 qe = FreshEditAt(ClampPx(p + int2(xx, yy)), okq);
        if (okq)
        {
          nlo = min(nlo, qe); nhi = max(nhi, qe);
          const float ql = dot(qe, float3(0.2126, 0.7152, 0.0722));
          lmin = min(lmin, ql); lmax = max(lmax, ql);
          ++nvalid;
        }
      }
    }
    if (nvalid > 0)
    {
      const float l = dot(ne, float3(0.2126, 0.7152, 0.0722));
      const float lc = clamp(l, lmin - 0.1, lmax + 0.1);
      ne += (lc - l);
      // Variance clipping: clamp the carried history to the current
      // neighbourhood's edit range before admitting the fresh answer.
      if (reached) e = clamp(e, nlo - 0.1, nhi + 0.1);
    }
    if (gHistory != 0u && gSteadyW > 0.0)
    {
      const float2 pos = float2(p) + mvPx;
      const int2 b = int2(floor(pos));
      const float2 f = pos - float2(b);
      float3 h = float3(0.0, 0.0, 0.0);
      float ws = 0.0;
      [unroll] for (int j = 0; j <= 1; ++j)
      {
        [unroll] for (int i = 0; i <= 1; ++i)
        {
          const int2 t = clamp(b + int2(i, j), int2(0, 0), last);
          const float4 hv = gCarry.Load(int3(t, 0));
          const float wt = (i ? f.x : 1.0 - f.x) * (j ? f.y : 1.0 - f.y) *
              ((hv.a >= 0.0 && (gDepthValid == 0u || abs(StoredDepth(hv.a) - curD) <= tol)) ? 1.0 : 0.0);
          h += hv.rgb * wt; ws += wt;
        }
      }
      const bool inside = all(pos >= -0.5) && all(pos <= float2(last) + 0.5);
      if (inside && ws >= 0.5)
      {
        const float band = gSteadyBand + 0.15 * abs(Luma(ne));
        ne += clamp(h / max(ws, 1e-4) - ne, -band, band) * (gSteadyW * flowTrust * colorTrust * ws * steadyGuard);
      }
    }
    gOutLanded[p] = float4(ne, curD);
    // New NR frame emission: capture the full fresh edit and show it directly
    // on the capture frame. Do not hold part of it back for the reuse cycle to
    // accumulate via launchFresh/F5 Spread.
    const float launchTrust = saturate(flowTrust * colorTrust);
    const float launchFresh = 1.0;
    e = ne;
    reached = true;
  }

// DLSSNR-AMD display.comp-style temporal filter on the shown edit. Every
  // displayed frame (capture and carry alike) blends the edit with the previous
  // shown edit carried along the game/optical-flow vector, weighted 0.75 and
  // clipped around the new edit; depth/colour mismatch rejects the history.
  // 2K static profile: capture frames normally bypass this filter so motion
  // gets the full fresh NR result immediately. At rest that makes 1 of every
  // cadence3 frames unfiltered while the next 2 reuse frames are filtered -
  // visible 3-frame pumping on 2K (work=1690x950 keeps more NR noise than the
  // 4K work=1152x648 path). Keep the bypass for moving pixels, but run the
  // same display filter on capture frames for staticTrust pixels so all three
  // displayed steps use one consistent temporal filter.
  if (gHistory != 0u && (gMode != 0u || staticTrust))
  {
    const float2 hp = float2(p) + mvPx;
    const int2 hb = int2(floor(hp));
    const float2 hf = hp - float2(hb);
    float3 hist = float3(0.0, 0.0, 0.0);
    float hsum = 0.0;
    [unroll] for (int j = 0; j <= 1; ++j)
    {
      [unroll] for (int i = 0; i <= 1; ++i)
      {
        const int2 t = clamp(hb + int2(i, j), int2(0, 0), last);
        const float4 hv = gCarry.Load(int3(t, 0));
        const bool good = hv.a >= 0.0 && (gDepthValid == 0u || abs(StoredDepth(hv.a) - curD) <= tol);
        const float wb = (i ? hf.x : 1.0 - hf.x) * (j ? hf.y : 1.0 - hf.y);
        if (good) { hist += hv.rgb * wb; hsum += wb; }
      }
    }
    const bool hinside = all(hp >= -0.5) && all(hp <= float2(last) + 0.5);
    if (hinside && hsum >= 0.5)
    {
      hist /= hsum;
      const float gate = saturate(flowTrust * colorTrust);
      // In motion the fresh launch edit already carries the stabiliser; the
      // 0.75 display filter would replay the previous frame a second time and
      // leave the exact cadence2 ghost FG then inherits. Fade it out with motion.
      // 2K static profile: its network work extent is smaller relative to the
      // display and residual sub-pixel noise is more visible after upscale;
      // strengthen the static-only display history weight from 0.75 to 0.95.
      // Moving pixels keep 0.75 so motion response is unchanged.
      const float histW = (gW < 3200u && staticTrust) ? 0.95f : 0.75f;
      const float w = histW * gate * steadyGuard;
      const float3 clipped = clamp(hist, e - 0.15, e + 0.15);
      e = lerp(e, clipped, w);
    }
  }  // gOutLanded keeps the full fresh `ne` stored right after it was computed:
      // the carry frame must take its own spread step toward that target.
      // Overwriting it with the launch frame's partial `e` made capture and
      // carry show the same image, freezing the edit for a whole cadence and
      // turning the update into a 2-frame step (visible motion flicker).

  // Static cadence lock output freeze removed: logs show staticZero covers
  // only ~43-62% of a static frame and changes window to window, so freezing
  // those pixels to gPrevOut while the rest follow the temporal filter leaves
  // a moving freeze boundary. StaticZero still zeroes motion and distrust;
  // every pixel now goes through the same launchFresh + band-split path.
  // A zero edit over the current base is still a valid carried state: keep its
  // depth valid so the next landing/carry frame can follow the identity warp
  // back to this launch frame and sample the landed edit. Marking it -1-curD
  // drops the warp too, so the landed edit is never reached and the picture
  // stays raw game colour forever after the first capture.
  const float dMark = curD;
  gOutCarry[p] = float4(e, dMark);
  gOutWarp[p] = warp;
  // Persist depth-only landed warp chains so the next landing frame can reach
  // the previous capture's landed edit even when wc/colorTrust was zero.
  gOutWarpL[p] = (gMode == 1u) ? warpDepth : ((gMode == 0u) ? warpPrevLanded : warpL);
  const float3 outLin = max(base * exp2(clamp(e, -3.0, 3.0)), 0.0);
  float3 outEnc = Enc(outLin);
  // 2K static output freeze: even with a fixed edit, 2K's upscaled base
  // flickers frame-to-frame and base*exp2(e) exposes it. staticZero now covers
  // ~96% on 2K, and staticLock additionally requires same-pixel luma identity,
  // so freeze only those strongly-static pixels to the exact previous output.
  // This is display-only: gOutCarry keeps converging, so leaving the lock
  // resumes from a current edit rather than a stale frame.
  if (staticLock && gHistory != 0u)
  {
    const float4 po = gPrevOut.Load(int3(p, 0));
    if (po.a >= 0.0 && (gDepthValid == 0u || abs(po.a - curD) <= tol))
      outEnc = po.rgb;
  }
  gOut[p] = float4(outEnc, 1.0);
  gOutPrev[p] = float4(outEnc, dMark);
  gOutLuma[p] = curLogL;
  // Adaptive cadence1 probe: average clipped real-MV length in pixels (0..16).
  // gShake is cleared before every Prism dispatch, so the readback is per frame.
  const uint shakeLocal = (uint)(min(max(rawMotionPxLen, 0.0), 16.0) * 64.0 + 0.5);
  if (shakeLocal != 0u) InterlockedAdd(gsShake, shakeLocal);
  }
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0u && gsShake != 0u) InterlockedAdd(gShake[0], gsShake);
  if (gi == 0u && (gsK != 0u || gsZ != 0u || gsF != 0u || gsN != 0u || gsFc != 0u || gsC != 0u || gsG != 0u ||
                   gsRawFc != 0u || gsMvMiss != 0u || gsFill != 0u || gsRepair != 0u || gsFlowFail != 0u ||
                   gsFlowTest != 0u || gsFlowConfHi != 0u || gsMvBad != 0u || gsFlowGood != 0u || gsLandMiss != 0u || gsPrevHit != 0u))
  {
    if (gsK != 0u) InterlockedAdd(gDrop[1], gsK);
    if (gsZ != 0u) InterlockedAdd(gDrop[2], gsZ);
    if (gsF != 0u) InterlockedAdd(gDrop[3], gsF);
    if (gsN != 0u) InterlockedAdd(gDrop[4], gsN);
    if (gsFc != 0u) InterlockedAdd(gDrop[5], gsFc);
    if (gsC != 0u) InterlockedAdd(gDrop[6], gsC);
    if (gsG != 0u) InterlockedAdd(gDrop[7], gsG);
    if (gsRawFc != 0u) InterlockedAdd(gDrop[8], gsRawFc);
    if (gsMvMiss != 0u) InterlockedAdd(gDrop[9], gsMvMiss);
    if (gsFill != 0u) InterlockedAdd(gDrop[10], gsFill);
    if (gsRepair != 0u) InterlockedAdd(gDrop[11], gsRepair);
    if (gsFlowFail != 0u) InterlockedAdd(gDrop[12], gsFlowFail);
    if (gsFlowTest != 0u) InterlockedAdd(gDrop[13], gsFlowTest);
    if (gsFlowConfHi != 0u) InterlockedAdd(gDrop[14], gsFlowConfHi);
    if (gsMvBad != 0u) InterlockedAdd(gDrop[15], gsMvBad);
    if (gsFlowGood != 0u) InterlockedAdd(gDrop[16], gsFlowGood);
    if (gsLandMiss != 0u) InterlockedAdd(gDrop[17], gsLandMiss);
    if (gsPrevHit != 0u) InterlockedAdd(gDrop[18], gsPrevHit);
  }
})SHADER";

// Lightweight cadence1 shake probe: average clipped real-MV length per frame.
// Runs only while temporary cadence1 is active so the scheduler keeps a fresh
// measurement and can leave cadence1 as soon as the shake calms down.
const char kShakeShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gBlend, gSteadyW, gSteadyBand, gFrameGap;
};
Texture2D<float4> gMotion : register(t0);
RWStructuredBuffer<uint> gShake : register(u0);
groupshared uint gsShake;
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
  if (gi == 0u) gsShake = 0u;
  GroupMemoryBarrierWithGroupSync();
  if (id.x < gW && id.y < gH)
  {
    const int2 mp = clamp(int2((float2(id.xy) + 0.5) / float2(gW, gH) * float2(gMW, gMH)),
                          int2(0, 0), int2(gMW, gMH) - int2(1, 1));
    const float2 mv = gMotion.Load(int3(mp, 0)).xy;
    const float px = length(mv * float2(gMvX, gMvY) / float2(gMW, gMH) * float2(gW, gH));
    const uint v = (uint)(min(max(px, 0.0), 16.0) * 64.0 + 0.5);
    if (v != 0u) InterlockedAdd(gsShake, v);
  }
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0u && gsShake != 0u) InterlockedAdd(gShake[0], gsShake);
})SHADER";

// Optical flow for the Prism reuse path (LumeniteFX Flow port, GPU1 compute):
// 1/8 luma -> /16 /32 /64 /128 box pyramid; coarse /128 ZMSAD seed search; per level
// upscale (10-candidate ZMSAD tournament + Lucas-Kanade subpixel) + bilateral median;
// LumeniteFX flow port, final field at full output resolution so Prism does not
// sample a nearest /4 bilinear-upsampled grid (removes 4-px subpixel snap).
const char kFlowLumaShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gSrc : register(t0);
RWTexture2D<float> gOutLuma : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  if (gMode == 0u)
  {
    if (gMW == gW && gMH == gH)
    {
      float4 v = max(gSrc.Load(int3(id.xy, 0)), 0.0);
      gOutLuma[id.xy] = dot(v.rgb, float3(0.2126, 0.7152, 0.0722));
      return;
    }
    int x0 = (int)(id.x * gW / gMW);
    int y0 = (int)(id.y * gH / gMH);
    int x1 = max(x0 + 1, (int)((id.x + 1u) * gW / gMW));
    int y1 = max(y0 + 1, (int)((id.y + 1u) * gH / gMH));
    float3 sum = float3(0.0, 0.0, 0.0);
    [unroll] for (int j = 0; j < 4; ++j)
    {
      [unroll] for (int i = 0; i < 4; ++i)
      {
        int2 p = int2(x0 + (x1 - x0) * i / 4, y0 + (y1 - y0) * j / 4);
        p = clamp(p, int2(0, 0), int2(gW, gH) - int2(1, 1));
        sum += max(gSrc.Load(int3(p, 0)).rgb, 0.0);
      }
    }
    float y = dot(sum * (1.0 / 16.0), float3(0.2126, 0.7152, 0.0722));
    gOutLuma[id.xy] = y;
  }
  else
  {
    int2 s = int2(id.x * 2u, id.y * 2u);
    int2 last = int2(gDW, gDH) - int2(1, 1);
    float a = gSrc.Load(int3(clamp(s, int2(0, 0), last), 0)).r;
    float b = gSrc.Load(int3(clamp(s + int2(1, 0), int2(0, 0), last), 0)).r;
    float c = gSrc.Load(int3(clamp(s + int2(0, 1), int2(0, 0), last), 0)).r;
    float d = gSrc.Load(int3(clamp(s + int2(1, 1), int2(0, 0), last), 0)).r;
    gOutLuma[id.xy] = (a + b + c + d) * 0.25;
  }
})SHADER";

const char kFlowCoarseShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float> gCurLuma : register(t0);
Texture2D<float> gPrevLuma : register(t1);
Texture2D<float2> gPrevFlow : register(t2);
Texture2D<float> gDepth : register(t3);
RWTexture2D<float2> gOut : register(u0);
float Ld(Texture2D<float> t, int2 p, int2 d)
{
  return t.Load(int3(clamp(p, int2(0, 0), d - int2(1, 1)), 0)).r;
}
float Zmsad(Texture2D<float> a, Texture2D<float> b, int2 pa, int2 pb, int2 da, int2 db)
{
  static const int2 off[9] = { int2(0,3), int2(0,1), int2(-3,0), int2(-1,0), int2(0,0), int2(1,0), int2(3,0), int2(0,-1), int2(0,-3) };
  float sa[9], sb[9];
  float ma = 0.0, mb = 0.0;
  [unroll] for (int i = 0; i < 9; ++i)
  {
    sa[i] = Ld(a, pa + off[i], da);
    sb[i] = Ld(b, pb + off[i], db);
    ma += sa[i]; mb += sb[i];
  }
  ma /= 9.0; mb /= 9.0;
  float e = 0.0;
  [unroll] for (int i = 0; i < 9; ++i) e += abs((sa[i] - ma) - (sb[i] - mb));
  return e / 9.0 + 1e-5;
}
float LinD(float d) { return gDepthInv != 0u ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }
float DepthW(int2 cf, int2 pf)
{
  if (gDepthValid == 0u) return 1.0;
  int2 last = int2(gW, gH) - int2(1, 1);
  float a = LinD(gDepth.Load(int3(clamp(cf, int2(0, 0), last), 0)).r);
  float b = LinD(gDepth.Load(int3(clamp(pf, int2(0, 0), last), 0)).r);
  float rel = abs(a - b) / max(min(a, b), 1e-7);
  return 1.0 - saturate((rel - gDepthTol) / max(gDepthTol, 1e-5));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  int2 dims = int2(gMW, gMH);
  if (gHistory == 0u) { gOut[ip] = float2(0.0, 0.0); return; }
  float2 dimsf = float2(gMW, gMH);
  float2 uv = (float2(ip) + 0.5) / dimsf;
  int pw = max(1, (int)gW), ph = max(1, (int)gH);
  int2 pp = clamp(int2(uv * float2(pw, ph)), int2(0, 0), int2(pw, ph) - int2(1, 1));
  float2 prevFull = gPrevFlow.Load(int3(pp, 0)).xy;
  float2 cell = float2(gW, gH) / dimsf;
  int2 seedPx = clamp(int2(round(prevFull / cell)), int2(-512, -512), int2(512, 512));
  float2 fcur = (float2(ip) + 0.5) * cell;
  float cZero = Zmsad(gCurLuma, gPrevLuma, ip, ip, dims, dims) * (1.0 + 3.0 * (1.0 - DepthW(int2(fcur), int2(fcur))));
  float2 fseed = (float2(ip + seedPx) + 0.5) * cell;
  float cPrev = Zmsad(gCurLuma, gPrevLuma, ip, ip + seedPx, dims, dims) * (1.0 + 3.0 * (1.0 - DepthW(int2(fcur), int2(fseed))));
  int2 seed = (cZero < cPrev) ? int2(0, 0) : seedPx;
  float minCost = min(cZero, cPrev);
  int2 best = (cZero < cPrev) ? int2(0, 0) : seedPx;
  // Wide coarse search: multi-scale refinement around the seed reaches +-15
  // coarse cells (+-1920 px at /128), versus +-3 cells (+-384 px) before.
  // Fast camera motion now lands inside the coarse candidate instead of
  // saturating the local search and dragging the carried edit behind it.
  static const int2 kDirs[8] = { int2(-1,-1), int2(0,-1), int2(1,-1), int2(-1,0), int2(1,0), int2(-1,1), int2(0,1), int2(1,1) };
  for (int step = 8; step >= 1; step >>= 1)
  {
    int2 base = best;
    float stageCost = minCost;
    int2 stageBest = best;
    [unroll] for (int k = 0; k < 8; ++k)
    {
      int2 d = base + kDirs[k] * step;
      int2 q = ip + d;
      if (q.x < 0 || q.y < 0 || q.x >= (int)gMW || q.y >= (int)gMH) continue;
      float2 fprev = (float2(ip + d) + 0.5) * cell;
      float cost = Zmsad(gCurLuma, gPrevLuma, ip, ip + d, dims, dims) * (1.0 + 3.0 * (1.0 - DepthW(int2(fcur), int2(fprev))));
      if (cost < stageCost) { stageCost = cost; stageBest = d; }
    }
    best = stageBest; minCost = stageCost;
  }
  int R = (int)gMvX; R = clamp(R, 1, 5);
  const int2 localBase = best;
  for (int y = -R; y <= R; ++y)
  {
    for (int x = -R; x <= R; ++x)
    {
      if (x == 0 && y == 0) continue;
      int2 d = localBase + int2(x, y);
      int2 q = ip + d;
      if (q.x < 0 || q.y < 0 || q.x >= (int)gMW || q.y >= (int)gMH) continue;
      float2 fprev = (float2(ip + d) + 0.5) * cell;
      float cost = Zmsad(gCurLuma, gPrevLuma, ip, ip + d, dims, dims) * (1.0 + 3.0 * (1.0 - DepthW(int2(fcur), int2(fprev))));
      if (cost < minCost) { minCost = cost; best = d; }
    }
  }
  gOut[ip] = float2(best) * cell;
})SHADER";

const char kFlowUpscaleShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float> gCurLuma : register(t0);
Texture2D<float> gPrevLuma : register(t1);
Texture2D<float2> gCoarse : register(t2);
Texture2D<float> gDepth : register(t3);
Texture2D<float2> gPrevFlow : register(t4);
RWTexture2D<float2> gOut : register(u0);
float Ld(Texture2D<float> t, int2 p, int2 d)
{
  return t.Load(int3(clamp(p, int2(0, 0), d - int2(1, 1)), 0)).r;
}
float BilS(Texture2D<float> t, float2 uv, int2 d)
{
  float2 u = uv * float2(d) - 0.5;
  int2 i0 = int2(floor(u));
  float2 w = saturate(u - float2(i0));
  float a = Ld(t, i0, d);
  float b = Ld(t, i0 + int2(1, 0), d);
  float c = Ld(t, i0 + int2(0, 1), d);
  float e = Ld(t, i0 + int2(1, 1), d);
  return lerp(lerp(a, b, w.x), lerp(c, e, w.x), w.y);
}
float Zmsad(Texture2D<float> a, Texture2D<float> b, int2 pa, int2 pb, int2 da, int2 db)
{
  static const int2 off[9] = { int2(0,3), int2(0,1), int2(-3,0), int2(-1,0), int2(0,0), int2(1,0), int2(3,0), int2(0,-1), int2(0,-3) };
  float sa[9], sb[9];
  float ma = 0.0, mb = 0.0;
  [unroll] for (int i = 0; i < 9; ++i)
  {
    sa[i] = Ld(a, pa + off[i], da);
    sb[i] = Ld(b, pb + off[i], db);
    ma += sa[i]; mb += sb[i];
  }
  ma /= 9.0; mb /= 9.0;
  float e = 0.0;
  [unroll] for (int i = 0; i < 9; ++i) e += abs((sa[i] - ma) - (sb[i] - mb));
  return e / 9.0 + 1e-5;
}
float LinD(float d) { return gDepthInv != 0u ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }
float DepthW(int2 cf, int2 pf)
{
  if (gDepthValid == 0u) return 1.0;
  int2 last = int2(gW, gH) - int2(1, 1);
  float a = LinD(gDepth.Load(int3(clamp(cf, int2(0, 0), last), 0)).r);
  float b = LinD(gDepth.Load(int3(clamp(pf, int2(0, 0), last), 0)).r);
  float rel = abs(a - b) / max(min(a, b), 1e-7);
  return 1.0 - saturate((rel - gDepthTol) / max(gDepthTol, 1e-5));
}
float InsideAxis(float coordinate, float margin)
{
  return abs(coordinate - 0.5) <= 0.5 - margin ? 1.0 : 0.0;
}
float2 LKEigen(float3 m, out float2 axis)
{
  float halfSum = 0.5 * (m.x + m.y);
  float radius  = sqrt(0.25 * (m.x - m.y) * (m.x - m.y) + m.z * m.z);
  float across  = m.x - m.y;
  float angle   = 0.5 * atan2(2.0 * m.z, (across == 0.0 && m.z == 0.0) ? 1.0 : across);
  axis = float2(cos(angle), sin(angle));
  return float2(halfSum + radius, halfSum - radius);
}
float2 LKStep(float2 uv, float2 texel, float2 flow, float2 anchor, float priorWeight, int iterations, int2 dims)
{
  static const int window = 6;
  static const int size = 8;
  static const float LK_SIGMA = 2.0;
  static const float LK_BORDER = 2.0;
  static const float LK_FLOOR = 0.0000007;
  float middle = 0.5 * float(window + 1);
  float2 texels = flow / texel;
  float2 shift = -0.5 * (texels - round(texels)) * texel;
  float values[64];
  [unroll] for (int k = 0; k < 64; ++k)
    values[k] = BilS(gCurLuma, uv + shift + (float2(k % size, k / size) - 0.5 * float(size - 1)) * texel, dims);
  float sampleWeight[36];
  [unroll] for (int j = 1; j <= window; ++j)
  {
    [unroll] for (int i = 1; i <= window; ++i)
    {
      float2 offset = float2(i, j) - middle;
      float2 at = uv + shift + offset * texel;
      sampleWeight[(j - 1) * window + i - 1] = exp(-dot(offset, offset) / (2.0 * LK_SIGMA * LK_SIGMA))
        * InsideAxis(at.x, texel.x * LK_BORDER) * InsideAxis(at.y, texel.y * LK_BORDER);
    }
  }
  float weightSum = 0.0;
  float2 gradientMean = float2(0.0, 0.0);
  float3 tensor = float3(0.0, 0.0, 0.0);
  [unroll] for (int j = 1; j <= window; ++j)
  {
    [unroll] for (int i = 1; i <= window; ++i)
    {
      float weight = sampleWeight[(j - 1) * window + i - 1];
      float2 gradient = 0.5 * float2(values[j * size + i + 1] - values[j * size + i - 1],
                                     values[(j + 1) * size + i] - values[(j - 1) * size + i]);
      weightSum += weight;
      gradientMean += weight * gradient;
      tensor += weight * float3(gradient * gradient, gradient.x * gradient.y);
    }
  }
  weightSum = max(weightSum, 1e-6);
  gradientMean /= weightSum;
  tensor = tensor / weightSum - float3(gradientMean * gradientMean, gradientMean.x * gradientMean.y);
  float2 axis;
  float2 strength = max(LKEigen(tensor, axis), 0.0);
  float2 axis2 = float2(-axis.y, axis.x);
  float prior = priorWeight * strength.x + LK_FLOOR;
  float2 dataShare = strength / (strength + prior);
  float2 position = flow / texel;
  float2 target = anchor / texel;
  [loop] for (int n = 0; n < iterations; ++n)
  {
    float insideX[6], insideY[6];
    [unroll] for (int k = 1; k <= window; ++k)
    {
      float2 at = uv + shift + (position + (float(k) - middle)) * texel;
      insideX[k - 1] = InsideAxis(at.x, texel.x * LK_BORDER);
      insideY[k - 1] = InsideAxis(at.y, texel.y * LK_BORDER);
    }
    float2 slope = float2(0.0, 0.0);
    float sampleSum = 0.0;
    [unroll] for (int j = 1; j <= window; ++j)
    {
      [unroll] for (int i = 1; i <= window; ++i)
      {
        float2 offset = float2(i, j) - middle;
        float2 prevUV = uv + shift + (position + offset) * texel;
        float weight = sampleWeight[(j - 1) * window + i - 1] * insideX[i - 1] * insideY[j - 1];
        float2 gradient = 0.5 * float2(values[j * size + i + 1] - values[j * size + i - 1],
                                       values[(j + 1) * size + i] - values[(j - 1) * size + i]) - gradientMean;
        float error = BilS(gPrevLuma, prevUV, dims) - values[j * size + i];
        slope += weight * gradient * error;
        sampleSum += weight;
      }
    }
    slope /= max(sampleSum, 1e-6);
    float2 dataStep = clamp(float2(dot(slope, axis), dot(slope, axis2)) / max(strength, 1e-12), -1.0, 1.0);
    float2 priorStep = float2(dot(position - target, axis), dot(position - target, axis2));
    float2 delta = lerp(priorStep, dataStep, dataShare);
    position -= delta.x * axis + delta.y * axis2;
  }
  return position * texel;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  if (gHistory == 0u) { gOut[ip] = float2(0.0, 0.0); return; }
  int2 dims = int2(gMW, gMH);
  float2 texel = 1.0 / float2(gMW, gMH);
  float2 uv = (float2(ip) + 0.5) * texel;
  int2 cdim = int2(gDW, gDH);
  int2 c0 = clamp(int2(floor(uv * float2(cdim))), int2(0, 0), cdim - int2(1, 1));
  float2 cand[10];
  cand[0] = gCoarse.Load(int3(c0, 0)).xy;
  cand[1] = gCoarse.Load(int3(clamp(c0 + int2(0, -1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[2] = gCoarse.Load(int3(clamp(c0 + int2(0,  1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[3] = gCoarse.Load(int3(clamp(c0 + int2(-1, 0), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[4] = gCoarse.Load(int3(clamp(c0 + int2( 1, 0), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[5] = gCoarse.Load(int3(clamp(c0 + int2(-1, -1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[6] = gCoarse.Load(int3(clamp(c0 + int2( 1, -1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[7] = gCoarse.Load(int3(clamp(c0 + int2(-1,  1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  cand[8] = gCoarse.Load(int3(clamp(c0 + int2( 1,  1), int2(0, 0), cdim - int2(1, 1)), 0)).xy;
  int pw = max(1, (int)gW), ph = max(1, (int)gH);
  int2 pp = clamp(int2(uv * float2(pw, ph)), int2(0, 0), int2(pw, ph) - int2(1, 1));
  cand[9] = gPrevFlow.Load(int3(pp, 0)).xy;
  float2 cell = float2(gW, gH) / float2(gMW, gMH);
  float2 fcur = (float2(ip) + 0.5) * cell;
  float minCost = 1e9;
  float2 best = cand[0];
  [unroll] for (int i = 0; i < 10; ++i)
  {
    int2 d = int2(round(cand[i] / cell));
    float2 fprev = (float2(ip + d) + 0.5) * cell;
    float cost = Zmsad(gCurLuma, gPrevLuma, ip, ip + d, dims, dims) * (1.0 + 3.0 * (1.0 - DepthW(int2(fcur), int2(fprev))));
    if (cost < minCost) { minCost = cost; best = cand[i]; }
  }
  float2 flowUv = best / float2(gW, gH);
  float2 refined = LKStep(uv, texel, flowUv, flowUv, 0.02, 2, dims);
  gOut[ip] = refined * float2(gW, gH);
})SHADER";

const char kFlowMedianShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float2> gFlow : register(t0);
Texture2D<float> gCurLuma : register(t1);
RWTexture2D<float2> gOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  int2 last = int2(gMW, gMH) - int2(1, 1);
  float lc = gCurLuma.Load(int3(clamp(ip, int2(0, 0), last), 0)).r;
  static const int2 D3[9] = {
    int2(-1,-1), int2(0,-1), int2(1,-1),
    int2(-1, 0), int2(0, 0), int2(1, 0),
    int2(-1, 1), int2(0, 1), int2(1, 1)
  };
  float2 v[9];
  uint validCount = 0;
  [unroll] for (int i = 0; i < 9; ++i)
  {
    int2 p = clamp(ip + D3[i], int2(0, 0), last);
    float ls = gCurLuma.Load(int3(p, 0)).r;
    bool ok = abs(lc - ls) <= 0.05;
    v[i] = ok ? gFlow.Load(int3(p, 0)).xy : float2(1e38, 1e38);
    validCount += ok ? 1u : 0u;
  }
  if (validCount < 3u) { gOut[ip] = gFlow.Load(int3(ip, 0)).xy; return; }
  [unroll] for (int k = 0; k < 5; ++k)
    [unroll] for (int j = 7; j >= k; --j)
    {
      float2 a = v[j];
      float2 b = v[j + 1];
      v[j] = min(a, b);
      v[j + 1] = max(a, b);
    }
  uint mid = validCount / 2u;
  float2 r = v[0];
  if (mid == 1u) r = v[1];
  if (mid == 2u) r = v[2];
  if (mid == 3u) r = v[3];
  if (mid == 4u) r = v[4];
  gOut[ip] = r;
})SHADER";

const char kFlowConfidenceShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float> gCurLuma : register(t0);
Texture2D<float> gPrevLuma : register(t1);
Texture2D<float2> gFlow : register(t2);
Texture2D<float> gPrevConf : register(t3);
RWTexture2D<float> gOut : register(u0);
float BilPrev(float2 uv, int2 d)
{
  float2 fp = uv * float2(d) - 0.5;
  int2 i0 = int2(floor(fp));
  float2 f = saturate(fp - float2(i0));
  int2 last = d - int2(1, 1);
  float a = gPrevLuma.Load(int3(clamp(i0, int2(0, 0), last), 0)).r;
  float b = gPrevLuma.Load(int3(clamp(i0 + int2(1, 0), int2(0, 0), last), 0)).r;
  float c = gPrevLuma.Load(int3(clamp(i0 + int2(0, 1), int2(0, 0), last), 0)).r;
  float e = gPrevLuma.Load(int3(clamp(i0 + int2(1, 1), int2(0, 0), last), 0)).r;
  return lerp(lerp(a, b, f.x), lerp(c, e, f.x), f.y);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  int2 dims = int2(gMW, gMH);
  int2 last = dims - int2(1, 1);
  if (gHistory == 0u) { gOut[ip] = 0.0; return; }
  float2 uv = (float2(ip) + 0.5) / float2(dims);
  float2 flowPx = gFlow.Load(int3(ip, 0)).xy;
  float2 prevUV = uv + flowPx / float2(gW, gH);
  if (prevUV.x < 0.0 || prevUV.y < 0.0 || prevUV.x > 1.0 || prevUV.y > 1.0) { gOut[ip] = 0.0; return; }
  int2 pip = clamp(int2(floor(prevUV * float2(dims))), int2(0, 0), last);
  static const int2 offs[5] = { int2(0,1), int2(-1,0), int2(0,0), int2(1,0), int2(0,-1) };
  float sumX = 0.0, sumX2 = 0.0, sumY = 0.0, sumY2 = 0.0, patchErr = 0.0;
  // Patch comparison aligned to the sub-pixel flow endpoint. The old path
  // compared the current 5-tap mean against a single bilinear previous sample
  // and a floor-aligned variance, which admitted wrong matches on fast edges.
  [unroll] for (int i = 0; i < 5; ++i)
  {
    float vc = gCurLuma.Load(int3(clamp(ip + offs[i], int2(0, 0), last), 0)).r;
    float2 puv = prevUV + float2(offs[i]) / float2(dims);
    float vp = BilPrev(puv, dims);
    sumX += vc; sumX2 += vc * vc;
    sumY += vp; sumY2 += vp * vp;
    patchErr += abs(vc - vp);
  }
  float varC = max(0.0, sumX2 / 5.0 - (sumX / 5.0) * (sumX / 5.0));
  float varP = max(0.0, sumY2 / 5.0 - (sumY / 5.0) * (sumY / 5.0));
  float patternConf = 1.0 - saturate(abs(sqrt(varC) - sqrt(varP)) / (sqrt(varC) + 0.01));
  float2 fN = gFlow.Load(int3(clamp(ip + int2(0, -1), int2(0, 0), last), 0)).xy;
  float2 fS = gFlow.Load(int3(clamp(ip + int2(0,  1), int2(0, 0), last), 0)).xy;
  float2 fE = gFlow.Load(int3(clamp(ip + int2( 1, 0), int2(0, 0), last), 0)).xy;
  float2 fW = gFlow.Load(int3(clamp(ip + int2(-1, 0), int2(0, 0), last), 0)).xy;
  float2 avgN = (fN + fS + fE + fW) * 0.25;
  float magPx = length(flowPx);
  float spatialDiff = length(flowPx - avgN);
  float spatialThreshold = magPx * 0.5 + 1.0;
  float spatialConf = saturate(1.0 - spatialDiff / (spatialThreshold + 1e-5));
  float lengthConf = (magPx <= 1.0) ? 1.0 : 1.0 / (magPx * 0.05 + 1.0);
  // Robust residual rejection: the 5-tap patch SAD must be small relative to
  // its local contrast, otherwise this flow is an occlusion/wrong match.
  float sad = patchErr / 5.0;
  float contrast = max(sqrt(varC), sqrt(varP));
  float residConf = saturate(1.0 - sad / (0.75 * contrast + 0.02));
  float currentConf = spatialConf * lengthConf * patternConf * residConf;
  float historyConf = gPrevConf.Load(int3(pip, 0)).r;
  // Fast-drop / slow-rise confidence filter: a bad match loses trust on the
  // frame it appears (alpha 1.0) instead of decaying at 0.5 per frame; trust
  // recovers slowly (0.1) once the match is good again.
  float alpha = (currentConf < historyConf) ? 1.0 : 0.1;
  gOut[ip] = lerp(historyConf, currentConf, alpha);
})SHADER";

const char kFlowRefineShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float2> gUp : register(t0);
Texture2D<float> gCur : register(t1);
Texture2D<float> gPrev : register(t2);
Texture2D<float> gDepth : register(t3);
RWTexture2D<float2> gOut : register(u0);
float LinD(float d) { return gDepthInv != 0u ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }
float BilP(float2 pos)
{
  float2 fp = pos - 0.5;
  int2 i0 = int2(floor(fp));
  float2 f = saturate(fp - float2(i0));
  int2 last = int2(gW, gH) - int2(1, 1);
  float a = gPrev.Load(int3(clamp(i0, int2(0,0), last), 0)).r;
  float b = gPrev.Load(int3(clamp(i0 + int2(1,0), int2(0,0), last), 0)).r;
  float c = gPrev.Load(int3(clamp(i0 + int2(0,1), int2(0,0), last), 0)).r;
  float e = gPrev.Load(int3(clamp(i0 + int2(1,1), int2(0,0), last), 0)).r;
  return lerp(lerp(a, b, f.x), lerp(c, e, f.x), f.y);
}
float CostAt(int2 ip, float2 cand)
{
  static const int2 o3[3] = { int2(0,0), int2(1,0), int2(0,1) };
  int2 last = int2(gW, gH) - int2(1, 1);
  float sad = 0.0;
  [unroll] for (int i = 0; i < 3; ++i)
  {
    int2 cp = clamp(ip + o3[i], int2(0,0), last);
    float a = gCur.Load(int3(cp, 0)).r;
    float b = BilP(float2(cp) + cand);
    sad += abs(a - b);
  }
  float pen = 1.0;
  if (gDepthValid != 0u)
  {
    float a = LinD(gDepth.Load(int3(clamp(ip, int2(0,0), last), 0)).r);
    int2 q = clamp(int2(round(float2(ip) + cand)), int2(0,0), last);
    float b = LinD(gDepth.Load(int3(q, 0)).r);
    float rel = abs(a - b) / max(min(a, b), 1e-7);
    pen = 1.0 + 4.0 * saturate((rel - gDepthTol) / max(gDepthTol, 1e-5));
  }
  return (sad / 3.0) * pen;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  float2 f = gUp.Load(int3(ip, 0)).xy;
  if (gHistory == 0u) { gOut[ip] = float2(0.0, 0.0); return; }
  f = clamp(f, float2(-512.0, -512.0), float2(512.0, 512.0));
  float bestC = CostAt(ip, f);
  float2 best = f;
  static const int2 dirs[4] = { int2(1,0), int2(-1,0), int2(0,1), int2(0,-1) };
  [unroll] for (int k = 0; k < 4; ++k)
  {
    float2 c = f + float2(dirs[k]);
    float cc = CostAt(ip, c);
    if (cc < bestC) { bestC = cc; best = c; }
  }
  // One full-resolution LK sub-pixel update around the best integer match.
  float2 pos = float2(ip) + best;
  float p0 = BilP(pos);
  float cur0 = gCur.Load(int3(ip, 0)).r;
  float gx = 0.5 * (BilP(pos + float2(1,0)) - BilP(pos - float2(1,0)));
  float gy = 0.5 * (BilP(pos + float2(0,1)) - BilP(pos - float2(0,1)));
  float den = gx * gx + gy * gy;
  if (den > 1e-4)
  {
    float2 df = clamp(-(p0 - cur0) * float2(gx, gy) / den, float2(-0.75,-0.75), float2(0.75,0.75));
    best += df;
  }
  float2 prevPos = float2(ip) + best;
  if (prevPos.x < 0.0 || prevPos.y < 0.0 || prevPos.x > (float)gW - 1.0 || prevPos.y > (float)gH - 1.0)
    best = f;
  gOut[ip] = best;
})SHADER";

const char kFlowFullConfShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float> gCurLuma : register(t0);
Texture2D<float> gPrevLuma : register(t1);
Texture2D<float2> gFlow : register(t2);
Texture2D<float> gDepth : register(t3);
Texture2D<float> gPrevConf : register(t4);
RWTexture2D<float> gOut : register(u0);
float BilPrev(float2 pos)
{
  float2 fp = pos - 0.5;
  int2 i0 = int2(floor(fp));
  float2 f = saturate(fp - float2(i0));
  int2 last = int2(gW, gH) - int2(1, 1);
  float a = gPrevLuma.Load(int3(clamp(i0, int2(0,0), last), 0)).r;
  float b = gPrevLuma.Load(int3(clamp(i0 + int2(1,0), int2(0,0), last), 0)).r;
  float c = gPrevLuma.Load(int3(clamp(i0 + int2(0,1), int2(0,0), last), 0)).r;
  float e = gPrevLuma.Load(int3(clamp(i0 + int2(1,1), int2(0,0), last), 0)).r;
  return lerp(lerp(a, b, f.x), lerp(c, e, f.x), f.y);
}
float LinD(float d) { return gDepthInv != 0u ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  if (gHistory == 0u) { gOut[ip] = 0.0; return; }
  int2 dims = int2(gW, gH);
  int2 last = dims - int2(1, 1);
  float2 flowPx = gFlow.Load(int3(ip, 0)).xy;
  float2 prevPos = float2(ip) + flowPx;
  if (prevPos.x < 0.0 || prevPos.y < 0.0 || prevPos.x > (float)gW - 1.0 || prevPos.y > (float)gH - 1.0)
  { gOut[ip] = 0.0; return; }
  static const int2 offs[5] = { int2(0,1), int2(-1,0), int2(0,0), int2(1,0), int2(0,-1) };
  float sumX = 0.0, sumX2 = 0.0, sumY = 0.0, sumY2 = 0.0, patchErr = 0.0;
  [unroll] for (int i = 0; i < 5; ++i)
  {
    float vc = gCurLuma.Load(int3(clamp(ip + offs[i], int2(0,0), last), 0)).r;
    float vp = BilPrev(prevPos + float2(offs[i]));
    sumX += vc; sumX2 += vc * vc;
    sumY += vp; sumY2 += vp * vp;
    patchErr += abs(vc - vp);
  }
  float varC = max(0.0, sumX2 / 5.0 - (sumX / 5.0) * (sumX / 5.0));
  float varP = max(0.0, sumY2 / 5.0 - (sumY / 5.0) * (sumY / 5.0));
  float patternConf = 1.0 - saturate(abs(sqrt(varC) - sqrt(varP)) / (sqrt(varC) + 0.01));
  float2 fN = gFlow.Load(int3(clamp(ip + int2(0,-1), int2(0,0), last), 0)).xy;
  float2 fS = gFlow.Load(int3(clamp(ip + int2(0, 1), int2(0,0), last), 0)).xy;
  float2 fE = gFlow.Load(int3(clamp(ip + int2( 1,0), int2(0,0), last), 0)).xy;
  float2 fW = gFlow.Load(int3(clamp(ip + int2(-1,0), int2(0,0), last), 0)).xy;
  float2 avgN = (fN + fS + fE + fW) * 0.25;
  float magPx = length(flowPx);
  float spatialDiff = length(flowPx - avgN);
  float spatialConf = saturate(1.0 - spatialDiff / (magPx * 0.5 + 1.0 + 1e-5));
  float lengthConf = (magPx <= 1.0) ? 1.0 : 1.0 / (magPx * 0.05 + 1.0);
  float sad = patchErr / 5.0;
  float contrast = max(sqrt(varC), sqrt(varP));
  float residConf = saturate(1.0 - sad / (0.75 * contrast + 0.02));
  float depthConf = 1.0;
  if (gDepthValid != 0u)
  {
    float a = LinD(gDepth.Load(int3(ip, 0)).r);
    int2 pq = clamp(int2(round(prevPos)), int2(0,0), last);
    float b = LinD(gDepth.Load(int3(pq, 0)).r);
    float rel = abs(a - b) / max(min(a, b), 1e-7);
    depthConf = 1.0 - saturate((rel - gDepthTol) / max(gDepthTol, 1e-5));
  }
  float currentConf = spatialConf * lengthConf * patternConf * residConf * depthConf;
  int2 pq = clamp(int2(round(prevPos)), int2(0,0), last);
  float historyConf = gPrevConf.Load(int3(pq, 0)).r;
  float alpha = (currentConf < historyConf) ? 1.0 : 0.1;
  gOut[ip] = lerp(historyConf, currentConf, alpha);
})SHADER";

const char kFlowATrousShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float2> gFlow : register(t0);
Texture2D<float> gConf : register(t1);
Texture2D<float> gCurLuma : register(t2);
Texture2D<float> gDepth : register(t3);
RWTexture2D<float2> gOut : register(u0);
float LinD(float d) { return gDepthInv != 0u ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  int2 ip = int2(id.xy);
  int2 dims = int2(gMW, gMH);
  int2 last = dims - int2(1, 1);
  int dilation = max(1, (int)gMvX);
  float2 uv = (float2(ip) + 0.5) / float2(dims);
  float centerLuma = gCurLuma.Load(int3(ip, 0)).r;
  float2 centerFlow = gFlow.Load(int3(ip, 0)).xy;
  float centerConf = max(gConf.Load(int3(ip, 0)).r, 0.01);
  float centerDepth = 0.0;
  int2 centerFull = int2(0, 0);
  if (gDepthValid != 0u)
  {
    int2 flast = int2(gW, gH) - int2(1, 1);
    centerFull = clamp(int2(uv * float2(gW, gH)), int2(0, 0), flast);
    centerDepth = LinD(gDepth.Load(int3(centerFull, 0)).r);
  }
  float2 sum = centerFlow * centerConf;
  float totalWeight = centerConf;
  static const int2 offs[8] = { int2(-1,-1), int2(0,-1), int2(1,-1), int2(-1,0), int2(1,0), int2(-1,1), int2(0,1), int2(1,1) };
  [unroll] for (int i = 0; i < 8; ++i)
  {
    int2 q = clamp(ip + offs[i] * dilation, int2(0, 0), last);
    float2 sFlow = gFlow.Load(int3(q, 0)).xy;
    float sConf = gConf.Load(int3(q, 0)).r;
    float confW = pow(max(sConf, 0.0), 3.0);
    float gate = 1.0;
    if (gDepthValid != 0u)
    {
      int2 flast = int2(gW, gH) - int2(1, 1);
      float2 quv = (float2(q) + 0.5) / float2(dims);
      int2 qf = clamp(int2(quv * float2(gW, gH)), int2(0, 0), flast);
      float sDepth = LinD(gDepth.Load(int3(qf, 0)).r);
      float rel = abs(centerDepth - sDepth) / max(min(centerDepth, sDepth), 1e-7);
      gate = (rel < gDepthTol) ? 1.0 : 0.0;
    }
    else
    {
      float2 dp = sFlow - centerFlow;
      float raw = exp2(-dot(dp, dp) / (0.25 + 1e-5));
      gate = lerp(1.0, raw, saturate(centerConf));
    }
    float sLuma = gCurLuma.Load(int3(q, 0)).r;
    float lumaW = saturate(1.0 - abs(centerLuma - sLuma) * 10.0);
    float w = confW * lumaW * gate;
    sum += sFlow * w;
    totalWeight += w;
  }
  gOut[ip] = sum / (totalWeight + 1e-5);
})SHADER";

const char kFlowFinalShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float2> gFlow8 : register(t0);
RWTexture2D<float2> gOut : register(u0);
float2 LdFlow(int2 p)
{
  return gFlow8.Load(int3(clamp(p, int2(0, 0), int2(gDW, gDH) - int2(1, 1)), 0)).xy;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  float2 uv = (float2(id.xy) + 0.5) / float2(gMW, gMH);
  float2 u = uv * float2(gDW, gDH) - 0.5;
  int2 i0 = int2(floor(u));
  float2 w = saturate(u - float2(i0));
  float2 a = LdFlow(i0);
  float2 b = LdFlow(i0 + int2(1, 0));
  float2 c = LdFlow(i0 + int2(0, 1));
  float2 d = LdFlow(i0 + int2(1, 1));
  gOut[id.xy] = lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y);
})SHADER";

void rel(IUnknown *p){ if(p) p->Release(); }
void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b){
    if(!r || a==b) return;
    D3D12_RESOURCE_BARRIER x{}; x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource=r;
    x.Transition.StateBefore=a; x.Transition.StateAfter=b; x.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(1,&x);
}
D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(unsigned parity,unsigned slot){
    D3D12_CPU_DESCRIPTOR_HANDLE h=g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr+=(SIZE_T)((parity&1u)*kSlots+slot)*g_inc; return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(unsigned parity,unsigned slot){
    D3D12_GPU_DESCRIPTOR_HANDLE h=g_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr+=(UINT64)((parity&1u)*kSlots+slot)*g_inc; return h;
}
void srv(unsigned p,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
    D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels=1;
    g_dev->CreateShaderResourceView(r,&d,cpu_slot(p,slot));
}
void uav(unsigned p,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(r,nullptr,&d,cpu_slot(p,kSrv+slot));
}
void uav_buffer(unsigned p,unsigned slot,ID3D12Resource *r){
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.Format=DXGI_FORMAT_UNKNOWN; d.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements=(UINT)(r->GetDesc().Width/4u); d.Buffer.StructureByteStride=4;
    g_dev->CreateUnorderedAccessView(r,nullptr,&d,cpu_slot(p,kSrv+slot));
}
D3D12_CPU_DESCRIPTOR_HANDLE fl_cpu_slot(unsigned grp,unsigned slot){
    D3D12_CPU_DESCRIPTOR_HANDLE h=g_fl_heap->GetCPUDescriptorHandleForHeapStart();
    unsigned g=((grp*2u+g_fl_grp_off)%kFlGroups);
    h.ptr+=(SIZE_T)(g*kSlots+slot)*g_inc; return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE fl_gpu_slot(unsigned grp,unsigned slot){
    D3D12_GPU_DESCRIPTOR_HANDLE h=g_fl_heap->GetGPUDescriptorHandleForHeapStart();
    unsigned g=((grp*2u+g_fl_grp_off)%kFlGroups);
    h.ptr+=(UINT64)(g*kSlots+slot)*g_inc; return h;
}
void fl_srv(unsigned grp,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
    D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels=1;
    g_dev->CreateShaderResourceView(r,&d,fl_cpu_slot(grp,slot));
}
void fl_uav(unsigned grp,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(r,nullptr,&d,fl_cpu_slot(grp,kSrv+slot));
}
HRESULT make_tex(unsigned w,unsigned h,DXGI_FORMAT fmt,ID3D12Resource **out){
    D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=w; d.Height=h;
    d.DepthOrArraySize=1; d.MipLevels=1; d.Format=fmt; d.SampleDesc.Count=1; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return g_dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(out));
}
HRESULT make_buffer(UINT64 bytes,ID3D12Resource **out){
    D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; d.Width=bytes; d.Height=1; d.DepthOrArraySize=1; d.MipLevels=1;
    d.Format=DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count=1; d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return g_dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(out));
}
HRESULT make_readback(UINT64 bytes,ID3D12Resource **out){
    D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; d.Width=bytes; d.Height=1; d.DepthOrArraySize=1; d.MipLevels=1;
    d.Format=DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count=1; d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags=D3D12_RESOURCE_FLAG_NONE;
    return g_dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(out));
}
bool compile_source(ID3DBlob **out,const char *src,const char *name){
    HMODULE mod=LoadLibraryW(L"d3dcompiler_47.dll"); if(!mod){ mgpu::diag::error("[MGPU][NRREUSE] D3DCompile unavailable; NR reuse stays OFF."); return false; }
    typedef HRESULT (WINAPI *PFN)(LPCVOID,SIZE_T,LPCSTR,const D3D_SHADER_MACRO*,ID3DInclude*,LPCSTR,LPCSTR,UINT,UINT,ID3DBlob**,ID3DBlob**);
    PFN fn=(PFN)GetProcAddress(mod,"D3DCompile");
    UINT flags=D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_OPTIMIZATION_LEVEL3;
    ID3DBlob *err=nullptr; HRESULT hr=fn?fn(src,strlen(src),name,nullptr,nullptr,"main","cs_5_0",flags,0,out,&err):E_FAIL;
    if(FAILED(hr)){
        char l[720]; snprintf(l,sizeof l,"[MGPU][NRREUSE] shader %s compile failed 0x%08X %s",name,(unsigned)hr,err?(const char*)err->GetBufferPointer():"");
        mgpu::diag::error(l); rel(err); return false;
    }
    rel(err); return true;
}
bool compile_shader(ID3DBlob **out){ return compile_source(out,kShader,"reuse_f5"); }
void ensure_srv(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,bool &flag){
    if(r && !flag){ barrier(cl,r,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); flag=true; }
}
void ensure_uav(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,bool &flag){
    if(r && flag){ barrier(cl,r,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS); flag=false; }
}
void dispatch_xy(ID3D12GraphicsCommandList *cl,unsigned p,const consts_t &c,unsigned du,unsigned dv){
    ID3D12DescriptorHeap *heaps[1]={g_heap}; cl->SetDescriptorHeaps(1,heaps);
    if(c.mode<=1u && g_drop){
        const UINT z[4]={0u,0u,0u,0u};
        cl->ClearUnorderedAccessViewUint(gpu_slot(p,kSrv+4u),cpu_slot(p,kSrv+4u),g_drop,z,0,nullptr);
    }
    cl->SetComputeRootSignature(g_rs); cl->SetPipelineState(g_pso);
    cl->SetComputeRoot32BitConstants(0,20,&c,0);
    cl->SetComputeRootDescriptorTable(1,gpu_slot(p,0));
    cl->Dispatch((du+7u)/8u,(dv+7u)/8u,1u);
    if(c.mode<=1u && g_drop && g_drop_rb){
        barrier(cl,g_drop,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_drop_rb,0,g_drop,0,80);
        barrier(cl,g_drop,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}
void dispatch(ID3D12GraphicsCommandList *cl,unsigned p,const consts_t &c){ dispatch_xy(cl,p,c,g_w,g_h); }
void dispatch_prism(ID3D12GraphicsCommandList *cl,unsigned p,const consts_t &c){
    ID3D12DescriptorHeap *heaps[1]={g_heap}; cl->SetDescriptorHeaps(1,heaps);
    if(g_shake){
        const UINT z[4]={0u,0u,0u,0u};
        cl->ClearUnorderedAccessViewUint(gpu_slot(p,kSrv+9u),cpu_slot(p,kSrv+9u),g_shake,z,0,nullptr);
    }
    if(g_drop && g_drop_reset){
        const UINT z[4]={0u,0u,0u,0u};
        cl->ClearUnorderedAccessViewUint(gpu_slot(p,kSrv+5u),cpu_slot(p,kSrv+5u),g_drop,z,0,nullptr);
        g_drop_reset=false;
    }
    cl->SetComputeRootSignature(g_rs); cl->SetPipelineState(g_pso_prism);
    cl->SetComputeRoot32BitConstants(0,20,&c,0);
    cl->SetComputeRootDescriptorTable(1,gpu_slot(p,0));
    cl->Dispatch((g_w+7u)/8u,(g_h+7u)/8u,1u);
    if(g_drop && g_drop_rb){
        barrier(cl,g_drop,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_drop_rb,0,g_drop,0,80);
        barrier(cl,g_drop,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if(g_shake && g_shake_rb){
        barrier(cl,g_shake,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_shake_rb,0,g_shake,0,4);
        barrier(cl,g_shake,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}
void read_drop_stats(unsigned &kpx,unsigned &zpx,unsigned &fpx,unsigned &npx,unsigned &fcpx,unsigned &cpx,unsigned &gpx,
                     unsigned &rfpx,unsigned &mmpx,unsigned &flpx,unsigned &rrpx,unsigned &ffpx,
                     unsigned &ftpx,unsigned &fhpx,unsigned &mbpx,unsigned &fgpx,unsigned &lmpx,unsigned &phpx){
    kpx=zpx=fpx=npx=fcpx=cpx=gpx=rfpx=mmpx=flpx=rrpx=ffpx=ftpx=fhpx=mbpx=fgpx=lmpx=phpx=0u;
    if(!g_drop_rb) return;
    void *ptr=nullptr;
    if(SUCCEEDED(g_drop_rb->Map(0,nullptr,&ptr)) && ptr){
        const unsigned *u=reinterpret_cast<const unsigned*>(ptr);
        kpx=u[1]; zpx=u[2]; fpx=u[3];
        npx=u[4]; fcpx=u[5]; cpx=u[6]; gpx=u[7];
        rfpx=u[8]; mmpx=u[9]; flpx=u[10]; rrpx=u[11]; ffpx=u[12];
        ftpx=u[13]; fhpx=u[14]; mbpx=u[15]; fgpx=u[16]; lmpx=u[17]; phpx=u[18];
        g_drop_rb->Unmap(0,nullptr);
    }
}
void dispatch_flow(ID3D12GraphicsCommandList *cl,unsigned grp,ID3D12PipelineState *pso,const consts_t &c,unsigned du,unsigned dv){
    ID3D12DescriptorHeap *heaps[1]={g_fl_heap}; cl->SetDescriptorHeaps(1,heaps);
    cl->SetComputeRootSignature(g_rs); cl->SetPipelineState(pso);
    cl->SetComputeRoot32BitConstants(0,20,&c,0);
    cl->SetComputeRootDescriptorTable(1,fl_gpu_slot(grp,0));
    cl->Dispatch((du+7u)/8u,(dv+7u)/8u,1u);
}
void flow_to_srv(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,unsigned char &st){
    if(r && st==0){ barrier(cl,r,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); st=1; }
}
void flow_to_uav(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,unsigned char &st){
    if(r && st==1){ barrier(cl,r,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS); st=0; }
}
ID3D12Resource *flow_update(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *depth,bool depth_inverted){
    if(!cl||!base||!g_fl_heap||!g_pso_fl_luma||!g_pso_fl_coarse||!g_pso_fl_up||!g_pso_fl_med||!g_pso_fl_conf||!g_pso_fl_atr||!g_pso_fl_fin||!g_pso_fl_ref||!g_pso_fl_fconf||!g_fl_luma[0][0]||!g_flow_out[0]||!g_flow_conf[0]||!g_fl_fullLuma[0]||!g_flow_conf_full[0]||!g_fl_upfull) return nullptr;
    enum { FG_LUMA=0, FG_DOWN0=1, FG_COARSE=5, FG_UP0=6, FG_MED0=11, FG_CONF=15, FG_ATR_A=16, FG_ATR_B=17, FG_FINAL=18, FG_CLR_OUT=19, FG_CLR_CONF=20, FG_LUMA_FULL=21, FG_REFINE=22, FG_FCONF=23 };
    const unsigned newL=1u-g_fl_cur_luma, prevL=g_fl_cur_luma;
    const unsigned newO=1u-g_fl_cur_out, prevO=g_fl_cur_out;
    g_fl_grp_off=newL;
    D3D12_RESOURCE_DESC dd{}; if(depth) dd=depth->GetDesc();
    const bool depth_ok=depth&&(dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT)&&dd.Width!=0;
    ID3D12Resource *dres=depth_ok?depth:base;
    const DXGI_FORMAT dfmt=depth_ok?dd.Format:g_fmt;
    // 1. current luma /8 direct, then downsample chain /16 /32 /64 /128.
    flow_to_uav(cl,g_fl_luma[newL][4],g_st_luma[newL][4]);
    fl_srv(FG_LUMA,0,base,g_fmt); fl_uav(FG_LUMA,0,g_fl_luma[newL][4],DXGI_FORMAT_R32_FLOAT);
    consts_t c0{}; c0.w=g_w; c0.h=g_h; c0.mw=g_fl_lw[4]; c0.mh=g_fl_lh[4]; c0.mode=0u;
    dispatch_flow(cl,FG_LUMA,g_pso_fl_luma,c0,g_fl_lw[4],g_fl_lh[4]);
    flow_to_srv(cl,g_fl_luma[newL][4],g_st_luma[newL][4]);
    // 1b. Full-resolution current luma for refinement / full-res confidence.
    flow_to_uav(cl,g_fl_fullLuma[newL],g_st_full_luma[newL]);
    fl_srv(FG_LUMA_FULL,0,base,g_fmt); fl_uav(FG_LUMA_FULL,0,g_fl_fullLuma[newL],DXGI_FORMAT_R32_FLOAT);
    consts_t cf0{}; cf0.w=g_w; cf0.h=g_h; cf0.mw=g_w; cf0.mh=g_h; cf0.mode=0u;
    dispatch_flow(cl,FG_LUMA_FULL,g_pso_fl_luma,cf0,g_w,g_h);
    flow_to_srv(cl,g_fl_fullLuma[newL],g_st_full_luma[newL]);
    for(int src=4;src>=1;--src){
        const int tgt=src-1; const unsigned grp=FG_DOWN0+(unsigned)(4-src);
        flow_to_uav(cl,g_fl_luma[newL][tgt],g_st_luma[newL][tgt]);
        fl_srv(grp,0,g_fl_luma[newL][src],DXGI_FORMAT_R32_FLOAT);
        fl_uav(grp,0,g_fl_luma[newL][tgt],DXGI_FORMAT_R32_FLOAT);
        consts_t d{}; d.w=g_w; d.h=g_h; d.mw=g_fl_lw[tgt]; d.mh=g_fl_lh[tgt];
        d.dw=g_fl_lw[src]; d.dh=g_fl_lh[src]; d.mode=1u;
        dispatch_flow(cl,grp,g_pso_fl_luma,d,g_fl_lw[tgt],g_fl_lh[tgt]);
        flow_to_srv(cl,g_fl_luma[newL][tgt],g_st_luma[newL][tgt]);
    }
    if(!g_fl_have_prev){
        const float z[4]={0.0f,0.0f,0.0f,0.0f};
        flow_to_uav(cl,g_flow_out[newO],g_st_out[newO]);
        fl_uav(FG_CLR_OUT,0,g_flow_out[newO],DXGI_FORMAT_R32G32_FLOAT);
        cl->ClearUnorderedAccessViewFloat(fl_gpu_slot(FG_CLR_OUT,kSrv+0),fl_cpu_slot(FG_CLR_OUT,kSrv+0),g_flow_out[newO],z,0,nullptr);
        flow_to_srv(cl,g_flow_out[newO],g_st_out[newO]);
        flow_to_uav(cl,g_flow_conf[newO],g_st_conf[newO]);
        fl_uav(FG_CLR_CONF,0,g_flow_conf[newO],DXGI_FORMAT_R32_FLOAT);
        cl->ClearUnorderedAccessViewFloat(fl_gpu_slot(FG_CLR_CONF,kSrv+0),fl_cpu_slot(FG_CLR_CONF,kSrv+0),g_flow_conf[newO],z,0,nullptr);
        flow_to_srv(cl,g_flow_conf[newO],g_st_conf[newO]);
        flow_to_uav(cl,g_flow_conf_full[newO],g_st_conf_full[newO]);
        fl_uav(FG_FCONF,0,g_flow_conf_full[newO],DXGI_FORMAT_R32_FLOAT);
        cl->ClearUnorderedAccessViewFloat(fl_gpu_slot(FG_FCONF,kSrv+0),fl_cpu_slot(FG_FCONF,kSrv+0),g_flow_conf_full[newO],z,0,nullptr);
        flow_to_srv(cl,g_flow_conf_full[newO],g_st_conf_full[newO]);
        g_fl_cur_luma=newL; g_fl_cur_out=newO; g_fl_have_prev=true;
        return g_flow_out[g_fl_cur_out];
    }
    flow_to_srv(cl,g_flow_out[prevO],g_st_out[prevO]);
    flow_to_srv(cl,g_flow_conf[prevO],g_st_conf[prevO]);
    flow_to_srv(cl,g_flow_conf_full[prevO],g_st_conf_full[prevO]);
    flow_to_srv(cl,g_fl_fullLuma[prevL],g_st_full_luma[prevL]);
    for(int i=0;i<kFL;++i) flow_to_srv(cl,g_fl_luma[prevL][i],g_st_luma[prevL][i]);
    // 2. coarse /128 seeded by previous frame flow vs zero.
    flow_to_uav(cl,g_fl_raw[0],g_st_raw[0]);
    fl_srv(FG_COARSE,0,g_fl_luma[newL][0],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_COARSE,1,g_fl_luma[prevL][0],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_COARSE,2,g_flow_out[prevO],DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_COARSE,3,dres,dfmt);
    fl_uav(FG_COARSE,0,g_fl_raw[0],DXGI_FORMAT_R32G32_FLOAT);
    consts_t m{}; m.w=g_w; m.h=g_h; m.mw=g_fl_lw[0]; m.mh=g_fl_lh[0]; m.history=1u; m.mvx=3.0f;
    m.depth_valid=depth_ok?1u:0u; m.depth_tol=g_depth_tol; m.depth_inv=depth_inverted?1u:0u;
    dispatch_flow(cl,FG_COARSE,g_pso_fl_coarse,m,g_fl_lw[0],g_fl_lh[0]);
    flow_to_srv(cl,g_fl_raw[0],g_st_raw[0]);
    // 3. upscale + LK, then bilateral median, at /64 /32 /16 /8.
    for(int lvl=1;lvl<kFL;++lvl){
        const unsigned gu=FG_UP0+(unsigned)(lvl-1), gm=FG_MED0+(unsigned)(lvl-1);
        flow_to_uav(cl,g_fl_raw[lvl],g_st_raw[lvl]);
        fl_srv(gu,0,g_fl_luma[newL][lvl],DXGI_FORMAT_R32_FLOAT);
        fl_srv(gu,1,g_fl_luma[prevL][lvl],DXGI_FORMAT_R32_FLOAT);
        fl_srv(gu,2,g_fl_filt[lvl-1],DXGI_FORMAT_R32G32_FLOAT);
        fl_srv(gu,3,dres,dfmt);
        fl_srv(gu,4,g_flow_out[prevO],DXGI_FORMAT_R32G32_FLOAT);
        fl_uav(gu,0,g_fl_raw[lvl],DXGI_FORMAT_R32G32_FLOAT);
        consts_t r{}; r.w=g_w; r.h=g_h; r.mw=g_fl_lw[lvl]; r.mh=g_fl_lh[lvl];
        r.dw=g_fl_lw[lvl-1]; r.dh=g_fl_lh[lvl-1]; r.history=1u;
        r.depth_valid=depth_ok?1u:0u; r.depth_tol=g_depth_tol; r.depth_inv=depth_inverted?1u:0u;
        dispatch_flow(cl,gu,g_pso_fl_up,r,g_fl_lw[lvl],g_fl_lh[lvl]);
        flow_to_srv(cl,g_fl_raw[lvl],g_st_raw[lvl]);
        flow_to_uav(cl,g_fl_filt[lvl],g_st_filt[lvl]);
        fl_srv(gm,0,g_fl_raw[lvl],DXGI_FORMAT_R32G32_FLOAT);
        fl_srv(gm,1,g_fl_luma[newL][lvl],DXGI_FORMAT_R32_FLOAT);
        fl_uav(gm,0,g_fl_filt[lvl],DXGI_FORMAT_R32G32_FLOAT);
        consts_t md{}; md.w=g_w; md.h=g_h; md.mw=g_fl_lw[lvl]; md.mh=g_fl_lh[lvl];
        md.depth_valid=depth_ok?1u:0u; md.depth_tol=g_depth_tol; md.depth_inv=depth_inverted?1u:0u;
        dispatch_flow(cl,gm,g_pso_fl_med,md,g_fl_lw[lvl],g_fl_lh[lvl]);
        flow_to_srv(cl,g_fl_filt[lvl],g_st_filt[lvl]);
    }
    // 4. confidence at /8.
    flow_to_uav(cl,g_flow_conf[newO],g_st_conf[newO]);
    fl_srv(FG_CONF,0,g_fl_luma[newL][4],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_CONF,1,g_fl_luma[prevL][4],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_CONF,2,g_fl_filt[4],DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_CONF,3,g_flow_conf[prevO],DXGI_FORMAT_R32_FLOAT);
    fl_uav(FG_CONF,0,g_flow_conf[newO],DXGI_FORMAT_R32_FLOAT);
    consts_t cf{}; cf.w=g_w; cf.h=g_h; cf.mw=g_fl_lw[4]; cf.mh=g_fl_lh[4]; cf.history=1u;
    dispatch_flow(cl,FG_CONF,g_pso_fl_conf,cf,g_fl_lw[4],g_fl_lh[4]);
    flow_to_srv(cl,g_flow_conf[newO],g_st_conf[newO]);
    // 5. two a-trous passes at /8.
    flow_to_uav(cl,g_fl_atmp,g_st_atmp);
    fl_srv(FG_ATR_A,0,g_fl_filt[4],DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_ATR_A,1,g_flow_conf[newO],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_ATR_A,2,g_fl_luma[newL][4],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_ATR_A,3,dres,dfmt);
    fl_uav(FG_ATR_A,0,g_fl_atmp,DXGI_FORMAT_R32G32_FLOAT);
    consts_t a{}; a.w=g_w; a.h=g_h; a.mw=g_fl_lw[4]; a.mh=g_fl_lh[4]; a.mvx=1.0f;
    a.depth_valid=depth_ok?1u:0u; a.depth_tol=g_depth_tol; a.depth_inv=depth_inverted?1u:0u;
    dispatch_flow(cl,FG_ATR_A,g_pso_fl_atr,a,g_fl_lw[4],g_fl_lh[4]);
    flow_to_srv(cl,g_fl_atmp,g_st_atmp);
    flow_to_uav(cl,g_fl_fin8,g_st_fin8);
    fl_srv(FG_ATR_B,0,g_fl_atmp,DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_ATR_B,1,g_flow_conf[newO],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_ATR_B,2,g_fl_luma[newL][4],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_ATR_B,3,dres,dfmt);
    fl_uav(FG_ATR_B,0,g_fl_fin8,DXGI_FORMAT_R32G32_FLOAT);
    consts_t b{}; b.w=g_w; b.h=g_h; b.mw=g_fl_lw[4]; b.mh=g_fl_lh[4]; b.mvx=2.0f;
    b.depth_valid=depth_ok?1u:0u; b.depth_tol=g_depth_tol; b.depth_inv=depth_inverted?1u:0u;
    dispatch_flow(cl,FG_ATR_B,g_pso_fl_atr,b,g_fl_lw[4],g_fl_lh[4]);
    flow_to_srv(cl,g_fl_fin8,g_st_fin8);
    // 6. bilinear upsample /8 -> full resolution (candidate for full-res refine).
    flow_to_uav(cl,g_fl_upfull,g_st_upfull);
    fl_srv(FG_FINAL,0,g_fl_fin8,DXGI_FORMAT_R32G32_FLOAT);
    fl_uav(FG_FINAL,0,g_fl_upfull,DXGI_FORMAT_R32G32_FLOAT);
    consts_t f{}; f.w=g_w; f.h=g_h; f.mw=g_w; f.mh=g_h; f.dw=g_fl_lw[4]; f.dh=g_fl_lh[4];
    dispatch_flow(cl,FG_FINAL,g_pso_fl_fin,f,g_w,g_h);
    flow_to_srv(cl,g_fl_upfull,g_st_upfull);
    // 6b. full-resolution local refinement (integer cross + one LK subpixel step).
    flow_to_uav(cl,g_flow_out[newO],g_st_out[newO]);
    fl_srv(FG_REFINE,0,g_fl_upfull,DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_REFINE,1,g_fl_fullLuma[newL],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_REFINE,2,g_fl_fullLuma[prevL],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_REFINE,3,dres,dfmt);
    fl_uav(FG_REFINE,0,g_flow_out[newO],DXGI_FORMAT_R32G32_FLOAT);
    consts_t rf{}; rf.w=g_w; rf.h=g_h; rf.mw=g_w; rf.mh=g_h; rf.history=1u;
    rf.depth_valid=depth_ok?1u:0u; rf.depth_tol=g_depth_tol; rf.depth_inv=depth_inverted?1u:0u;
    dispatch_flow(cl,FG_REFINE,g_pso_fl_ref,rf,g_w,g_h);
    flow_to_srv(cl,g_flow_out[newO],g_st_out[newO]);
    // 6c. full-resolution confidence (edge-aware SAD + spatial + temporal filter).
    flow_to_uav(cl,g_flow_conf_full[newO],g_st_conf_full[newO]);
    fl_srv(FG_FCONF,0,g_fl_fullLuma[newL],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_FCONF,1,g_fl_fullLuma[prevL],DXGI_FORMAT_R32_FLOAT);
    fl_srv(FG_FCONF,2,g_flow_out[newO],DXGI_FORMAT_R32G32_FLOAT);
    fl_srv(FG_FCONF,3,dres,dfmt);
    fl_srv(FG_FCONF,4,g_flow_conf_full[prevO],DXGI_FORMAT_R32_FLOAT);
    fl_uav(FG_FCONF,0,g_flow_conf_full[newO],DXGI_FORMAT_R32_FLOAT);
    consts_t fc{}; fc.w=g_w; fc.h=g_h; fc.mw=g_w; fc.mh=g_h; fc.history=1u;
    fc.depth_valid=depth_ok?1u:0u; fc.depth_tol=g_depth_tol; fc.depth_inv=depth_inverted?1u:0u;
    dispatch_flow(cl,FG_FCONF,g_pso_fl_fconf,fc,g_w,g_h);
    flow_to_srv(cl,g_flow_conf_full[newO],g_st_conf_full[newO]);
    g_fl_cur_luma=newL; g_fl_cur_out=newO; g_fl_have_prev=true;
    return g_flow_out[g_fl_cur_out];
}
void ensure_mv_srv(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,bool &flag){
    if(r && !flag){ barrier(cl,r,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); flag=true; }
}
void ensure_mv_uav(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,bool &flag){
    if(r && flag){ barrier(cl,r,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS); flag=false; }
}
void release_motion(){
    rel(g_mv_acc[0]); rel(g_mv_acc[1]); rel(g_mv_out);
    g_mv_acc[0]=g_mv_acc[1]=g_mv_out=nullptr;
    g_mv_acc_srv[0]=g_mv_acc_srv[1]=g_mv_out_srv=false;
    g_mv_w=g_mv_h=0; g_mv_fmt=DXGI_FORMAT_UNKNOWN;
    g_mv_cur=0; g_mv_have=false; g_mv_composed=false; g_mv_run=0;
}
bool ensure_motion_buffers(ID3D12Resource *motion){
    if(!motion||!g_dev) return false;
    D3D12_RESOURCE_DESC md=motion->GetDesc();
    if(md.Width<2||md.Height<2||md.Format==DXGI_FORMAT_UNKNOWN) return false;
    if(g_mv_acc[0] && g_mv_w==(unsigned)md.Width && g_mv_h==(unsigned)md.Height && g_mv_fmt==md.Format) return true;
    release_motion();
    const unsigned mw=(unsigned)md.Width, mh=(unsigned)md.Height;
    DXGI_FORMAT mf=md.Format;
    HRESULT hr=make_tex(mw,mh,mf,&g_mv_acc[0]);
    if(SUCCEEDED(hr)) hr=make_tex(mw,mh,mf,&g_mv_acc[1]);
    if(SUCCEEDED(hr)) hr=make_tex(mw,mh,mf,&g_mv_out);
    if(FAILED(hr)){ release_motion(); char l[180]; snprintf(l,sizeof l,"[MGPU][NRREUSE] MV buffers %ux%u fmt=%d failed 0x%08X.",mw,mh,(int)mf,(unsigned)hr); mgpu::diag::warn(l); return false; }
    g_mv_w=mw; g_mv_h=mh; g_mv_fmt=mf;
    g_mv_acc_srv[0]=g_mv_acc_srv[1]=g_mv_out_srv=false;
    g_mv_cur=0; g_mv_have=false; g_mv_composed=false; g_mv_run=0;
    return true;
}
void release_all(){
    g_active.store(false);
    rel(g_out); rel(g_edit[0]); rel(g_edit[1]); rel(g_guide[0]); rel(g_guide[1]);
    rel(g_shown[0]); rel(g_shown[1]); rel(g_warpL[0]); rel(g_warpL[1]); rel(g_luma[0]); rel(g_luma[1]);
    rel(g_static[0]); rel(g_static[1]); rel(g_prevout[0]); rel(g_prevout[1]);
    for(int i=0;i<2;++i) for(int j=0;j<kFL;++j){ rel(g_fl_luma[i][j]); g_fl_luma[i][j]=nullptr; g_st_luma[i][j]=0; }
    for(int j=0;j<kFL;++j){ rel(g_fl_raw[j]); rel(g_fl_filt[j]); g_fl_raw[j]=g_fl_filt[j]=nullptr; g_st_raw[j]=g_st_filt[j]=0; }
    rel(g_fl_atmp); rel(g_fl_fin8); g_fl_atmp=g_fl_fin8=nullptr; g_st_atmp=g_st_fin8=0;
    rel(g_flow_out[0]); rel(g_flow_out[1]); rel(g_flow_conf[0]); rel(g_flow_conf[1]);
    rel(g_fl_fullLuma[0]); rel(g_fl_fullLuma[1]); rel(g_flow_conf_full[0]); rel(g_flow_conf_full[1]); rel(g_fl_upfull);
    rel(g_drop); rel(g_drop_rb); rel(g_shake); rel(g_shake_rb); rel(g_heap); rel(g_fl_heap); rel(g_ov_heap); rel(g_pso); rel(g_pso_prism); rel(g_pso_shake); rel(g_pso_overlay);
    rel(g_pso_fl_luma); rel(g_pso_fl_coarse); rel(g_pso_fl_up); rel(g_pso_fl_med); rel(g_pso_fl_conf); rel(g_pso_fl_atr); rel(g_pso_fl_fin); rel(g_pso_fl_ref); rel(g_pso_fl_fconf); rel(g_rs);
    release_motion();
    g_out=nullptr; g_edit[0]=g_edit[1]=g_guide[0]=g_guide[1]=g_shown[0]=g_shown[1]=g_warpL[0]=g_warpL[1]=g_luma[0]=g_luma[1]=g_drop=g_drop_rb=g_shake=g_shake_rb=nullptr;
    g_static[0]=g_static[1]=g_prevout[0]=g_prevout[1]=nullptr;
    g_flow_out[0]=g_flow_out[1]=g_flow_conf[0]=g_flow_conf[1]=nullptr;
    g_fl_fullLuma[0]=g_fl_fullLuma[1]=g_flow_conf_full[0]=g_flow_conf_full[1]=g_fl_upfull=nullptr;
    g_heap=nullptr; g_fl_heap=nullptr; g_ov_heap=nullptr; g_pso=nullptr; g_pso_prism=nullptr; g_pso_shake=nullptr; g_pso_overlay=nullptr;
    g_pso_fl_luma=g_pso_fl_coarse=g_pso_fl_up=g_pso_fl_med=g_pso_fl_conf=g_pso_fl_atr=g_pso_fl_fin=g_pso_fl_ref=g_pso_fl_fconf=nullptr; g_rs=nullptr; g_dev=nullptr;
    g_srv_edit[0]=g_srv_edit[1]=g_srv_guide[0]=g_srv_guide[1]=g_srv_shown[0]=g_srv_shown[1]=g_srv_warpL[0]=g_srv_warpL[1]=g_srv_luma[0]=g_srv_luma[1]=g_srv_static[0]=g_srv_static[1]=g_srv_prevout[0]=g_srv_prevout[1]=false; g_out_srv=false;
    g_st_conf[0]=g_st_conf[1]=g_st_out[0]=g_st_out[1]=0;
    g_st_full_luma[0]=g_st_full_luma[1]=g_st_conf_full[0]=g_st_conf_full[1]=0; g_st_upfull=0;
    for(int j=0;j<kFL;++j){ g_fl_lw[j]=g_fl_lh[j]=0; }
    g_ow=g_oh=0; g_fl_cur_luma=g_fl_cur_out=0; g_fl_have_prev=false;
    g_valid=false; g_landed_valid=false; g_landed_prev_valid=false; g_landed_pending=false; g_lcur=0; g_since_capture=0; g_last_kind=0;
    g_hold=false; g_guard_calm=0.0; g_last_share=-1.0f; g_guard_reads=0;
}
bool build_objects(){
    ID3DBlob *cs=nullptr,*cs_prism=nullptr,*cs_shake=nullptr,*cs_overlay=nullptr,*fl_l=nullptr,*fl_c=nullptr,*fl_u=nullptr,*fl_m=nullptr,*fl_cf=nullptr,*fl_a=nullptr,*fl_f=nullptr,*fl_r=nullptr,*fl_fc=nullptr;
    if(!compile_shader(&cs)) return false;
    if(!compile_source(&cs_prism,kPrismShader,"reuse_prism")){ rel(cs); return false; }
    if(!compile_source(&cs_shake,kShakeShader,"shake_probe")){ rel(cs); rel(cs_prism); return false; }
    if(!compile_source(&cs_overlay,kOverlayShader,"expfg_overlay")){ rel(cs); rel(cs_prism); rel(cs_shake); return false; }
    if(!compile_source(&fl_l,kFlowLumaShader,"flow_luma")){ rel(cs); rel(cs_prism); return false; }
    if(!compile_source(&fl_c,kFlowCoarseShader,"flow_coarse")){ rel(cs); rel(cs_prism); rel(fl_l); return false; }
    if(!compile_source(&fl_u,kFlowUpscaleShader,"flow_upscale")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); return false; }
    if(!compile_source(&fl_m,kFlowMedianShader,"flow_median")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); return false; }
    if(!compile_source(&fl_cf,kFlowConfidenceShader,"flow_conf")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); return false; }
    if(!compile_source(&fl_a,kFlowATrousShader,"flow_atrous")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); rel(fl_cf); return false; }
    if(!compile_source(&fl_f,kFlowFinalShader,"flow_final")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); rel(fl_cf); rel(fl_a); return false; }
    if(!compile_source(&fl_r,kFlowRefineShader,"flow_refine")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); rel(fl_cf); rel(fl_a); rel(fl_f); return false; }
    if(!compile_source(&fl_fc,kFlowFullConfShader,"flow_fullconf")){ rel(cs); rel(cs_prism); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); rel(fl_cf); rel(fl_a); rel(fl_f); rel(fl_r); return false; }
    D3D12_DESCRIPTOR_RANGE ranges[2]={};
    ranges[0].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors=kSrv; ranges[0].BaseShaderRegister=0;
    ranges[1].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[1].NumDescriptors=kUav; ranges[1].BaseShaderRegister=0;
    ranges[1].OffsetInDescriptorsFromTableStart=kSrv;
    D3D12_ROOT_PARAMETER rp[2]={};
    rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.ShaderRegister=0; rp[0].Constants.Num32BitValues=20;
    rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges=2;
    rp[1].DescriptorTable.pDescriptorRanges=ranges;
    D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters=2; rsd.pParameters=rp;
    ID3DBlob *sig=nullptr,*err=nullptr;
    HRESULT hr=D3D12SerializeRootSignature(&rsd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&err);
    if(SUCCEEDED(hr)) hr=g_dev->CreateRootSignature(0,sig->GetBufferPointer(),sig->GetBufferSize(),IID_PPV_ARGS(&g_rs));
    rel(sig); rel(err);
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs; pd.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={cs_prism->GetBufferPointer(),cs_prism->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_prism));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={cs_shake->GetBufferPointer(),cs_shake->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_shake));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={cs_overlay->GetBufferPointer(),cs_overlay->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_overlay));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_l->GetBufferPointer(),fl_l->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_luma));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_c->GetBufferPointer(),fl_c->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_coarse));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_u->GetBufferPointer(),fl_u->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_up));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_m->GetBufferPointer(),fl_m->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_med));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_cf->GetBufferPointer(),fl_cf->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_conf));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_a->GetBufferPointer(),fl_a->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_atr));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_f->GetBufferPointer(),fl_f->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_fin));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_r->GetBufferPointer(),fl_r->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_ref));
    }
    if(SUCCEEDED(hr)){
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs;
        pd.CS={fl_fc->GetBufferPointer(),fl_fc->GetBufferSize()};
        hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&g_pso_fl_fconf));
    }
    rel(cs); rel(cs_prism); rel(cs_shake); rel(cs_overlay); rel(fl_l); rel(fl_c); rel(fl_u); rel(fl_m); rel(fl_cf); rel(fl_a); rel(fl_f); rel(fl_r); rel(fl_fc);
    if(FAILED(hr)){ char l[200]; snprintf(l,sizeof l,"[MGPU][NRREUSE] PSO/RS failed 0x%08X; reuse stays OFF.",(unsigned)hr); mgpu::diag::error(l); return false; }
    hr=make_tex(g_w,g_h,g_fmt,&g_out);
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES out fmt=%d failed 0x%08X.",(int)g_fmt,(unsigned)hr); mgpu::diag::error(l); return false; }
    for(unsigned i=0;i<2;++i){
        hr=make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_edit[i]);
        if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES edit%u failed 0x%08X.",i,(unsigned)hr); mgpu::diag::error(l); return false; }
        hr=make_tex(g_w,g_h,DXGI_FORMAT_R32G32B32A32_FLOAT,&g_guide[i]);
        if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES guide%u failed 0x%08X.",i,(unsigned)hr); mgpu::diag::error(l); return false; }
        hr=make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_shown[i]);
        if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES shown%u failed 0x%08X.",i,(unsigned)hr); mgpu::diag::error(l); return false; }
    }
    if(g_prism){
        for(unsigned i=0;i<2;++i){
            hr=make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_warpL[i]);
            if(SUCCEEDED(hr)) hr=make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_luma[i]);
            if(SUCCEEDED(hr)) hr=make_tex(g_w,g_h,DXGI_FORMAT_R8_UNORM,&g_static[i]);
            if(SUCCEEDED(hr)) hr=make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_prevout[i]);
            if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES warpL/luma/static/prevout%u failed 0x%08X.",i,(unsigned)hr); mgpu::diag::error(l); return false; }
        }
    }
    const unsigned fw=(unsigned)std::max(16,(int)(g_w/8u)), fh=(unsigned)std::max(16,(int)(g_h/8u));
    g_fl_lw[4]=fw; g_fl_lh[4]=fh;
    g_fl_lw[3]=std::max(1u,fw/2u); g_fl_lh[3]=std::max(1u,fh/2u);
    g_fl_lw[2]=std::max(1u,fw/4u); g_fl_lh[2]=std::max(1u,fh/4u);
    g_fl_lw[1]=std::max(1u,fw/8u); g_fl_lh[1]=std::max(1u,fh/8u);
    g_fl_lw[0]=std::max(1u,fw/16u); g_fl_lh[0]=std::max(1u,fh/16u);
    g_ow=g_w; g_oh=g_h;
    for(int i=0;i<2;++i) for(int j=0;j<kFL;++j) g_st_luma[i][j]=0;
    for(int j=0;j<kFL;++j){ g_st_raw[j]=0; g_st_filt[j]=0; }
    g_st_atmp=g_st_fin8=0; g_st_conf[0]=g_st_conf[1]=g_st_out[0]=g_st_out[1]=0;
    g_st_full_luma[0]=g_st_full_luma[1]=0; g_st_conf_full[0]=g_st_conf_full[1]=0; g_st_upfull=0;
    for(unsigned i=0;i<2;++i){
        for(int j=0;j<kFL;++j){
            hr=make_tex(g_fl_lw[j],g_fl_lh[j],DXGI_FORMAT_R32_FLOAT,&g_fl_luma[i][j]);
            if(FAILED(hr)){ char l[180]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES flow luma %u/%d failed 0x%08X.",i,j,(unsigned)hr); mgpu::diag::error(l); return false; }
        }
        hr=make_tex(g_ow,g_oh,DXGI_FORMAT_R32G32_FLOAT,&g_flow_out[i]);
        if(SUCCEEDED(hr)) hr=make_tex(g_fl_lw[4],g_fl_lh[4],DXGI_FORMAT_R32_FLOAT,&g_flow_conf[i]);
        if(SUCCEEDED(hr)) hr=make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_fl_fullLuma[i]);
        if(SUCCEEDED(hr)) hr=make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_flow_conf_full[i]);
        if(FAILED(hr)){ char l[180]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES flow out%u failed 0x%08X.",i,(unsigned)hr); mgpu::diag::error(l); return false; }
    }
    hr=make_tex(g_w,g_h,DXGI_FORMAT_R32G32_FLOAT,&g_fl_upfull);
    if(FAILED(hr)){ char l[180]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES flow upfull failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    for(int j=0;j<kFL;++j){
        hr=make_tex(g_fl_lw[j],g_fl_lh[j],DXGI_FORMAT_R32G32_FLOAT,&g_fl_raw[j]);
        if(SUCCEEDED(hr)) hr=make_tex(g_fl_lw[j],g_fl_lh[j],DXGI_FORMAT_R32G32_FLOAT,&g_fl_filt[j]);
        if(FAILED(hr)){ char l[180]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES flow pyr %d failed 0x%08X.",j,(unsigned)hr); mgpu::diag::error(l); return false; }
    }
    hr=make_tex(g_fl_lw[4],g_fl_lh[4],DXGI_FORMAT_R32G32_FLOAT,&g_fl_atmp);
    if(SUCCEEDED(hr)) hr=make_tex(g_fl_lw[4],g_fl_lh[4],DXGI_FORMAT_R32G32_FLOAT,&g_fl_fin8);
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES flow atr failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    hr=make_buffer(256,&g_drop);
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES drop failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    hr=make_readback(80,&g_drop_rb);
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES drop_rb failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    void *zp=nullptr;
    if(SUCCEEDED(g_drop_rb->Map(0,nullptr,&zp)) && zp){ memset(zp,0,80); g_drop_rb->Unmap(0,nullptr); }
    hr=make_buffer(256,&g_shake);
    if(SUCCEEDED(hr)) hr=make_readback(256,&g_shake_rb);
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] RES shake failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    zp=nullptr;
    if(SUCCEEDED(g_shake_rb->Map(0,nullptr,&zp)) && zp){ memset(zp,0,256); g_shake_rb->Unmap(0,nullptr); }
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors=2*kSlots; hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=g_dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&g_heap));
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] HEAP failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    g_inc=g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC fhd{}; fhd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; fhd.NumDescriptors=kFlGroups*kSlots; fhd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=g_dev->CreateDescriptorHeap(&fhd,IID_PPV_ARGS(&g_fl_heap));
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] FLOW HEAP failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    D3D12_DESCRIPTOR_HEAP_DESC ohd{}; ohd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; ohd.NumDescriptors=kSlots; ohd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr=g_dev->CreateDescriptorHeap(&ohd,IID_PPV_ARGS(&g_ov_heap));
    if(FAILED(hr)){ char l[160]; snprintf(l,sizeof l,"[MGPU][NRREUSE] OVERLAY HEAP failed 0x%08X.",(unsigned)hr); mgpu::diag::error(l); return false; }
    return true;
}
float spread_alpha(){
    // F5 Spread for Prism Carry: distribute the whole cycle's new-detail
    // admission evenly over its 2 or 3 displayed frames. target = 1 - Stability
    // (0.70 by default), so cadence2 uses 45.2% and cadence3 33.1% per frame and
    // both reach the same 70% retention by the end of a full cycle.
    const float target=std::clamp(1.0f-g_p_stability,0.05f,0.98f);
    const float frames=(g_cadence>=5u)?5.0f:((g_cadence>=4u)?4.0f:((g_cadence>=3u)?3.0f:2.0f));
    return 1.0f-std::pow(1.0f-target,1.0f/frames);
}
float static_ema_alpha(){
    // RedDuke async-align: one capture per cadence, so 1/3 for cadence 3,
    // 1/2 for cadence 2, 1/4 for cadence 4 and 1/5 for cadence 5.
    const float frames=(g_cadence>=5u)?5.0f:((g_cadence>=4u)?4.0f:((g_cadence>=3u)?3.0f:2.0f));
    return 1.0f/frames;
}
void fill_consts(consts_t &c,ID3D12Resource *motion,ID3D12Resource *depth,unsigned history,unsigned mode,
                 float msx,float msy,bool depth_inverted,float spread){
    D3D12_RESOURCE_DESC md{},dd{};
    if(motion) md=motion->GetDesc(); if(depth) dd=depth->GetDesc();
    bool motion_ok=motion && md.Width!=0 && md.Height!=0;
    bool depth_ok=depth && (dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT) && dd.Width!=0 && dd.Height!=0;
    c.w=g_w; c.h=g_h; c.mw=motion_ok?(unsigned)md.Width:1u; c.mh=motion_ok?(unsigned)md.Height:1u;
    c.dw=depth_ok?(unsigned)dd.Width:1u; c.dh=depth_ok?(unsigned)dd.Height:1u;
    c.history=history; c.depth_valid=depth_ok?1u:0u; c.mvx=msx; c.mvy=msy;
    c.depth_tol=g_depth_tol; c.colour_tol=g_colour_tol; c.depth_inv=depth_inverted?1u:0u;
    c.mode=mode; c.have_shown=history; c.pad0=0; c.spread_amount=spread; c.f0=g_steady; c.f1=1.0f/255.0f; c.f2=0.0f;
}
} // namespace

bool active(){ return g_active.load(std::memory_order_acquire) && g_cadence >= 2u && g_cadence <= 5u; }
bool uses_flow_carry(){ return active() && g_prism && !g_p_real_mv; }
void configure(float depth_tol,float,float,float,float,float steady,float,float){
    g_depth_tol=std::clamp(depth_tol,0.005f,1.0f);
    g_steady=std::clamp(steady,0.0f,1.0f);
}
void configure_guard(float max_dropped){
    g_guard_max=std::clamp(max_dropped,0.0f,1.0f);
    if(g_guard_max<=0.0f){ g_hold=false; g_guard_calm=0.0; }
}
void configure_prism(bool enabled,float stability,float steady,float steady_band,bool prefer_real_mv){
    g_prism=enabled;
    g_p_real_mv=prefer_real_mv;
    g_p_stability=std::clamp(stability,0.0f,0.95f);
    g_p_steady=std::clamp(steady,0.0f,1.0f);
    g_p_band=std::clamp(steady_band,0.005f,1.0f);
}
void set_cadence(unsigned cadence){
    g_cadence=(cadence>=2u&&cadence<=5u)?cadence:1u;
}
bool arm(ID3D12Device *dev,unsigned width,unsigned height,DXGI_FORMAT fmt){
    if(!dev||width<8||height<8) return false;
    if(active()&&g_dev==dev&&g_w==width&&g_h==height&&g_fmt==fmt) return true;
    release_all();
    g_drop_reset=true; g_stat_cap0=g_stat_comp0=0ull; g_last_base_frame=0ull;
    g_dev=dev; g_w=width; g_h=height; g_fmt=fmt;
    dev->AddRef();
    if(!build_objects()){ release_all(); return false; }
    g_active.store(true,std::memory_order_release);
    char line[640]; snprintf(line,sizeof line,
        "[MGPU][NRREUSE] ARMED %ux%u fmt=%d: engine=%s cadence=%u depth_tol=%.3f steady=%.2f guard=%.3f; %s.",
        g_w,g_h,(int)g_fmt,g_prism?"PRISM-CARRY(log2 edit + landed + warp + fill + F5 spread + flow-conf + band-split + colour-conf + despeckle + variance-clip)":"F5-detail",
        g_cadence,(double)g_depth_tol,(double)(g_prism?g_p_steady:g_steady),(double)g_guard_max,
        g_prism?"uniform spread across cadence (F5 Spread), flow-confidence gated" : "uniform spread across cadence (F5 Spread)");
    mgpu::diag::info(line);
    if(g_prism){
        snprintf(line,sizeof line,"[MGPU][NRREUSE] prism carry params: stability=%.2f steady=%.2f band=%.3f target=%.2f per-frame spread=%.3f flow=full-res.",
                 (double)g_p_stability,(double)g_p_steady,(double)g_p_band,(double)(1.0f-g_p_stability),(double)spread_alpha());
        mgpu::diag::info(line);
    }
    return true;
}

static inline void note_mv_pair_reject(const char *where,unsigned long long base,unsigned long long mv){
    ++g_mv_pair_reject;
    static unsigned dbg=0u;
    if(dbg<8u){
        ++dbg;
        char b[192];
        snprintf(b,sizeof b,"[MGPU][NRREUSE] mvpair_reject #%u %s base=%llu mv=%llu diff=%lld",dbg,where,base,mv,(long long)(mv-base));
        mgpu::diag::info(b);
    }
}

static ID3D12Resource *capture_prism(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *neural,
                                     ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inverted,
                                     unsigned long long base_frame,unsigned long long mv_frame){
    if(!active()||!cl||!base||!neural||!g_out||!g_pso_prism) return nullptr;
    D3D12_RESOURCE_DESC bd=base->GetDesc(),nd=neural->GetDesc();
    if(bd.Width!=g_w||bd.Height!=g_h||nd.Width!=g_w||nd.Height!=g_h){ invalidate(); return nullptr; }
    const unsigned prev=g_cur,next=1u-g_cur,p=0u;
    const unsigned lold=g_lcur,lnew=1u-g_lcur;
    // Frame-index pairing: the colour frame id and the transported MV frame id
    // must be the same game frame. A mismatched or missing id never feeds the
    // Prism warp; fall back to FLOW instead of using whatever is newest in ring.
    const bool mv_pair_ok=(base_frame==0ull)||(motion!=nullptr&&mv_frame==base_frame);
    if(g_p_real_mv&&motion&&!mv_pair_ok) note_mv_pair_reject("capture",base_frame,mv_frame);
    const bool use_real=g_p_real_mv && motion!=nullptr && mv_pair_ok;
    // Keep optical flow live every frame, even when real MV is bound. Flow is
    // not the motion source; it is the skip detector for hybrid motion.
    ID3D12Resource *flow=flow_update(cl,base,depth,depth_inverted);
    if(flow) ++g_flow_frames;
    const bool use_flow=!use_real && flow!=nullptr;
    // PrismRealMV=1 means pure game-MV mode: valid real MV is used directly,
    // with no software-flow repair/fallback. Flow is still computed for telemetry only.
    const bool pure_real=use_real;
    const bool hybrid=false;
    ID3D12Resource *mvres=use_real?motion:(use_flow?flow:motion);
    const float fmx=use_real?msx:(use_flow?1.0f:msx), fmy=use_real?msy:(use_flow?1.0f:msy);
    const bool hist_ok=g_valid && mvres!=nullptr;
    if(hist_ok){ ensure_srv(cl,g_shown[prev],g_srv_shown[prev]); ensure_srv(cl,g_guide[prev],g_srv_guide[prev]);
                 ensure_srv(cl,g_warpL[prev],g_srv_warpL[prev]); ensure_srv(cl,g_luma[prev],g_srv_luma[prev]);
                 ensure_srv(cl,g_static[prev],g_srv_static[prev]); ensure_srv(cl,g_prevout[prev],g_srv_prevout[prev]); }
    if(g_landed_valid) ensure_srv(cl,g_edit[lold],g_srv_edit[lold]);
    ensure_uav(cl,g_shown[next],g_srv_shown[next]); ensure_uav(cl,g_guide[next],g_srv_guide[next]);
    ensure_uav(cl,g_warpL[next],g_srv_warpL[next]); ensure_uav(cl,g_luma[next],g_srv_luma[next]);
    ensure_uav(cl,g_static[next],g_srv_static[next]); ensure_uav(cl,g_prevout[next],g_srv_prevout[next]);
    ensure_uav(cl,g_edit[lnew],g_srv_edit[lnew]); ensure_uav(cl,g_out,g_out_srv);
    barrier(cl,neural,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_DESC dd{}; if(depth) dd=depth->GetDesc();
    bool depth_ok=depth&&(dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT)&&dd.Width!=0;
    srv(p,0,base,g_fmt);
    srv(p,1,hist_ok?g_shown[prev]:base,hist_ok?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    srv(p,2,g_landed_valid?g_edit[lold]:base,g_landed_valid?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    srv(p,3,mvres?mvres:base,mvres?(use_flow?DXGI_FORMAT_R32G32_FLOAT:(DXGI_FORMAT)mvres->GetDesc().Format):g_fmt);
    srv(p,4,depth_ok?depth:base,depth_ok?dd.Format:g_fmt);
    srv(p,5,hist_ok?g_guide[prev]:base,hist_ok?DXGI_FORMAT_R32G32B32A32_FLOAT:g_fmt);
    srv(p,6,hist_ok?g_warpL[prev]:base,hist_ok?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    srv(p,7,neural,g_fmt);
    ID3D12Resource *confres=flow?g_flow_conf_full[g_fl_cur_out]:nullptr;
    srv(p,8,confres?confres:base,confres?DXGI_FORMAT_R32_FLOAT:g_fmt);
    srv(p,9,hist_ok?g_luma[prev]:base,hist_ok?DXGI_FORMAT_R32_FLOAT:g_fmt);
    srv(p,10,hist_ok?g_static[prev]:base,hist_ok?DXGI_FORMAT_R8_UNORM:g_fmt);
    srv(p,11,hist_ok?g_prevout[prev]:base,hist_ok?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    srv(p,12,flow?flow:base,flow?DXGI_FORMAT_R32G32_FLOAT:g_fmt);
    srv(p,13,base,g_fmt); // launch mode never samples gLandedPrev
    uav(p,0,g_out,g_fmt); uav(p,1,g_shown[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(p,2,g_guide[next],DXGI_FORMAT_R32G32B32A32_FLOAT);
    uav(p,3,g_warpL[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(p,4,g_edit[lnew],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav_buffer(p,5,g_drop);
    uav(p,6,g_luma[next],DXGI_FORMAT_R32_FLOAT);
    uav(p,7,g_static[next],DXGI_FORMAT_R8_UNORM);
    uav(p,8,g_prevout[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav_buffer(p,9,g_shake);
    unsigned gappx=1u;
    if(base_frame!=0ull && g_last_base_frame!=0ull && base_frame>g_last_base_frame){
        const unsigned long long d=base_frame-g_last_base_frame;
        gappx=(unsigned)((d>8ull)?8ull:d);
    }
    consts_t c{}; fill_consts(c,mvres,depth,hist_ok?1u:0u,0u,fmx,fmy,depth_inverted,spread_alpha());
    c.have_shown=g_landed_valid?1u:0u; c.spread_amount=spread_alpha();
    c.pad0=(confres?1u:0u)|(hybrid?2u:0u)|(pure_real?8u:0u);
    c.f0=g_p_steady; c.f1=g_p_band; c.f2=(float)gappx;
    dispatch_prism(cl,p,c);
    if(base_frame!=0ull) g_last_base_frame=base_frame;
    barrier(cl,neural,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl,g_shown[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_shown[next]=true;
    barrier(cl,g_guide[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_guide[next]=true;
    barrier(cl,g_warpL[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_warpL[next]=true;
    barrier(cl,g_luma[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_luma[next]=true;
    barrier(cl,g_static[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_static[next]=true;
    barrier(cl,g_prevout[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_prevout[next]=true;
    barrier(cl,g_edit[lnew],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_edit[lnew]=true;
    g_out_srv=false; // leave g_out in UAV for stream_present_source (bridge contract)
    g_lcur=lnew; g_landed_prev_valid=g_landed_valid; g_landed_valid=true; g_landed_pending=true;
    g_cur=next; g_valid=true; g_since_capture=0; g_last_kind=1; ++g_captures;
    g_mv_have=false; g_mv_run=0; g_mv_composed=false;
    if(g_captures==1ull||g_captures%300ull==0ull){
        unsigned kpx=0u,zpx=0u,fpx=0u,npx=0u,fcpx=0u,cpx=0u,gpx=0u;
        unsigned rfpx=0u,mmpx=0u,flpx=0u,rrpx=0u,ffpx=0u;
        unsigned ftpx=0u,fhpx=0u,mbpx=0u,fgpx=0u,lmpx=0u,phpx=0u;
        read_drop_stats(kpx,zpx,fpx,npx,fcpx,cpx,gpx,rfpx,mmpx,flpx,rrpx,ffpx,ftpx,fhpx,mbpx,fgpx,lmpx,phpx);
        const unsigned long long dcap=(g_captures>=g_stat_cap0)?(g_captures-g_stat_cap0):0ull;
        const unsigned long long dcomp=(g_composes>=g_stat_comp0)?(g_composes-g_stat_comp0):0ull;
        const double totpx=(double)(dcap+dcomp)*(double)g_w*(double)g_h;
        const double kp=4.0*(double)kpx, zp=4.0*(double)zpx, fp=4.0*(double)fpx;
        const double np=4.0*(double)npx, fcp=4.0*(double)fcpx, cp=4.0*(double)cpx, gp=4.0*(double)gpx;
        const double rfp=4.0*(double)rfpx, mmp=4.0*(double)mmpx, flp=4.0*(double)flpx;
        const double rrp=4.0*(double)rrpx, ffp=4.0*(double)ffpx;
        const double ftp=4.0*(double)ftpx, fhp=4.0*(double)fhpx, mbp=4.0*(double)mbpx, fgp=4.0*(double)fgpx;
        const double lmp=4.0*(double)lmpx, php=4.0*(double)phpx;
        const double pk=totpx>0.0?(100.0*kp/totpx):0.0;
        const double pz=totpx>0.0?(100.0*zp/totpx):0.0;
        const double pf=totpx>0.0?(100.0*fp/totpx):0.0;
        const double pn=totpx>0.0?(100.0*np/totpx):0.0;
        const double pfc=totpx>0.0?(100.0*fcp/totpx):0.0;
        const double pc=totpx>0.0?(100.0*cp/totpx):0.0;
        const double pg=totpx>0.0?(100.0*gp/totpx):0.0;
        const double prf=totpx>0.0?(100.0*rfp/totpx):0.0;
        const double pmm=totpx>0.0?(100.0*mmp/totpx):0.0;
        const double pfl=totpx>0.0?(100.0*flp/totpx):0.0;
        const double prr=totpx>0.0?(100.0*rrp/totpx):0.0;
        const double pff=totpx>0.0?(100.0*ffp/totpx):0.0;
        const double pft=totpx>0.0?(100.0*ftp/totpx):0.0;
        const double pfh=totpx>0.0?(100.0*fhp/totpx):0.0;
        const double pmb=totpx>0.0?(100.0*mbp/totpx):0.0;
        const double pfg=totpx>0.0?(100.0*fgp/totpx):0.0;
        const double plm=totpx>0.0?(100.0*lmp/totpx):0.0;
        const double pph=totpx>0.0?(100.0*php/totpx):0.0;
        char line[1100]; snprintf(line,sizeof line,
            "[MGPU][NRREUSE][LIVE] engine=PRISM captures=%llu composes=%llu cadence=%u motion=%s stability=%.2f steady=%.2f band=%.3f mvpair_rej=%llu flow_frames=%llu | hybridK=%llu (%.3f%%) staticZero=%llu (%.3f%%) staticFreeze=%llu (%.3f%%) | staticNow=%.3f%% flowLow=%.3f%% colorLow=%.3f%% gateLow=%.3f%% | rawFlowLow=%.3f%% mvMissing=%.3f%% flowFill=%.3f%% flowRepair=%.3f%% flowFail=%.3f%% | flowTest=%.3f%% flowConfHi=%.3f%% mvBad=%.3f%% flowGood=%.3f%% landMiss=%.3f%% landMissPrev=%.3f%%.",
            g_captures,g_composes,g_cadence,pure_real?"MV":(hybrid?"HYBRID":(use_flow?"FLOW":(motion?"REAL":"MISSING"))),(double)g_p_stability,(double)g_p_steady,(double)g_p_band,g_mv_pair_reject,g_flow_frames,(unsigned long long)kp,pk,(unsigned long long)zp,pz,(unsigned long long)fp,pf,pn,pfc,pc,pg,prf,pmm,pfl,prr,pff,pft,pfh,pmb,pfg,plm,pph);
        mgpu::diag::info(line);
        g_stat_cap0=g_captures; g_stat_comp0=g_composes; g_drop_reset=true;
    }
    return g_out;
}

static ID3D12Resource *compose_prism(ID3D12GraphicsCommandList *cl,unsigned parity,ID3D12Resource *base,
                                     ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inverted,
                                     unsigned long long base_frame,unsigned long long mv_frame){
    if(!active()||!cl||!base||!g_out||!g_pso_prism||!g_landed_valid) return nullptr;
    D3D12_RESOURCE_DESC bd=base->GetDesc(); if(bd.Width!=g_w||bd.Height!=g_h) return nullptr;
    if(!g_valid) return nullptr;
    const unsigned prev=g_cur,next=1u-g_cur,p=parity&1u;
    const unsigned landed=g_lcur,landedOther=1u-g_lcur;
    const bool mv_pair_ok=(base_frame==0ull)||(motion!=nullptr&&mv_frame==base_frame);
    if(g_p_real_mv&&motion&&!mv_pair_ok) note_mv_pair_reject("compose",base_frame,mv_frame);
    const bool use_real=g_p_real_mv && motion!=nullptr && mv_pair_ok;
    ID3D12Resource *flow=flow_update(cl,base,depth,depth_inverted);
    if(flow) ++g_flow_frames;
    const bool use_flow=!use_real && flow!=nullptr;
    // PrismRealMV=1 means pure game-MV mode: valid real MV is used directly,
    // with no software-flow repair/fallback. Flow is still computed for telemetry only.
    const bool pure_real=use_real;
    const bool hybrid=false;
    ID3D12Resource *mvres=use_real?motion:(use_flow?flow:motion);
    const float fmx=use_real?msx:(use_flow?1.0f:msx), fmy=use_real?msy:(use_flow?1.0f:msy);
    const bool hist_ok=(mvres!=nullptr);
    const unsigned mode=g_landed_pending?1u:2u;
    ensure_srv(cl,g_shown[prev],g_srv_shown[prev]); ensure_srv(cl,g_guide[prev],g_srv_guide[prev]);
    ensure_srv(cl,g_warpL[prev],g_srv_warpL[prev]); ensure_srv(cl,g_edit[landed],g_srv_edit[landed]);
    if(g_landed_prev_valid) ensure_srv(cl,g_edit[landedOther],g_srv_edit[landedOther]);
    ensure_srv(cl,g_luma[prev],g_srv_luma[prev]);
    ensure_srv(cl,g_static[prev],g_srv_static[prev]); ensure_srv(cl,g_prevout[prev],g_srv_prevout[prev]);
    ensure_uav(cl,g_shown[next],g_srv_shown[next]); ensure_uav(cl,g_guide[next],g_srv_guide[next]);
    ensure_uav(cl,g_warpL[next],g_srv_warpL[next]); ensure_uav(cl,g_luma[next],g_srv_luma[next]);
    ensure_uav(cl,g_static[next],g_srv_static[next]); ensure_uav(cl,g_prevout[next],g_srv_prevout[next]);
    ensure_uav(cl,g_out,g_out_srv);
    ++g_since_capture;
    D3D12_RESOURCE_DESC dd{}; if(depth) dd=depth->GetDesc();
    bool depth_ok=depth&&(dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT)&&dd.Width!=0;
    srv(p,0,base,g_fmt); srv(p,1,g_shown[prev],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,2,g_edit[landed],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,3,mvres?mvres:base,mvres?(use_flow?DXGI_FORMAT_R32G32_FLOAT:(DXGI_FORMAT)mvres->GetDesc().Format):g_fmt);
    srv(p,4,depth_ok?depth:base,depth_ok?dd.Format:g_fmt);
    srv(p,5,g_guide[prev],DXGI_FORMAT_R32G32B32A32_FLOAT);
    srv(p,6,g_warpL[prev],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,7,base,g_fmt);
    ID3D12Resource *confres=flow?g_flow_conf_full[g_fl_cur_out]:nullptr;
    srv(p,8,confres?confres:base,confres?DXGI_FORMAT_R32_FLOAT:g_fmt);
    srv(p,9,g_luma[prev],DXGI_FORMAT_R32_FLOAT);
    srv(p,10,g_static[prev],DXGI_FORMAT_R8_UNORM);
    srv(p,11,g_prevout[prev],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,12,flow?flow:base,flow?DXGI_FORMAT_R32G32_FLOAT:g_fmt);
    srv(p,13,g_landed_prev_valid?g_edit[landedOther]:base,g_landed_prev_valid?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    uav(p,0,g_out,g_fmt); uav(p,1,g_shown[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(p,2,g_guide[next],DXGI_FORMAT_R32G32B32A32_FLOAT);
    uav(p,3,g_warpL[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    // Compose never writes gOutLanded; keep landedOther bound only as SRV t13
    // so the previous capture's landed edit is readable for the motion fallback.
    uav(p,4,g_out,g_fmt);
    uav_buffer(p,5,g_drop);
    uav_buffer(p,9,g_shake);
    uav(p,6,g_luma[next],DXGI_FORMAT_R32_FLOAT);
    uav(p,7,g_static[next],DXGI_FORMAT_R8_UNORM);
    uav(p,8,g_prevout[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    unsigned gappx=1u;
    if(base_frame!=0ull && g_last_base_frame!=0ull && base_frame>g_last_base_frame){
        const unsigned long long d=base_frame-g_last_base_frame;
        gappx=(unsigned)((d>8ull)?8ull:d);
    }
    consts_t c{}; fill_consts(c,mvres,depth,hist_ok?1u:0u,mode,fmx,fmy,depth_inverted,spread_alpha());
    c.have_shown=1u; c.spread_amount=spread_alpha();
    c.pad0=(confres?1u:0u)|(hybrid?2u:0u)|(g_landed_prev_valid?4u:0u)|(pure_real?8u:0u); c.f0=0.0f; c.f1=0.0f; c.f2=(float)gappx;
    dispatch_prism(cl,p,c);
    if(base_frame!=0ull) g_last_base_frame=base_frame;
    barrier(cl,g_shown[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_shown[next]=true;
    barrier(cl,g_guide[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_guide[next]=true;
    barrier(cl,g_warpL[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_warpL[next]=true;
    barrier(cl,g_luma[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_luma[next]=true;
    barrier(cl,g_static[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_static[next]=true;
    barrier(cl,g_prevout[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_prevout[next]=true;
    g_out_srv=false; // leave g_out in UAV for stream_present_source (bridge contract)
    g_landed_pending=false;
    g_cur=next; g_last_kind=2; ++g_composes;
    if(g_composes==1ull||g_composes%600ull==0ull){
        char line[340]; snprintf(line,sizeof line,
            "[MGPU][NRREUSE][LIVE] engine=PRISM captures=%llu composes=%llu cadence=%u since=%u mode=%u spread_alpha=%.3f motion=%s mvpair_rej=%llu flow_frames=%llu.",
            g_captures,g_composes,g_cadence,g_since_capture,mode,(double)spread_alpha(),pure_real?"MV":(hybrid?"HYBRID":(use_flow?"FLOW":(motion?"REAL":"MISSING"))),g_mv_pair_reject,g_flow_frames);
        mgpu::diag::info(line);
    }
    return g_out;
}

ID3D12Resource *capture(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *neural,
                        ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inverted,
                        unsigned long long base_frame,unsigned long long mv_frame){
    if(g_prism) return capture_prism(cl,base,neural,motion,msx,msy,depth,depth_inverted,base_frame,mv_frame);
    if(!active()||!cl||!base||!neural||!g_out) return nullptr;
    D3D12_RESOURCE_DESC bd=base->GetDesc(),nd=neural->GetDesc();
    if(bd.Width!=g_w||bd.Height!=g_h||nd.Width!=g_w||nd.Height!=g_h){ invalidate(); return nullptr; }
    const unsigned prev=g_cur,next=1u-g_cur,p=0u;
    const bool hist_ok=g_valid && motion!=nullptr;
    if(hist_ok){ ensure_srv(cl,g_edit[prev],g_srv_edit[prev]); ensure_srv(cl,g_guide[prev],g_srv_guide[prev]); ensure_srv(cl,g_shown[prev],g_srv_shown[prev]); }
    ensure_uav(cl,g_edit[next],g_srv_edit[next]); ensure_uav(cl,g_guide[next],g_srv_guide[next]);
    ensure_uav(cl,g_shown[next],g_srv_shown[next]); ensure_uav(cl,g_out,g_out_srv);
    barrier(cl,neural,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_DESC dd{}; if(depth) dd=depth->GetDesc();
    bool depth_ok=depth&&(dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT)&&dd.Width!=0;
    srv(p,0,base,g_fmt); srv(p,1,neural,g_fmt);
    srv(p,2,hist_ok?g_guide[prev]:base,hist_ok?DXGI_FORMAT_R32G32B32A32_FLOAT:g_fmt);
    srv(p,3,motion?motion:base,motion?(DXGI_FORMAT)motion->GetDesc().Format:g_fmt);
    srv(p,4,depth_ok?depth:base,depth_ok?dd.Format:g_fmt);
    srv(p,5,hist_ok?g_shown[prev]:base,hist_ok?DXGI_FORMAT_R16G16B16A16_FLOAT:g_fmt);
    srv(p,8,base,g_fmt);
    uav(p,0,g_out,g_fmt); uav(p,1,g_edit[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(p,2,g_guide[next],DXGI_FORMAT_R32G32B32A32_FLOAT); uav(p,3,g_shown[next],DXGI_FORMAT_R16G16B16A16_FLOAT); uav_buffer(p,4,g_drop);
    float spread=hist_ok?(1.0f-spread_alpha()):0.0f;
    consts_t c{}; fill_consts(c,motion,depth,hist_ok?1u:0u,0u,msx,msy,depth_inverted,spread);
    dispatch(cl,p,c);
    barrier(cl,neural,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl,g_edit[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_edit[next]=true;
    barrier(cl,g_guide[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_guide[next]=true;
    barrier(cl,g_shown[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_shown[next]=true;
    g_out_srv=false; // leave g_out in UAV for stream_present_source (bridge contract)
    g_cur=next; g_valid=true; g_since_capture=0; g_last_kind=1; ++g_captures;
    g_mv_have=false; g_mv_run=0; g_mv_composed=false;
    if(g_captures==1ull||g_captures%300ull==0ull){
        char line[320]; snprintf(line,sizeof line,"[MGPU][NRREUSE][LIVE] captures=%llu composes=%llu cadence=%u motion=%s mvops=%llu mvcompose=%llu guard=%.3f/%s dropped=%.3f; %s.",
            g_captures,g_composes,g_cadence,motion?"REAL":"MISSING",g_mv_ops,g_mv_composes,(double)g_guard_max,g_hold?"ON":"OFF",(double)g_last_share,g_cadence==2u?"every-2 F5 Steady":"F5 spread full=2/3");
        mgpu::diag::info(line);
    }
    return g_out;
}

ID3D12Resource *compose(ID3D12GraphicsCommandList *cl,unsigned parity,ID3D12Resource *base,ID3D12Resource *motion,
                        float msx,float msy,ID3D12Resource *depth,bool depth_inverted,
                        unsigned long long base_frame,unsigned long long mv_frame){
    if(g_prism) return compose_prism(cl,parity,base,motion,msx,msy,depth,depth_inverted,base_frame,mv_frame);
    if(!active()||!cl||!base||!g_out) return nullptr;
    D3D12_RESOURCE_DESC bd=base->GetDesc(); if(bd.Width!=g_w||bd.Height!=g_h) return nullptr;
    if(!g_valid) return nullptr;
    const unsigned prev=g_cur,next=1u-g_cur,p=parity&1u;
    const bool hist_ok=(motion!=nullptr);
    ensure_srv(cl,g_edit[prev],g_srv_edit[prev]); ensure_srv(cl,g_guide[prev],g_srv_guide[prev]); ensure_srv(cl,g_shown[prev],g_srv_shown[prev]);
    ensure_uav(cl,g_edit[next],g_srv_edit[next]); ensure_uav(cl,g_guide[next],g_srv_guide[next]);
    ensure_uav(cl,g_shown[next],g_srv_shown[next]); ensure_uav(cl,g_out,g_out_srv);
    ++g_since_capture;
    D3D12_RESOURCE_DESC dd{}; if(depth) dd=depth->GetDesc();
    bool depth_ok=depth&&(dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT)&&dd.Width!=0;
    srv(p,0,base,g_fmt); srv(p,1,g_edit[prev],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,2,g_guide[prev],DXGI_FORMAT_R32G32B32A32_FLOAT);
    srv(p,3,motion?motion:base,motion?(DXGI_FORMAT)motion->GetDesc().Format:g_fmt);
    srv(p,4,depth_ok?depth:base,depth_ok?dd.Format:g_fmt);
    srv(p,5,g_shown[prev],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(p,8,base,g_fmt);
    uav(p,0,g_out,g_fmt); uav(p,1,g_edit[next],DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(p,2,g_guide[next],DXGI_FORMAT_R32G32B32A32_FLOAT); uav(p,3,g_shown[next],DXGI_FORMAT_R16G16B16A16_FLOAT); uav_buffer(p,4,g_drop);
    float spread=1.0f-spread_alpha();
    consts_t c{}; fill_consts(c,motion,depth,hist_ok?1u:0u,1u,msx,msy,depth_inverted,spread);
    dispatch(cl,p,c);
    barrier(cl,g_edit[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_edit[next]=true;
    barrier(cl,g_guide[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_guide[next]=true;
    barrier(cl,g_shown[next],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_srv_shown[next]=true;
    g_out_srv=false; // leave g_out in UAV for stream_present_source (bridge contract)
    g_cur=next; g_last_kind=2; ++g_composes;
    if(g_composes==1ull||g_composes%600ull==0ull){
        char line[260]; snprintf(line,sizeof line,"[MGPU][NRREUSE][LIVE] captures=%llu composes=%llu cadence=%u since=%u spread=%.2f motion=%s.",
            g_captures,g_composes,g_cadence,g_since_capture,(double)spread,motion?"REAL":"MISSING");
        mgpu::diag::info(line);
    }
    return g_out;
}

ID3D12Resource *save_motion(ID3D12GraphicsCommandList *cl,ID3D12Resource *motion,
                            float msx,float msy){
    if(!active()||!cl||!motion) return nullptr;
    if(!ensure_motion_buffers(motion)) return nullptr;
    const bool acc = g_mv_have && g_mv_run > 0u;
    const unsigned src = g_mv_cur, dst = acc ? (1u - g_mv_cur) : 0u;
    const unsigned p = 0u;
    if(acc) ensure_mv_srv(cl,g_mv_acc[src],g_mv_acc_srv[src]);
    ensure_mv_uav(cl,g_mv_acc[dst],g_mv_acc_srv[dst]);
    for(unsigned s=0;s<6u;++s) srv(p,s,motion,g_mv_fmt);
    for(unsigned u=0;u<5u;++u) uav(p,u,g_mv_acc[dst],g_mv_fmt);
    srv(p,3,motion,g_mv_fmt);
    srv(p,6,acc?g_mv_acc[src]:motion,g_mv_fmt);
    uav(p,5,g_mv_acc[dst],g_mv_fmt);
    consts_t c{};
    c.w=g_w; c.h=g_h; c.mw=g_mv_w; c.mh=g_mv_h;
    c.dw=1; c.dh=1; c.history=acc?1u:0u; c.depth_valid=0u;
    c.mvx=msx; c.mvy=msy; c.depth_tol=g_depth_tol; c.colour_tol=g_colour_tol;
    c.depth_inv=0u; c.mode=acc?3u:2u; c.have_shown=0u;
    dispatch_xy(cl,p,c,g_mv_w,g_mv_h);
    barrier(cl,g_mv_acc[dst],D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_mv_acc_srv[dst]=true;
    g_mv_cur=dst; g_mv_have=true; g_mv_composed=false; ++g_mv_run; ++g_mv_ops;
    return g_mv_acc[g_mv_cur];
}

ID3D12Resource *compose_motion(ID3D12GraphicsCommandList *cl,ID3D12Resource *motion,
                               float msx,float msy){
    if(!active()||!cl||!motion) return nullptr;
    if(g_mv_composed && g_mv_out) return g_mv_out;
    if(!g_mv_have || g_mv_run==0u) return nullptr;
    if(!ensure_motion_buffers(motion)) return nullptr;
    const unsigned src=g_mv_cur, p=0u;
    ensure_mv_srv(cl,g_mv_acc[src],g_mv_acc_srv[src]);
    ensure_mv_uav(cl,g_mv_out,g_mv_out_srv);
    for(unsigned s=0;s<6u;++s) srv(p,s,motion,g_mv_fmt);
    for(unsigned u=0;u<5u;++u) uav(p,u,g_mv_out,g_mv_fmt);
    srv(p,3,motion,g_mv_fmt);
    srv(p,6,g_mv_acc[src],g_mv_fmt);
    uav(p,5,g_mv_out,g_mv_fmt);
    consts_t c{};
    c.w=g_w; c.h=g_h; c.mw=g_mv_w; c.mh=g_mv_h;
    c.dw=1; c.dh=1; c.history=1u; c.depth_valid=0u;
    c.mvx=msx; c.mvy=msy; c.depth_tol=g_depth_tol; c.colour_tol=g_colour_tol;
    c.depth_inv=0u; c.mode=4u; c.have_shown=0u;
    dispatch_xy(cl,p,c,g_mv_w,g_mv_h);
    barrier(cl,g_mv_out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_mv_out_srv=true;
    g_mv_last_frames = g_mv_run + 1u;
    g_mv_composed=true; g_mv_have=false; g_mv_run=0; ++g_mv_composes;
    return g_mv_out;
}

bool overlay_pass(ID3D12GraphicsCommandList *cl,ID3D12Resource *bottom,ID3D12Resource *top,
                  ID3D12Resource *motion,ID3D12Resource *depth,ID3D12Resource *out,
                  float motion_scale_x,float motion_scale_y,bool depth_inverted){
    if(!g_active.load(std::memory_order_acquire)||cl==nullptr||bottom==nullptr||top==nullptr||
       out==nullptr||g_pso_overlay==nullptr||g_ov_heap==nullptr||g_rs==nullptr||g_dev==nullptr)
        return false;
    const D3D12_RESOURCE_DESC bd=bottom->GetDesc(),td=top->GetDesc(),od=out->GetDesc();
    if(bd.Width!=g_w||bd.Height!=g_h||bd.Format!=g_fmt||
       td.Width!=g_w||td.Height!=g_h||td.Format!=g_fmt||
       od.Width!=g_w||od.Height!=g_h||od.Format!=g_fmt)
        return false;
    const D3D12_RESOURCE_DESC md=motion?motion->GetDesc():D3D12_RESOURCE_DESC{};
    const D3D12_RESOURCE_DESC dd=depth?depth->GetDesc():D3D12_RESOURCE_DESC{};
    const bool motion_ok=motion&&md.Width!=0&&md.Height!=0&&
        (md.Format==DXGI_FORMAT_R16G16_FLOAT||md.Format==DXGI_FORMAT_R32G32_FLOAT);
    const bool depth_ok=depth&&dd.Width!=0&&dd.Height!=0&&
        (dd.Format==DXGI_FORMAT_R32_FLOAT||dd.Format==DXGI_FORMAT_R16_FLOAT);

    barrier(cl,bottom,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl,top,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    D3D12_CPU_DESCRIPTOR_HANDLE cpu=g_ov_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu=g_ov_heap->GetGPUDescriptorHandleForHeapStart();
    auto make_srv=[&](unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
        D3D12_CPU_DESCRIPTOR_HANDLE h=cpu; h.ptr+=(SIZE_T)slot*g_inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC s{}; s.Format=fmt; s.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; s.Texture2D.MipLevels=1;
        g_dev->CreateShaderResourceView(r,&s,h);
    };
    auto make_uav=[&](unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
        D3D12_CPU_DESCRIPTOR_HANDLE h=cpu; h.ptr+=(SIZE_T)slot*g_inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format=fmt; u.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        g_dev->CreateUnorderedAccessView(r,nullptr,&u,h);
    };
    make_srv(0,bottom,g_fmt);
    make_srv(1,top,g_fmt);
    make_srv(2,motion_ok?motion:top,motion_ok?md.Format:g_fmt);
    make_srv(3,depth_ok?depth:top,depth_ok?dd.Format:g_fmt);
    make_uav(kSrv,out,g_fmt);

    ID3D12DescriptorHeap *heaps[1]={g_ov_heap};
    cl->SetDescriptorHeaps(1,heaps);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso_overlay);
    cl->SetComputeRootDescriptorTable(1,gpu);
    consts_t c{};
    c.w=g_w; c.h=g_h;
    c.mw=motion_ok?(unsigned)md.Width:1u; c.mh=motion_ok?(unsigned)md.Height:1u;
    c.dw=depth_ok?(unsigned)dd.Width:1u; c.dh=depth_ok?(unsigned)dd.Height:1u;
    c.history=0u; c.depth_valid=depth_ok?1u:0u;
    c.mvx=motion_ok?motion_scale_x:0.0f; c.mvy=motion_ok?motion_scale_y:0.0f;
    c.depth_tol=g_depth_tol; c.colour_tol=g_colour_tol;
    c.depth_inv=depth_inverted?1u:0u; c.mode=0u;
    cl->SetComputeRoot32BitConstants(0,20,&c,0);
    cl->Dispatch((g_w+7u)/8u,(g_h+7u)/8u,1u);

    barrier(cl,bottom,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl,top,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return true;
}

void probe_shake(ID3D12GraphicsCommandList *cl,ID3D12Resource *motion,float msx,float msy){
    if(!active() || !cl || !motion || !g_pso_shake || !g_shake || !g_shake_rb) return;
    D3D12_RESOURCE_DESC md=motion->GetDesc();
    if(md.Width==0 || md.Height==0) return;
    const unsigned p=0u;
    ID3D12DescriptorHeap *heaps[1]={g_heap}; cl->SetDescriptorHeaps(1,heaps);
    const UINT z[4]={0u,0u,0u,0u};
    cl->ClearUnorderedAccessViewUint(gpu_slot(p,kSrv),cpu_slot(p,kSrv),g_shake,z,0,nullptr);
    srv(p,0,motion,(DXGI_FORMAT)md.Format);
    uav_buffer(p,0,g_shake);
    cl->SetComputeRootSignature(g_rs); cl->SetPipelineState(g_pso_shake);
    consts_t c{};
    c.w=g_w; c.h=g_h; c.mw=(unsigned)md.Width; c.mh=(unsigned)md.Height;
    c.mvx=msx; c.mvy=msy;
    cl->SetComputeRoot32BitConstants(0,20,&c,0);
    cl->SetComputeRootDescriptorTable(1,gpu_slot(p,0));
    cl->Dispatch((g_w+7u)/8u,(g_h+7u)/8u,1u);
    barrier(cl,g_shake,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyBufferRegion(g_shake_rb,0,g_shake,0,4);
    barrier(cl,g_shake,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}
float motion_shake_px(){
    if(!active() || !g_shake_rb || g_w == 0u || g_h == 0u) return 0.0f;
    void *ptr=nullptr;
    float px=0.0f;
    if(SUCCEEDED(g_shake_rb->Map(0,nullptr,&ptr)) && ptr){
        const unsigned v=*reinterpret_cast<const unsigned*>(ptr);
        px=(float)v/(64.0f*(float)g_w*(float)g_h);
        g_shake_rb->Unmap(0,nullptr);
    }
    return px;
}
bool motion_hold(){
    if(!active()) return false;
    if(g_guard_max<=0.0f){ g_hold=false; return false; }
    if(g_drop_rb){
        void *ptr=nullptr;
        if(SUCCEEDED(g_drop_rb->Map(0,nullptr,&ptr)) && ptr){
            const unsigned v=*reinterpret_cast<const unsigned*>(ptr);
            g_drop_rb->Unmap(0,nullptr);
            const float share=(float)v/(1024.0f*(float)g_w*(float)g_h);
            g_last_share=share;
            ++g_guard_reads;
            const auto now=std::chrono::steady_clock::now();
            double dt=0.0;
            if(g_guard_time.time_since_epoch().count()!=0)
                dt=std::chrono::duration<double>(now-g_guard_time).count();
            g_guard_time=now;
            const double step=(dt>0.0 && dt<1.0)?dt:0.0;
            const bool was=g_hold;
            if(share>g_guard_max){ g_hold=true; g_guard_calm=0.0; }
            else {
                g_guard_calm+=step;
                if(g_guard_calm>=0.3) g_hold=false;
            }
            if(was!=g_hold){
                char l[260]; snprintf(l,sizeof l,
                    "[MGPU][NRREUSE][GUARD] dropped=%.3f max=%.3f hold=%s reads=%llu.",
                    (double)share,(double)g_guard_max,g_hold?"ON":"OFF",g_guard_reads);
                mgpu::diag::info(l);
            } else if(g_guard_reads==1ull || (g_guard_reads%600ull)==0ull){
                char l[260]; snprintf(l,sizeof l,
                    "[MGPU][NRREUSE][GUARD][LIVE] dropped=%.3f max=%.3f hold=%s reads=%llu.",
                    (double)share,(double)g_guard_max,g_hold?"ON":"OFF",g_guard_reads);
                mgpu::diag::info(l);
            }
        }
    }
    return g_hold;
}
float motion_dropped(){ return g_last_share; }
unsigned compose_motion_frames(){ return g_mv_last_frames; }
void invalidate(){ g_valid=false; g_landed_valid=false; g_landed_prev_valid=false; g_landed_pending=false; g_lcur=0; g_since_capture=0; g_last_kind=0;
    g_mv_have=false; g_mv_run=0; g_mv_composed=false; g_mv_last_frames=0; g_last_base_frame=0ull;
    g_hold=false; g_guard_calm=0.0; g_guard_time={}; }
void release(){ release_all(); }
}