// Bidirectional two-sided NR frame reuse: direct D3D12/HLSL port of
// mochizuki0323/DLSSNR-AMD's two-sided schedule.
// STRICT PERIOD 2, split-style +2 display delay: capture every second frame;
// each middle frame is rebuilt from BOTH adjacent anchor edits (compose modes
// 4/7/6/2/3 + display.comp); anchor and rebuilt frames are shown two recordings
// later. The NGX network itself is monolithic here (pass-level split unavailable
// through EvaluateFeature), so the anchor tick still runs the whole network.

#include "prism_bidi.hpp"
#include <d3dcompiler.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "diag.hpp"

namespace mgpu::bidi {
namespace {

std::atomic<bool> g_active{false};
ID3D12Device *g_dev=nullptr;
ID3D12RootSignature *g_rs=nullptr;
ID3D12PipelineState *g_pso[12]={};
ID3D12DescriptorHeap *g_heap=nullptr;

unsigned g_w=0,g_h=0,g_mw=0,g_mh=0;
DXGI_FORMAT g_fmt=DXGI_FORMAT_UNKNOWN;
UINT g_inc=0;

// owned resources
ID3D12Resource *g_anchor[2]={};
ID3D12Resource *g_edit[2]={};
ID3D12Resource *g_anchorDepth[2]={};
ID3D12Resource *g_context[3]={};
ID3D12Resource *g_contextTile=nullptr;
ID3D12Resource *g_current=nullptr;      // kept odd frame colour (RGBA16F)
ID3D12Resource *g_pendDepth=nullptr;    // kept odd frame depth nearness (R32F)
ID3D12Resource *g_motion[3]={};         // RG32F UV, motion grid mw x mh
ID3D12Resource *g_depthCur=nullptr;     // R32F nearness full frame
ID3D12Resource *g_depthFull=nullptr;    // R32F nearness full frame (kept odd)
ID3D12Resource *g_pick=nullptr;         // R8_UNORM
ID3D12Resource *g_side1=nullptr;        // RGBA16F
ID3D12Resource *g_sideMatch1=nullptr;   // R32F
ID3D12Resource *g_sideMerged=nullptr;   // RGBA16F
ID3D12Resource *g_shown=nullptr;        // RGBA16F rebuilt odd picture (current+edit)
ID3D12Resource *g_rendered=nullptr;     // RGBA16F network answer of current capture
ID3D12Resource *g_held=nullptr;         // RGBA16F filtered full answer, shown next frame
ID3D12Resource *g_dispHist[2]={};       // RGBA16F display filter history
ID3D12Resource *g_prevInput=nullptr;    // RGBA16F copy of the previous DISPLAYED input (display.comp InputPrev)
ID3D12Resource *g_out=nullptr;          // frame format output

// schedule state: strict period-2 bidirectional, split-style +2 frame display delay.
// Anchor captures happen on one tick, the middle frame is rebuilt on the next
// capture tick from BOTH anchors, and both results are displayed two recordings
// after the content frame they belong to:
//   capture 2k : show anchor 2k-2, rebuild middle 2k-1 (held for next tick)
//   compose 2k+1: show rebuilt middle 2k-1, store intermediate 2k+1
unsigned g_serial=0;
bool g_valid=false;
unsigned g_latest=0;
bool g_pending=false, g_pendValid=false;
unsigned g_pendSlot=0;
bool g_midReady=false;
unsigned g_midMotionSlot=0;
bool g_anchorPending=false, g_anchorPendingValid=false;
unsigned g_anchorPendingBank=0, g_anchorPendingMotion=0;
bool g_dispValid=false;
unsigned g_dispBank=0;
unsigned g_setCounter=0;

struct Track { ID3D12Resource *r; D3D12_RESOURCE_STATES st; };
Track g_track[128]{}; unsigned g_trackN=0;

constexpr UINT kSrv=20, kUav=6, kSlots=kSrv+kUav, kSets=256;

struct consts_t {
    unsigned w,h,mw,mh,dw,dh;
    float mvx,mvy;
    unsigned depth_inv,mode,bank,side,age,valid,prev_motion,cur_motion,ctx_on,disp_valid,codes,aux;
    float pad[12];
};
static_assert(sizeof(consts_t)==32*4,"32 root constants");

const char kShader[] =
R"SH1(
cbuffer C : register(b0) {
  uint gW,gH,gMW,gMH,gDW,gDH;
  float gMvX,gMvY;
  uint gDepthInv,gMode,gBank,gSide,gAge,gValid,gPrevMotion,gCurMotion,gCtxOn,gDispValid,gCodes,gAux;
  float gPad[12];
};
Texture2D<float4> gT0 : register(t0);
Texture2D<float4> gT1 : register(t1);
Texture2D<float4> gT2 : register(t2);
Texture2D<float4> gT3 : register(t3);
Texture2D<float4> gT4 : register(t4);
Texture2D<float4> gT5 : register(t5);
Texture2D<float4> gT6 : register(t6);
Texture2D<float4> gT7 : register(t7);
Texture2D<float4> gT8 : register(t8);
Texture2D<float4> gT9 : register(t9);
Texture2D<float4> gT10 : register(t10);
Texture2D<float4> gT11 : register(t11);
Texture2D<float4> gT12 : register(t12);
Texture2D<float4> gT13 : register(t13);
Texture2D<float4> gT14 : register(t14);
Texture2D<float4> gT15 : register(t15);
Texture2D<float4> gT16 : register(t16);
RWTexture2D<float4> gU0 : register(u0);
RWTexture2D<float4> gU1 : register(u1);

float maxc3(float3 v) { return max(v.r, max(v.g, v.b)); }
float luma3(float3 x) { return dot(x, float3(.2126, .7152, .0722)); }

#if MGPU_PASS==0
// colour copy into RGBA16F working image (game base/network answer -> own RGBA16F)
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float4 c = gT0.Load(int3(p,0));
  gU0[p] = float4(c.rgb, c.a);
}
#endif

#if MGPU_PASS==1
// guides: raw game motion (pixels * mvec_scale at frame size) -> UV in motion grid
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gMW || id.y >= gMH) return;
  int2 p = int2(id.xy);
  int2 s = clamp(int2((float2(p)+0.5f)*float2(gDW,gDH)/float2(gMW,gMH)),
                 int2(0,0), int2((int)gDW-1,(int)gDH-1));
  float2 raw = gT0.Load(int3(s,0)).rg * float2(gMvX,gMvY);
  float2 uv = raw / float2(gW,gH);
  bool ok = isfinite(uv.x) && isfinite(uv.y) &&
            max(abs(raw.x), abs(raw.y)) < 4.0f * max((float)gW,(float)gH);
  gU0[p] = ok ? float4(uv,0.0f,1.0f) : float4(0.0f,0.0f,0.0f,1.0f);
}
#endif

#if MGPU_PASS==2
// raw depth -> full-frame nearness R32F (gDW/gDH = raw depth grid)
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  int2 s = clamp(int2((float2(p)+0.5f)*float2(gDW,gDH)/float2(gW,gH)),
                 int2(0,0), int2((int)gDW-1,(int)gDH-1));
  float z = gT0.Load(int3(s,0)).r;
  float n = (gDepthInv != 0u) ? z : (1.0f - z);
  gU0[p] = float4(n, 0.0f, 0.0f, 1.0f);
}
#endif

#if MGPU_PASS==3
// context.comp: mode 0 nearest depth of each 16x16 tile, mode 1 outline classes
groupshared uint shNear, shFar;
float rel_depth_b(float a, float b) { return (a-b)/max(max(abs(a),abs(b)),1e-7f); }
float depth_ctx(int2 t) { return gT0.Load(int3(t,0)).r; } // full-res nearness
float cls_at(int2 p, int2 n, float z) {
  float2 unit = float2(n)/float2(gW,gH) * (float(gH)/720.0f);
  for (int k=0;k<4;++k) {
    float r = float(2<<k);
    for (int d=0;d<8;++d) {
      float2 o;
      o.x = (d==0||d==1||d==7) ? 1.0f : ((d==3||d==4||d==5) ? -1.0f : 0.0f);
      o.y = (d==1||d==2||d==3) ? 1.0f : ((d==5||d==6||d==7) ? -1.0f : 0.0f);
      if (o.x!=0.0f && o.y!=0.0f) o *= 0.7071f;
      float2 pos = clamp(float2(p) + o*r*unit, float2(0,0), float2(n) - 1.0f);
      int2 t = int2(floor(pos + 0.5f));
      if (rel_depth_b(depth_ctx(t), z) > 0.05f) return float(k);
    }
  }
  return 4.0f;
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID, uint3 gid:SV_GroupID, uint tid:SV_GroupIndex) {
  int2 p = int2(id.xy);
  int2 n = int2(gW,gH);
  int2 pc = min(p, n-1);
  float z = depth_ctx(pc);
  if (tid == 0u) { shNear = 0u; shFar = 0xffffffffu; }
  GroupMemoryBarrierWithGroupSync();
  if (gMode == 0u) {
    InterlockedMax(shNear, asuint(z));
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) gU0[int2(gid.xy)] = float4(asfloat(shNear),0,0,1);
    return;
  }
  int2 tiles = int2(((int)gW+15)/16, ((int)gH+15)/16);
  int2 t0 = int2(gid.xy)*16;
  float2 unit = float2(n)/float2(gW,gH) * (float(gH)/720.0f);
  float2 reach = 16.0f*unit + 0.5f;
  int2 c0 = clamp(int2(floor((float2(t0)-reach)/16.0f)), int2(0,0), tiles-1);
  int2 c1 = clamp(int2(floor((float2(t0+15)+reach)/16.0f)), int2(0,0), tiles-1);
  int2 cn = c1 - c0 + 1;
  bool skip = cn.x*cn.y <= 256;
  if (skip && int(tid) < cn.x*cn.y) {
    int2 tc = c0 + int2(int(tid)%cn.x, int(tid)/cn.x);
    float tv = gT1.Load(int3(tc,0)).r;
    InterlockedMax(shNear, asuint(tv));
  }
  InterlockedMin(shFar, asuint(z));
  GroupMemoryBarrierWithGroupSync();
  skip = skip && rel_depth_b(asfloat(shNear), asfloat(shFar)) <= 0.05f;
  if (p.x >= n.x || p.y >= n.y) return;
  float cls = skip ? 4.0f : cls_at(p, n, z);
  gU0[p] = float4(cls*0.25f, 0, 0, 1);
}
#endif

#if MGPU_PASS==4
// compose.comp mode 1: edit = Rendered - Anchor (anchor coordinates)
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float3 e = gT1.Load(int3(p,0)).rgb - gT0.Load(int3(p,0)).rgb;
  gU0[p] = float4(e, 1.0f);
}
#endif

#if MGPU_PASS==5
// compose.comp mode 4: forward field of kept frame (previous) into next frame (cur)
float2 m4_motion(Texture2D<float4> m, float2 ps) {
  int2 q = clamp(int2(floor((ps+0.5f)/float2(gW,gH)*float2(gMW,gMH))),
                 int2(0,0), int2((int)gMW-1,(int)gMH-1));
  return m.Load(int3(q,0)).rg * float2(gW,gH);
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gMW || id.y >= gMH) return;
  int2 p = int2(id.xy);
  float2 q = (float2(p)+0.5f)/float2(gMW,gMH)*float2(gW,gH) - 0.5f;
  float2 f = -m4_motion(gT0, q);
  for (int k=0;k<4;++k) f = -m4_motion(gT1, q+f);
  gU0[p] = float4(f/float2(gW,gH), 0, 1);
}
#endif

#if MGPU_PASS==6
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  gU0[int2(id.xy)] = gT0.Load(int3(id.xy,0));
}
#endif

#if MGPU_PASS==7
// compose.comp mode 6: near_tap -> Pick
float2 nt_pos(float2 p, int r, int k) {
  float2 o;
  o.x = (k==0||k==1||k==7) ? 1.0f : ((k==3||k==4||k==5) ? -1.0f : 0.0f);
  o.y = (k==1||k==2||k==3) ? 1.0f : ((k==5||k==6||k==7) ? -1.0f : 0.0f);
  o *= (24.0f * float(r) / 3.0f);
  return clamp(p + o, float2(0,0), float2(gW-1,gH-1));
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  float2 p = float2(id.xy);
  int2 pi = int2(p);
  float best = gT0.Load(int3(pi,0)).r;
  uint tap = 0u;
  for (int r=1;r<=3;++r) for (int k=0;k<8;++k) {
    float2 pos = nt_pos(p, r, k);
    int2 ti = int2(pos);
    float z = gT0.Load(int3(ti,0)).r;
    if (z > best*1.05f) { best = z; tap = uint(8*(r-1)+k+1); }
  }
  gU0[pi] = float4(float(tap)/255.0f, 0, 0, 1);
}
#endif

#if MGPU_PASS==8
// compose.comp mode 2 (two-sided rebuild, side 1 / side 2)
struct Tail { float2 q; float zc; float3 halo_e; float halo_w; float3 moved; float deep; float direct; };
struct Donors { float3 total; float mass; float top; float absolute; };
static float4 dbg;
static float match_err;
static float2 near_pick;
float rel_depth(float a, float b) { return (a-b)/max(max(abs(a),abs(b)),1e-7f); }
float4 fetch_clamp(Texture2D<float4> s, int2 p) {
  return s.Load(int3(clamp(p, int2(0,0), int2((int)gW-1,(int)gH-1)), 0));
}
float4 bilin(Texture2D<float4> s, float2 p) {
  int2 a = int2(floor(p)); float2 w = frac(p);
  return lerp(lerp(fetch_clamp(s,a), fetch_clamp(s,a+int2(1,0)), w.x),
              lerp(fetch_clamp(s,a+int2(0,1)), fetch_clamp(s,a+int2(1,1)), w.x), w.y);
}
float3 anchor_at(uint bank, float2 p) {
  if (bank == 0u) return bilin(gT1, p).rgb;
  return bilin(gT2, p).rgb;
}
float3 edit_at(uint bank, float2 p) {
  if (bank == 0u) return bilin(gT3, p).rgb;
  return bilin(gT4, p).rgb;
}
// depth maps are full-res nearness; reference's sampler gives bilinear at p
float anchor_depth_at(uint bank, float2 p) {
  if (bank == 0u) return bilin(gT8, p).r;
  return bilin(gT9, p).r;
}
float2 motion_at(uint bank, float2 p) {
  int2 q = clamp(int2(floor((p+0.5f)/float2(gW,gH)*float2(gMW,gMH))),
                 int2(0,0), int2((int)gMW-1,(int)gMH-1));
  float4 t;
  if (bank == 0u) t = gT5.Load(int3(q,0));
  else if (bank == 1u) t = gT6.Load(int3(q,0));
  else t = gT7.Load(int3(q,0));
  return t.rg * float2(gW,gH);
}
float2 chain(float2 p, uint age) {
  for (uint k=0u;k<age;++k) {
    uint b = (gCurMotion + 3u - k) % 3u;
    p += motion_at(b, p);
  }
  return p;
}
float depth_px8(int2 p) {
  return gT14.Load(int3(clamp(p, int2(0,0), int2((int)gW-1,(int)gH-1)),0)).r;
}
float src_patch_err(uint bank, float2 p, float2 q) {
  float error = 0.0f;
  for (int k=0;k<5;++k) {
    int2 o = (k==0) ? int2(0,0) : (k==1) ? int2(-2,0) : (k==2) ? int2(2,0) : (k==3) ? int2(0,-2) : int2(0,2);
    float3 d = fetch_clamp(gT0, int2(p)+o).rgb - anchor_at(bank, q + float2(o));
    error += dot(d,d);
  }
  return error/15.0f;
}
float2 refine_corr(uint bank, float2 p, float2 q) {
  float2 dq = q-p;
  if (dot(dq,dq) < 1e-8f || q.x < 3.0f || q.y < 3.0f || q.x > (float)gW-4.0f || q.y > (float)gH-4.0f) return q;
  float base = src_patch_err(bank,p,q), best = base;
  float2 selected = q;
  if (base <= 1.0f/(255.0f*255.0f)) return q;
  for (int k=0;k<4;++k) {
    float2 sv = (k==0)? float2(-1,0) : (k==1)? float2(1,0) : (k==2)? float2(0,-1) : float2(0,1);
    float2 v = q + sv;
    float cost = src_patch_err(bank,p,v) + 1.0f/(255.0f*255.0f);
    if (cost < best) { best = cost; selected = v; }
  }
  return selected;
}
float match_error_f(uint bank, float2 p, float2 q) {
  float e = 0.0f;
  for (int k=0;k<5;++k) {
    int2 o = (k==0) ? int2(0,0) : (k==1) ? int2(-2,0) : (k==2) ? int2(2,0) : (k==3) ? int2(0,-2) : int2(0,2);
    float3 d = abs(fetch_clamp(gT0, int2(p)+o).rgb - anchor_at(bank, q + float2(o)));
    e += maxc3(d);
  }
  return e/5.0f;
}
float2 ntap_pos(float2 p, int r, int k) {
  float2 o;
  o.x = (k==0||k==1||k==7) ? 1.0f : ((k==3||k==4||k==5) ? -1.0f : 0.0f);
  o.y = (k==1||k==2||k==3) ? 1.0f : ((k==5||k==6||k==7) ? -1.0f : 0.0f);
  o *= (24.0f * float(r) / 3.0f);
  return clamp(p + o, float2(0,0), float2(gW-1,gH-1));
}
float2 dilated_source(uint bank, float2 p, float2 q) {
  uint tap = uint(round(gT13.Load(int3(int2(p),0)).r * 255.0f));
  float2 pick = (tap==0u) ? p : ntap_pos(p, int(tap-1u)/8+1, int(tap-1u)%8);
  near_pick = pick;
  if (pick.x==p.x && pick.y==p.y) return q;
  float2 alt = p + motion_at(gCurMotion, pick);
  if (match_error_f(bank,p,alt) + 1.0f/255.0f < match_error_f(bank,p,q)) return alt;
  return q;
}
float3 ratio_edit(float3 e, float3 a, float3 c) {
  float g = clamp(-luma3(e)/0.235f, 0.0f, 1.0f);
  return e + g*(c-a)*e/(abs(a) + 4.0f/255.0f);
}
float near_edge_f(float2 p) {
  int2 d = int2(p + 0.5f);
  float zc = fetch_clamp(gT14, d).r;
)SH1"
R"SH2(  float close = zc;
  for (int y=-1;y<=1;++y) for (int x=-1;x<=1;++x)
    close = max(close, fetch_clamp(gT14, d+int2(x,y)).r);
  return smoothstep(0.03f, 0.10f, rel_depth(close, zc));
}
float context_at_f(int bank, float2 p) {
  int2 t = clamp(int2(p + 0.5f), int2(0,0), int2((int)gW-1,(int)gH-1));
  float v = (bank < 0 ? gT10.Load(int3(t,0)).r : (bank == 0 ? gT11.Load(int3(t,0)).r : gT12.Load(int3(t,0)).r));
  return floor(v*4.0f + 0.5f);
}
float context_weight_f(uint bank, float2 p, float2 q) {
  if (q.x==p.x && q.y==p.y) return 1.0f;
  int2 tp = clamp(int2(p + 0.5f), int2(0,0), int2((int)gW-1,(int)gH-1));
  float now = floor(gT10.Load(int3(tp,0)).r * 4.0f + 0.5f);
  int2 tq = clamp(int2(q + 0.5f), int2(0,0), int2((int)gW-1,(int)gH-1));
  float anc = (bank == 0u) ? gT11.Load(int3(tq,0)).r : gT12.Load(int3(tq,0)).r;
  anc = floor(anc * 4.0f + 0.5f);
  float d = now - anc;
  float basew = (d <= 1.0f) ? 1.0f : ((d <= 2.0f) ? 0.3f : 0.05f);
  float fade = smoothstep(60.0f, 80.0f, length(q-p)*(720.0f/float(gH)));
  return lerp(basew, 1.0f, fade);
}
bool reconstruct_head(uint bank, float2 p, float2 q, out float3 e, out Tail t) {
  dbg.w = 1.0f;
  float2 q_own = q;
  near_pick = p;
  if (gAge == 1u && (q.x!=p.x || q.y!=p.y)) q = dilated_source(bank, p, q);
  q = refine_corr(bank, p, q);
  float3 c = fetch_clamp(gT0, int2(p)).rgb;
  float halo_w = 0.0f; float3 halo_e = float3(0,0,0);
  bool near_diff = (near_pick.x!=p.x || near_pick.y!=p.y);
  bool own_diff = (q_own.x!=p.x || q_own.y!=p.y);
  if (gAge == 1u && near_diff && own_diff) {
    float2 qn = p + motion_at(gCurMotion, near_pick);
    float3 cf = anchor_at(bank, q_own), cn = anchor_at(bank, qn);
    float3 dv = cn - cf; float dd = dot(dv,dv);
    float al = clamp(dot(c-cf, dv)/max(dd,1e-8f), 0.0f, 1.0f);
    float3 res = abs(c - (cf + al*dv));
    halo_w = smoothstep(10.0f/255.0f, 16.0f/255.0f, sqrt(dd)) *
             (1.0f - smoothstep(12.0f/255.0f, 24.0f/255.0f, maxc3(res)));
    halo_e = lerp(edit_at(bank, q_own), edit_at(bank, qn), al);
  }
  float direct = 0.0f;
  float zc = gT14.Load(int3(clamp(int2(p), int2(0,0), int2((int)gW-1,(int)gH-1)),0)).r;
  float uncovered_w = smoothstep(0.03f, 0.10f, rel_depth(anchor_depth_at(bank, q), zc));
  float3 moved = ratio_edit(edit_at(bank,q), anchor_at(bank,q), c);
  float3 dc = abs(c - anchor_at(bank,q));
  float err = maxc3(dc);
  float patch_error = 0.0f;
  for (int yy=-1;yy<=1;++yy) for (int xx=-1;xx<=1;++xx) {
    float2 off = float2(xx,yy)*2.0f;
    float3 d = abs(fetch_clamp(gT0, int2(p+off)).rgb - anchor_at(bank, q+off));
    patch_error += maxc3(d);
  }
  err = max(err, patch_error/9.0f);
  match_err = err;
  if (gCtxOn != 0u) match_err = context_weight_f(bank, p, q);
  direct = (1.0f - uncovered_w) * (1.0f - smoothstep(0.01f, 0.04f, err));
  dbg.x = direct; dbg.y = uncovered_w;
  halo_w *= near_edge_f(p);
  dbg.y = uncovered_w * (1.0f - halo_w);
  e = moved;
  if (direct == 1.0f) return true;
  float deep = smoothstep(0.04f, 0.16f, -luma3(edit_at(bank,q)));
  t.q = q; t.zc = zc; t.halo_e = halo_e; t.halo_w = halo_w;
  t.moved = moved; t.deep = deep * (1.0f - uncovered_w) * (1.0f - near_edge_f(p)); t.direct = direct;
  return false;
}
void local_donor(inout Donors d, uint bank, float3 c, float2 q, int x, int y) {
  float2 v = q + float2(x,y);
  if (v.x < 0.0f || v.y < 0.0f || v.x > (float)gW-1.0f || v.y > (float)gH-1.0f) return;
  float3 delta = c - anchor_at(bank, v);
  float logit = -dot(delta,delta)/(3.0f*0.06f*0.06f) - float(x*x+y*y)/8.0f;
  d.absolute += exp(logit);
  if (logit > d.top) { float k = exp(d.top-logit); d.total *= k; d.mass *= k; d.top = logit; }
  float w = exp(logit-d.top);
  d.total += w*edit_at(bank, v);
  d.mass += w;
}
float local_fade_f(float2 p, float2 q) {
  return 1.0f - smoothstep(40.0f, 80.0f, length(q-p)*(720.0f/float(gH)));
}
float3 reconstruct_tail(uint bank, float2 p, Tail t) {
  float3 c = fetch_clamp(gT0, int2(p)).rgb;
  float2 q = t.q; float zc = t.zc;
  float3 rebuilt;
  Donors l; l.total=float3(0,0,0); l.mass=0.0f; l.top=-1e30f; l.absolute=0.0f;
  for (int yy=-2;yy<=2;++yy) for (int xx=-2;xx<=2;++xx) local_donor(l, bank, c, q, xx, yy);
  float wl = (l.mass > 0.0f) ? smoothstep(0.01f, 0.05f, l.absolute) : 0.0f;
  wl *= local_fade_f(p, q);
  float3 local_e = (l.mass > 0.0f) ? l.total/l.mass : float3(0,0,0);
  if (wl >= 1.0f) rebuilt = local_e;
  else {
    float step_size = float(gH)*(16.0f/720.0f);
    float3 total = float3(0,0,0); float mass = 0.0f; float top = -1e30f; float absolute = 0.0f;
    for (int scale=1; scale<=4; scale*=2) {
      if (scale > 1 && absolute >= 0.05f) break;
      for (int yy=-2;yy<=2;++yy) for (int xx=-2;xx<=2;++xx) {
        if (scale > 1 && max(abs(xx),abs(yy)) < 2) continue;
        float2 v = q + float2(xx,yy)*step_size*float(scale);
        if (v.x<0.0f || v.y<0.0f || v.x>(float)gW-1.0f || v.y>(float)gH-1.0f) continue;
        float3 delta = c - anchor_at(bank, v);
        float logit = -dot(delta,delta)/(3.0f*0.06f*0.06f) - float(xx*xx+yy*yy)/8.0f;
        float r = rel_depth(anchor_depth_at(bank,v), zc)/0.05f;
        logit -= r*r;
        absolute += exp(logit);
        if (logit > top) { float k = exp(top-logit); total *= k; mass *= k; top = logit; }
        float w = exp(logit-top);
        total += w*edit_at(bank, v);
        mass += w;
      }
    }
    rebuilt = lerp((mass > 0.0f) ? total/mass : edit_at(bank,q), local_e, wl);
  }
  rebuilt = lerp(rebuilt, t.halo_e, t.halo_w);
  rebuilt = lerp(rebuilt, t.moved, t.deep);
  return lerp(rebuilt, t.moved, t.direct);
}
float half_kept(float x) {
  float a = abs(x);
  if (a >= 6.103515625e-05f)
    return asfloat(asuint(sign(x)*min(a,65504.0f)) & 0xffffe000u);
  return trunc(x*16777216.0f)*5.9604644775390625e-08f;
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  int2 p = int2(id.xy);
  if (p.x >= (int)gW || p.y >= (int)gH) return;
  if (gValid == 0u) return;
  uint bank = gBank;
  float2 source = float2(p);
  // 3x3 stay decision (compose.comp mode 2), computed per pixel
  float sumsx = 0.0f, sumsy = 0.0f;
  float fixed_c = 0.0f;
  uint n0 = 0u;
  for (int yy=-1;yy<=1;++yy) for (int xx=-1;xx<=1;++xx) {
    int2 qq = clamp(p+int2(xx,yy), int2(0,0), int2((int)gW-1,(int)gH-1));
    float2 a = chain(float2(qq), gAge);
    float3 c = fetch_clamp(gT0, qq).rgb;
    float3 aq = anchor_at(bank, float2(qq));
    float3 aq2 = anchor_at(bank, a);
    sumsx += abs(luma3(c - aq));
    sumsy += abs(luma3(c - aq2));
    float fx = maxc3(abs(c - aq));
    if (qq.x == p.x && qq.y == p.y) fixed_c = fx;
    if (fx <= 6.0f/255.0f) ++n0;
  }
  bool fixed_new = (fixed_c <= 6.0f/255.0f) && n0 >= 3u;
  bool stay = fixed_new && (sumsx + 9.0f*(1.0f/255.0f) < sumsy);
  if (!stay) source = chain(float2(p), gAge);
  float3 e; Tail t;
  bool done = reconstruct_head(bank, float2(p), source, e, t);
  if (!done) e = reconstruct_tail(bank, float2(p), t);
  if (gSide == 1u) {
    gU0[p] = float4(e, 1.0f - dbg.y);
    gU1[p] = float4(match_err, 0, 0, 1);
  } else {
    float4 a = gT15.Load(int3(p,0));
    float4 b = float4(half_kept(e.r), half_kept(e.g), half_kept(e.b), half_kept(1.0f - dbg.y));
    float ma = gT16.Load(int3(p,0)).r;
    float mb = half_kept(match_err);
    float wa = a.a, wb = b.a, trust = max(a.a, b.a);
    if (gCtxOn != 0u) { wa *= ma; wb *= mb; }
    float w = wa + wb;
    gU0[p] = (w > 1e-3f) ? float4((wa*a.rgb + wb*b.rgb)/w, trust)
                         : float4(0.5f*(a.rgb + b.rgb), 0.0f);
  }
}
#endif

#if MGPU_PASS==9
// compose.comp mode 3, side 3: fill untrusted pixels of the rebuilt frame
float rel_depth9(float a, float b) { return (a-b)/max(max(abs(a),abs(b)),1e-7f); }
float4 fetch_clamp9(Texture2D<float4> s, int2 p) {
  return s.Load(int3(clamp(p, int2(0,0), int2((int)gW-1,(int)gH-1)),0));
}
float depth_px9(int2 p) {
  return gT2.Load(int3(clamp(p, int2(0,0), int2((int)gW-1,(int)gH-1)),0)).r;
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  int2 p = int2(id.xy);
  if (p.x >= (int)gW || p.y >= (int)gH) return;
  float4 cc = gT0.Load(int3(p,0));
  float4 a = gT1.Load(int3(p,0));
  if (a.a >= 0.999f) { gU0[p] = float4(cc.rgb + a.rgb, cc.a); return; }
  float zp = gT2.Load(int3(p,0)).r;
  float unit = float(gH)/720.0f;
  float3 sum = float3(0,0,0);
  float wsum = 0.0f;
  float radius_last = 3.0f*unit;
  for (int r=0;r<4;++r) {
    float radius = 3.0f*unit*float(1<<r);
    for (int k=0;k<8;++k) {
      float2 dir;
      dir.x = (k==0||k==1||k==7) ? 1.0f : ((k==3||k==4||k==5) ? -1.0f : 0.0f);
      dir.y = (k==1||k==2||k==3) ? 1.0f : ((k==5||k==6||k==7) ? -1.0f : 0.0f);
      if (dir.x!=0.0f && dir.y!=0.0f) dir *= 0.7071f;
      int2 tt = p + int2(round(dir*radius));
      float4 b = fetch_clamp9(gT1, tt);
      float w = b.a*b.a/radius;
      float3 dcf = fetch_clamp9(gT0, tt).rgb - cc.rgb;
      w *= exp(-dot(dcf,dcf)/(2.0f*0.1f*0.1f));
      float rr = rel_depth9(depth_px9(tt), zp)/0.05f;
      w *= exp(-rr*rr);
      sum += w*b.rgb;
      wsum += w;
    }
    radius_last = radius;
    if (wsum > 2.0f/radius) break;
  }
  float have = clamp(wsum*radius_last/2.0f, 0.0f, 1.0f);
  float3 fill = (wsum > 0.0f) ? lerp(a.rgb, sum/wsum, have) : a.rgb;
  gU0[p] = float4(cc.rgb + lerp(fill, a.rgb, a.a), cc.a);
}
#endif

#if MGPU_PASS==10
// display.comp (shipped default display_filter=true; 10-bit/8-bit codes)
float d_reject(float x, float lo, float hi) {
  float a = clamp((x-lo)/(hi-lo), 0.0f, 1.0f);
  return 1.0f - a*a*(3.0f-2.0f*a);
}
float3 d_rgb8(Texture2D<float4> t, int2 p, int2 hi, float CODES) {
  return round(clamp(t.Load(int3(clamp(p, int2(0,0), hi),0)).rgb, 0.0f, 1.0f)*CODES);
}
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  int2 p = int2(id.xy);
  if (p.x >= (int)gW || p.y >= (int)gH) return;
  float CODES = (gCodes != 0u) ? float(gCodes) : 255.0f;
  float K = CODES/255.0f;
  int2 hi = int2((int)gW-1, (int)gH-1);
  float3 I = d_rgb8(gT0, p, hi, CODES);
  float4 nr4 = gT1.Load(int3(p,0));
  float3 E = round(clamp(nr4.rgb, 0.0f, 1.0f)*CODES) - I;
  float3 filtered = E;
  int2 dt = clamp(int2((float2(p)+0.5f)*float2(gDW,gDH)/float2(gW,gH)), int2(0,0), int2((int)gDW-1,(int)gDH-1));
  float z = gT3.Load(int3(dt,0)).r;
  if (isnan(z) || isinf(z)) z = -1.0f;
  if (gDispValid != 0u && z >= 0.0f) {
    int2 mt = clamp(int2((float2(p)+0.5f)*float2(gMW,gMH)/float2(gW,gH)), int2(0,0), int2((int)gMW-1,(int)gMH-1));
    float2 pm = gT2.Load(int3(mt,0)).rg * float2(gW,gH);
    bool mvok = isfinite(pm.x) && isfinite(pm.y) &&
                max(abs(pm.x),abs(pm.y)) < 4.0f*max((float)gW,(float)gH);
    float2 q = float2(p) + pm;
    if (mvok && q.x >= 0.0f && q.y >= 0.0f && q.x < (float)gW-1.0f && q.y < (float)gH-1.0f) {
      q = clamp(q, float2(0,0), float2((float)gW-1.001f,(float)gH-1.001f));
)SH2"
R"SH3(      int2 ip = int2(q); float2 f = q - float2(ip);
      int2 ip1 = min(ip+int2(1,1), hi), ipx = min(ip+int2(1,0), hi), ipy = min(ip+int2(0,1), hi);
      float4 ha = gT4.Load(int3(ip,0)), hb = gT4.Load(int3(ipx,0));
      float4 hc = gT4.Load(int3(ipy,0)), hd = gT4.Load(int3(ip1,0));
      float4 history = lerp(lerp(ha,hb,f.x), lerp(hc,hd,f.x), f.y);
      float3 ia = d_rgb8(gT5, ip, hi, CODES), ib = d_rgb8(gT5, ipx, hi, CODES);
      float3 ic = d_rgb8(gT5, ipy, hi, CODES), idc = d_rgb8(gT5, ip1, hi, CODES);
      float3 oldI = lerp(lerp(ia,ib,f.x), lerp(ic,idc,f.x), f.y);
      float3 si=0.0f, si2=0.0f, se=0.0f, se2=0.0f;
      for (int yy=-1;yy<=1;++yy) for (int xx=-1;xx<=1;++xx) {
        int2 t = clamp(p+int2(xx,yy), int2(0,0), hi);
        float3 v = d_rgb8(gT0, t, hi, CODES);
        float3 e = round(clamp(gT1.Load(int3(t,0)).rgb, 0.0f, 1.0f)*CODES) - v;
        si += v; si2 += v*v; se += e; se2 += e*e;
      }
      float3 mi = si/9.0f, me = se/9.0f;
      float3 vi = max(si2/9.0f - mi*mi, 0.0f);
      float3 ve = max(se2/9.0f - me*me, 0.0f);
      float3 input_error = max(abs(oldI-mi) - 2.0f*sqrt(vi) - 2.0f*K, 0.0f);
      float3 centre_error = abs(oldI - I);
      float dz = abs(history.a - z)/max(max(abs(history.a),abs(z)),1e-7f);
      float w = 0.0f;
      if (history.a >= 0.0f) {
        float ie = max(input_error.r, max(input_error.g, input_error.b));
        float ce = max(centre_error.r, max(centre_error.g, centre_error.b));
        w = 0.75f*d_reject(dz,0.03f,0.12f)*d_reject(ie,1.0f*K,8.0f*K)*d_reject(ce,3.0f*K,12.0f*K);
      }
      float3 radius = max(sqrt(ve), float3(0.5f*K,0.5f*K,0.5f*K));
      float3 carried = history.rgb + (oldI - I);
      float3 clipped = clamp(carried, min(me - radius, E), max(me + radius, E));
      float3 blended = E + (clipped - E)*w;
      filtered = float3(se2.r>0.0f ? blended.r : E.r,
                        se2.g>0.0f ? blended.g : E.g,
                        se2.b>0.0f ? blended.b : E.b);
    }
  }
  gU1[p] = float4(filtered, z);
  float3 col = round(clamp(I + filtered, 0.0f, CODES))/CODES;
  gU0[p] = float4(col, nr4.a);
}
#endif

#if MGPU_PASS==11
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID) {
  if (id.x >= gW || id.y >= gH) return;
  gU0[int2(id.xy)] = gT0.Load(int3(id.xy,0));
}
#endif

)SH3";

void rel(IUnknown *p){ if(p) p->Release(); }
void tr(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){
  if(!r||a==b) return;
  D3D12_RESOURCE_BARRIER x{}; x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource=r;
  x.Transition.StateBefore=a; x.Transition.StateAfter=b; x.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  cl->ResourceBarrier(1,&x);
}
void uav_b(ID3D12GraphicsCommandList *cl,ID3D12Resource *r){
  if(!cl||!r) return;
  D3D12_RESOURCE_BARRIER x{}; x.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV; x.UAV.pResource=r;
  cl->ResourceBarrier(1,&x);
}
void track_add(ID3D12Resource *r,D3D12_RESOURCE_STATES st){
  if(!r||g_trackN>=128) return;
  g_track[g_trackN++]={r,st};
}
void ensure_state(ID3D12GraphicsCommandList *cl,ID3D12Resource *r,D3D12_RESOURCE_STATES want){
  if(!r) return;
  for(unsigned i=0;i<g_trackN;++i) if(g_track[i].r==r){
    if(g_track[i].st!=want){ tr(cl,r,g_track[i].st,want); g_track[i].st=want; }
    return;
  }
  track_add(r,want);
}
D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(unsigned set,unsigned slot){
  D3D12_CPU_DESCRIPTOR_HANDLE h=g_heap->GetCPUDescriptorHandleForHeapStart();
  h.ptr+=(SIZE_T)((set%kSets)*kSlots+slot)*g_inc; return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(unsigned set,unsigned slot){
  D3D12_GPU_DESCRIPTOR_HANDLE h=g_heap->GetGPUDescriptorHandleForHeapStart();
  h.ptr+=(UINT64)((set%kSets)*kSlots+slot)*g_inc; return h;
}
void set_srv(unsigned set,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
  if(!r) return;
  D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
  d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels=1;
  g_dev->CreateShaderResourceView(r,&d,cpu_slot(set,slot));
}
void set_uav(unsigned set,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
  if(!r) return;
  D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.Format=fmt; d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
  g_dev->CreateUnorderedAccessView(r,nullptr,&d,cpu_slot(set,kSrv+slot));
}
void srv_game(unsigned set,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){ set_srv(set,slot,r,fmt); }
void srv_own(ID3D12GraphicsCommandList *cl,unsigned set,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
  if(!r) return; ensure_state(cl,r,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); set_srv(set,slot,r,fmt);
}
void uav_own(ID3D12GraphicsCommandList *cl,unsigned set,unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt){
  if(!r) return; ensure_state(cl,r,D3D12_RESOURCE_STATE_UNORDERED_ACCESS); set_uav(set,slot,r,fmt);
}
HRESULT make_tex(unsigned w,unsigned h,DXGI_FORMAT fmt,ID3D12Resource **out){
  D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=w; d.Height=h;
  d.DepthOrArraySize=1; d.MipLevels=1; d.Format=fmt; d.SampleDesc.Count=1; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  HRESULT hr=g_dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(out));
  if(SUCCEEDED(hr)) track_add(*out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  return hr;
}
bool compile_pso(unsigned pass,ID3D12PipelineState **out){
  HMODULE mod=LoadLibraryW(L"d3dcompiler_47.dll");
  if(!mod){ mgpu::diag::error("[MGPU][BIDI] D3DCompile unavailable; stays OFF."); return false; }
  typedef HRESULT (WINAPI *PFN)(LPCVOID,SIZE_T,LPCSTR,const D3D_SHADER_MACRO*,ID3DInclude*,LPCSTR,LPCSTR,UINT,UINT,ID3DBlob**,ID3DBlob**);
  PFN fn=(PFN)GetProcAddress(mod,"D3DCompile");
  char pb[16]; snprintf(pb,sizeof pb,"%u",pass);
  D3D_SHADER_MACRO macros[2]={{"MGPU_PASS",pb},{nullptr,nullptr}};
  UINT flags=D3DCOMPILE_ENABLE_STRICTNESS|D3DCOMPILE_OPTIMIZATION_LEVEL3;
  ID3DBlob *cs=nullptr,*err=nullptr;
  HRESULT hr=fn?fn(kShader,strlen(kShader),"bidi_dlssnr",macros,nullptr,"main","cs_5_0",flags,0,&cs,&err):E_FAIL;
  if(SUCCEEDED(hr)){
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature=g_rs; pd.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
    hr=g_dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(out));
  }
  if(FAILED(hr)){
    char l[640]; snprintf(l,sizeof l,"[MGPU][BIDI] pass %u shader/PSO failed 0x%08X %s",pass,(unsigned)hr,err?(const char*)err->GetBufferPointer():"");
    mgpu::diag::error(l); rel(cs); rel(err); return false;
  }
  rel(cs); rel(err); return true;
}
void release_all(){
  g_active.store(false);
  rel(g_out); rel(g_held); rel(g_rendered); rel(g_shown); rel(g_prevInput);
  rel(g_side1); rel(g_sideMatch1); rel(g_sideMerged);
  rel(g_pick); rel(g_depthCur); rel(g_depthFull); rel(g_pendDepth); rel(g_current);
  rel(g_contextTile);
  for(int i=0;i<2;++i){ rel(g_anchor[i]); rel(g_edit[i]); rel(g_anchorDepth[i]); rel(g_dispHist[i]); }
  for(int i=0;i<3;++i){ rel(g_context[i]); rel(g_motion[i]); }
  for(int i=0;i<12;++i) rel(g_pso[i]);
  rel(g_heap); rel(g_rs);
  g_out=g_held=g_rendered=g_shown=g_prevInput=g_side1=g_sideMatch1=g_sideMerged=g_pick=g_depthCur=g_depthFull=g_pendDepth=g_current=g_contextTile=nullptr;
  memset(g_anchor,0,sizeof g_anchor); memset(g_edit,0,sizeof g_edit); memset(g_anchorDepth,0,sizeof g_anchorDepth);
  memset(g_context,0,sizeof g_context); memset(g_motion,0,sizeof g_motion); memset(g_dispHist,0,sizeof g_dispHist);
  memset(g_pso,0,sizeof g_pso);
  g_dev=nullptr; g_heap=nullptr; g_rs=nullptr; g_trackN=0; g_setCounter=0;
  g_serial=0; g_valid=false; g_latest=0; g_pending=false; g_pendValid=false; g_pendSlot=0;
  g_midReady=false; g_midMotionSlot=0; g_anchorPending=false; g_anchorPendingValid=false;
  g_anchorPendingBank=0; g_anchorPendingMotion=0;
  g_dispValid=false; g_dispBank=0;
}
bool build_objects(){
  D3D12_DESCRIPTOR_RANGE ranges[2]={};
  ranges[0].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors=kSrv; ranges[0].BaseShaderRegister=0;
  ranges[1].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[1].NumDescriptors=kUav; ranges[1].BaseShaderRegister=0;
  ranges[1].OffsetInDescriptorsFromTableStart=kSrv;
  D3D12_ROOT_PARAMETER rp[2]={};
  rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.ShaderRegister=0; rp[0].Constants.Num32BitValues=32;
  rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges=2;
  rp[1].DescriptorTable.pDescriptorRanges=ranges;
  D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters=2; rsd.pParameters=rp;
  ID3DBlob *sig=nullptr,*err=nullptr;
  HRESULT hr=D3D12SerializeRootSignature(&rsd,D3D_ROOT_SIGNATURE_VERSION_1,&sig,&err);
  if(SUCCEEDED(hr)) hr=g_dev->CreateRootSignature(0,sig->GetBufferPointer(),sig->GetBufferSize(),IID_PPV_ARGS(&g_rs));
  rel(sig); rel(err);
  if(FAILED(hr)){ mgpu::diag::error("[MGPU][BIDI] root signature failed; stays OFF."); return false; }
  for(unsigned p=0;p<12;++p) if(!compile_pso(p,&g_pso[p])) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors=kSets*kSlots; hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  hr=g_dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&g_heap));
  if(FAILED(hr)){ mgpu::diag::error("[MGPU][BIDI] descriptor heap failed."); return false; }
  g_inc=g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  bool ok=true;
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,g_fmt,&g_out));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_held));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_rendered));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_shown));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_prevInput));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_current));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_side1));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_sideMatch1));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_sideMerged));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R8_UNORM,&g_pick));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_depthCur));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_depthFull));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_pendDepth));
  ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R8_UNORM,&g_contextTile));
  for(int i=0;i<2;++i){
    ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_anchor[i]));
    ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_edit[i]));
    ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R32_FLOAT,&g_anchorDepth[i]));
    ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R16G16B16A16_FLOAT,&g_dispHist[i]));
  }
  for(int i=0;i<3;++i){
    ok = ok && SUCCEEDED(make_tex(g_w,g_h,DXGI_FORMAT_R8_UNORM,&g_context[i]));
    ok = ok && SUCCEEDED(make_tex(g_mw,g_mh,DXGI_FORMAT_R32G32_FLOAT,&g_motion[i]));
  }
  if(!ok){ mgpu::diag::error("[MGPU][BIDI] resource allocation failed; stays OFF."); return false; }
  return true;
}

unsigned next_set(){ return (g_setCounter++)%kSets; }
void dispatch16(ID3D12GraphicsCommandList *cl,unsigned pass,const consts_t &c,unsigned set,unsigned gx,unsigned gy){
  ID3D12DescriptorHeap *h[1]={g_heap};
  cl->SetDescriptorHeaps(1,h);
  cl->SetComputeRootSignature(g_rs);
  cl->SetPipelineState(g_pso[pass]);
  cl->SetComputeRoot32BitConstants(0,32,&c,0);
  cl->SetComputeRootDescriptorTable(1,gpu_slot(set,0));
  cl->Dispatch((gx+15u)/16u,(gy+15u)/16u,1u);
}
void bind_base(consts_t &c,ID3D12Resource *base,ID3D12Resource *motion,float msx,float msy,
               ID3D12Resource *depth,bool depth_inv){
  c.w=g_w; c.h=g_h; c.mw=g_mw; c.mh=g_mh; c.mvx=msx; c.mvy=msy;
  c.depth_inv=depth_inv?1u:0u;
  (void)base; (void)motion; (void)depth;
}
void pass_color(ID3D12GraphicsCommandList *cl,const consts_t &c,unsigned set,ID3D12Resource *src,DXGI_FORMAT sfmt,ID3D12Resource *dst){
  srv_game(set,0,src,sfmt); uav_own(cl,set,0,dst,DXGI_FORMAT_R16G16B16A16_FLOAT);
  dispatch16(cl,0,c,set,g_w,g_h); uav_b(cl,dst);
}
void pass_motion(ID3D12GraphicsCommandList *cl,consts_t c,unsigned set,ID3D12Resource *raw,DXGI_FORMAT fmt,
                 unsigned sw,unsigned sh,ID3D12Resource *dst){
  c.mw=g_mw; c.mh=g_mh; c.dw=sw; c.dh=sh;
  srv_game(set,0,raw,fmt); uav_own(cl,set,0,dst,DXGI_FORMAT_R32G32_FLOAT);
  dispatch16(cl,1,c,set,g_mw,g_mh); uav_b(cl,dst);
}
void pass_depth(ID3D12GraphicsCommandList *cl,consts_t c,unsigned set,ID3D12Resource *raw,DXGI_FORMAT fmt,
                unsigned sw,unsigned sh,ID3D12Resource *dst,bool depth_inv){
  c.w=g_w; c.h=g_h; c.dw=sw; c.dh=sh; c.depth_inv=depth_inv?1u:0u;
  srv_game(set,0,raw,fmt); uav_own(cl,set,0,dst,DXGI_FORMAT_R32_FLOAT);
  dispatch16(cl,2,c,set,g_w,g_h); uav_b(cl,dst);
}
void pass_context(ID3D12GraphicsCommandList *cl,consts_t c,unsigned set,ID3D12Resource *dep,ID3D12Resource *ctx){
  c.w=g_w; c.h=g_h;
  // mode 0: tile nearest
  c.mode=0u;
  srv_own(cl,set,0,dep,DXGI_FORMAT_R32_FLOAT);
  uav_own(cl,set,0,g_contextTile,DXGI_FORMAT_R32_FLOAT);
  dispatch16(cl,3,c,set,g_w,g_h); uav_b(cl,g_contextTile);
  // mode 1: classes
  c.mode=1u;
  srv_own(cl,set,0,dep,DXGI_FORMAT_R32_FLOAT);
  srv_own(cl,set,1,g_contextTile,DXGI_FORMAT_R32_FLOAT);
  uav_own(cl,set,0,ctx,DXGI_FORMAT_R8_UNORM);
  dispatch16(cl,3,c,set,g_w,g_h); uav_b(cl,ctx);
}
void pass_out_copy(ID3D12GraphicsCommandList *cl,consts_t c,unsigned set,
                   ID3D12Resource *src,DXGI_FORMAT srcFmt,ID3D12Resource *out,DXGI_FORMAT outFmt){
  c.w=g_w; c.h=g_h;
  srv_own(cl,set,0,src,srcFmt);
  uav_own(cl,set,0,out,outFmt);
  dispatch16(cl,11,c,set,g_w,g_h); uav_b(cl,out);
}
void pass_display(ID3D12GraphicsCommandList *cl,consts_t c,unsigned set,
                  ID3D12Resource *input,DXGI_FORMAT inputFmt,
                  ID3D12Resource *nrIn,DXGI_FORMAT nrFmt,ID3D12Resource *mot,ID3D12Resource *dep,
                  ID3D12Resource *out,DXGI_FORMAT outFmt){
  c.w=g_w; c.h=g_h; c.mw=g_mw; c.mh=g_mh; c.dw=g_w; c.dh=g_h;
  c.disp_valid=g_dispValid?1u:0u;
  c.codes=(g_fmt==DXGI_FORMAT_R10G10B10A2_UNORM)?1023u:255u;
  // display.comp: Input=t0, Nr=t1, Motion=t2, Depth=t3, HistPrev=t4,
  // InputPrev=t5, HistCur=u1, Output=u0. InputPrev is a copy of the previous
  // DISPLAYED frame's Input, not whatever happens to be in g_current now.
  srv_own(cl,set,0,input,inputFmt);
  srv_own(cl,set,1,nrIn,nrFmt);
  srv_own(cl,set,2,mot,DXGI_FORMAT_R32G32_FLOAT);
  srv_own(cl,set,3,dep,DXGI_FORMAT_R32_FLOAT);
  srv_own(cl,set,4,g_dispHist[g_dispBank^1u],DXGI_FORMAT_R16G16B16A16_FLOAT);
  srv_own(cl,set,5,g_prevInput,DXGI_FORMAT_R16G16B16A16_FLOAT);
  uav_own(cl,set,0,out,outFmt);
  uav_own(cl,set,1,g_dispHist[g_dispBank],DXGI_FORMAT_R16G16B16A16_FLOAT);
  dispatch16(cl,10,c,set,g_w,g_h);
  uav_b(cl,out); uav_b(cl,g_dispHist[g_dispBank]);
  // Keep this displayed frame's Input for the next display filter (t5).
  const unsigned set2=next_set();
  srv_own(cl,set2,0,input,inputFmt);
  uav_own(cl,set2,0,g_prevInput,DXGI_FORMAT_R16G16B16A16_FLOAT);
  dispatch16(cl,11,c,set2,g_w,g_h); uav_b(cl,g_prevInput);
  g_dispBank^=1u; g_dispValid=true;
}

bool run_capture(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *neural,
                 ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inv){
  D3D12_RESOURCE_DESC md=motion?motion->GetDesc():D3D12_RESOURCE_DESC{};
  D3D12_RESOURCE_DESC dd=depth?depth->GetDesc():D3D12_RESOURCE_DESC{};
  const bool motion_ok = motion && md.Width>0 && md.Height>0;
  const bool depth_ok = depth && dd.Width>0 && dd.Height>0;
  const unsigned now=g_serial%3u;
  const unsigned bank=g_valid?(g_latest^1u):0u;
  const unsigned past=g_latest;
  const bool had=g_valid;
  consts_t c{}; c.w=g_w; c.h=g_h; c.mw=g_mw; c.mh=g_mh; c.mvx=msx; c.mvy=msy;
  c.depth_inv=depth_inv?1u:0u; c.valid=1u; c.ctx_on=1u;
  // 1) Show the anchor captured on the PREVIOUS capture tick. Under the
  // split-style +2 display schedule run_capture never shows its own new anchor.
  bool baseCopied=false;
  if(had && g_anchorPending){
    const unsigned pb=g_anchorPendingBank;
    if(g_anchorPendingValid){
      pass_display(cl,c,next_set(),g_anchor[pb],DXGI_FORMAT_R16G16B16A16_FLOAT,
                   g_rendered,DXGI_FORMAT_R16G16B16A16_FLOAT,
                   g_motion[g_anchorPendingMotion],g_anchorDepth[pb],g_out,g_fmt);
    }else{
      pass_out_copy(cl,c,next_set(),g_rendered,DXGI_FORMAT_R16G16B16A16_FLOAT,g_out,g_fmt);
    }
  }else{
    // First capture: pass the current game colour through without touching
    // display history; warm-up only, the first anchor appears next tick.
    pass_color(cl,c,next_set(),base,g_fmt,g_anchor[bank]);
    pass_out_copy(cl,c,next_set(),g_anchor[bank],DXGI_FORMAT_R16G16B16A16_FLOAT,g_out,g_fmt);
    baseCopied=true;
  }
  // 2) Capture this tick's anchor: network answer, base colour, depth/context,
  // edit = neural - base. Keep the raw neural answer in g_rendered; it is
  // display-filtered one capture tick later.
  // network answer -> own RGBA16F (neural is UAV on entry, restored)
  tr(cl,neural,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  pass_color(cl,c,next_set(),neural,g_fmt,g_rendered);
  tr(cl,neural,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  // base -> anchor[bank]
  if(!baseCopied) pass_color(cl,c,next_set(),base,g_fmt,g_anchor[bank]);
  // motion -> motion[now]
  if(motion_ok) pass_motion(cl,c,next_set(),motion,md.Format,(unsigned)md.Width,(unsigned)md.Height,g_motion[now]);
  // depth -> depthCur, anchorDepth[bank]
  if(depth_ok){
    pass_depth(cl,c,next_set(),depth,dd.Format,(unsigned)dd.Width,(unsigned)dd.Height,g_depthCur,depth_inv);
    // copy depthCur -> anchorDepth[bank] and depthFull later via pass6
    {
      unsigned set=next_set();
      srv_own(cl,set,0,g_depthCur,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_anchorDepth[bank],DXGI_FORMAT_R32_FLOAT);
      dispatch16(cl,6,c,set,g_w,g_h); uav_b(cl,g_anchorDepth[bank]);
    }
    pass_context(cl,c,next_set(),g_anchorDepth[bank],g_context[1u+bank]);
  }
  // edit bank = rendered - anchor
  {
    unsigned set=next_set();
    srv_own(cl,set,0,g_anchor[bank],DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv_own(cl,set,1,g_rendered,DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav_own(cl,set,0,g_edit[bank],DXGI_FORMAT_R16G16B16A16_FLOAT);
    dispatch16(cl,4,c,set,g_w,g_h); uav_b(cl,g_edit[bank]);
  }
  bool rebuilt=false;
  g_midReady=false;
  const unsigned pendSlot=now;
  const unsigned freeSlot=(now+1u)%3u;
  if(had && g_pending && g_pendValid && motion_ok && depth_ok && g_pendSlot==(now+2u)%3u){
    // two-sided rebuild of the kept odd frame
    {
      unsigned set=next_set();
      srv_own(cl,set,0,g_motion[g_pendSlot],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,1,g_motion[now],DXGI_FORMAT_R32G32_FLOAT);
      uav_own(cl,set,0,g_motion[freeSlot],DXGI_FORMAT_R32G32_FLOAT);
      dispatch16(cl,5,c,set,g_mw,g_mh); uav_b(cl,g_motion[freeSlot]);
    }
    {
      unsigned set=next_set();
      srv_own(cl,set,0,g_pendDepth,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_depthFull,DXGI_FORMAT_R32_FLOAT);
      dispatch16(cl,6,c,set,g_w,g_h); uav_b(cl,g_depthFull);
    }
    {
      unsigned set=next_set();
      srv_own(cl,set,0,g_depthFull,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_pick,DXGI_FORMAT_R8_UNORM);
      dispatch16(cl,7,c,set,g_w,g_h); uav_b(cl,g_pick);
    }
    // side 1: past anchor
    {
      consts_t s=c; s.bank=past; s.side=1u; s.age=1u; s.cur_motion=pendSlot; s.prev_motion=0u;
      unsigned set=next_set();
      srv_own(cl,set,0,g_current,DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,1,g_anchor[0],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,2,g_anchor[1],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,3,g_edit[0],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,4,g_edit[1],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,5,g_motion[0],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,6,g_motion[1],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,7,g_motion[2],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,8,g_anchorDepth[0],DXGI_FORMAT_R32_FLOAT);
      srv_own(cl,set,9,g_anchorDepth[1],DXGI_FORMAT_R32_FLOAT);
      srv_own(cl,set,10,g_context[0],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,11,g_context[1],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,12,g_context[2],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,13,g_pick,DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,14,g_depthFull,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_side1,DXGI_FORMAT_R16G16B16A16_FLOAT);
      uav_own(cl,set,1,g_sideMatch1,DXGI_FORMAT_R32_FLOAT);
      dispatch16(cl,8,s,set,g_w,g_h); uav_b(cl,g_side1); uav_b(cl,g_sideMatch1);
    }
    // side 2: next anchor, merged with side 1
    {
      consts_t s=c; s.bank=bank; s.side=2u; s.age=1u; s.cur_motion=freeSlot; s.prev_motion=now;
      unsigned set=next_set();
      srv_own(cl,set,0,g_current,DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,1,g_anchor[0],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,2,g_anchor[1],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,3,g_edit[0],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,4,g_edit[1],DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,5,g_motion[0],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,6,g_motion[1],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,7,g_motion[2],DXGI_FORMAT_R32G32_FLOAT);
      srv_own(cl,set,8,g_anchorDepth[0],DXGI_FORMAT_R32_FLOAT);
      srv_own(cl,set,9,g_anchorDepth[1],DXGI_FORMAT_R32_FLOAT);
      srv_own(cl,set,10,g_context[0],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,11,g_context[1],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,12,g_context[2],DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,13,g_pick,DXGI_FORMAT_R8_UNORM);
      srv_own(cl,set,14,g_depthFull,DXGI_FORMAT_R32_FLOAT);
      srv_own(cl,set,15,g_side1,DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,16,g_sideMatch1,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_sideMerged,DXGI_FORMAT_R16G16B16A16_FLOAT);
      dispatch16(cl,8,s,set,g_w,g_h); uav_b(cl,g_sideMerged);
    }
    // fill side 3 into shown
    {
      unsigned set=next_set();
      srv_own(cl,set,0,g_current,DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,1,g_sideMerged,DXGI_FORMAT_R16G16B16A16_FLOAT);
      srv_own(cl,set,2,g_depthFull,DXGI_FORMAT_R32_FLOAT);
      uav_own(cl,set,0,g_shown,DXGI_FORMAT_R16G16B16A16_FLOAT);
      dispatch16(cl,9,c,set,g_w,g_h); uav_b(cl,g_shown);
    }
    // Hold the rebuilt middle frame for the compose tick, where it is
    // display-filtered and shown in chronological order. It must NOT touch the
    // display history here, and it must NOT overwrite g_out (this tick shows
    // the previous anchor).
    g_midReady=true;
    g_midMotionSlot=g_pendSlot;
    rebuilt=true;
  }
  // Remember this anchor for the next capture tick. Its raw answer is still in
  // g_rendered and its base/depth/motion stay in anchor[bank]/anchorDepth[bank]/
  // g_motion[now] until then (compose writes a different ring slot).
  g_anchorPending=true;
  g_anchorPendingBank=bank;
  g_anchorPendingMotion=now;
  g_anchorPendingValid=depth_ok && motion_ok;
  g_latest=bank; g_valid=true; g_pending=false; g_pendValid=false;
  // Bridge contract: stream_present_source() treats nr_final as resting in
  // UNORDERED_ACCESS and transitions UAV -> COPY_SOURCE in its own command list.
  // Leaving g_out in NON_PIXEL_SRV here makes that barrier name a stale state
  // (DXGI_ERROR_INVALID_CALL), so keep it in UAV.
  ensure_state(cl,g_out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  return true;
}

bool run_compose(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *motion,
                 float msx,float msy,ID3D12Resource *depth,bool depth_inv){
  D3D12_RESOURCE_DESC md=motion?motion->GetDesc():D3D12_RESOURCE_DESC{};
  D3D12_RESOURCE_DESC dd=depth?depth->GetDesc():D3D12_RESOURCE_DESC{};
  const bool motion_ok = motion && md.Width>0 && md.Height>0;
  const bool depth_ok = depth && dd.Width>0 && dd.Height>0;
  const unsigned now=g_serial%3u;
  consts_t c{}; c.w=g_w; c.h=g_h; c.mw=g_mw; c.mh=g_mh; c.mvx=msx; c.mvy=msy;
  c.depth_inv=depth_inv?1u:0u; c.valid=g_valid?1u:0u; c.ctx_on=1u;
  bool storedCurrent=false;
  // 1) Show the middle frame rebuilt on the previous capture tick. It is
  // display-filtered HERE, in display order, while g_current still holds that
  // middle frame's colour (before the current compose frame overwrites it).
  if(g_midReady){
    pass_display(cl,c,next_set(),g_current,DXGI_FORMAT_R16G16B16A16_FLOAT,
                 g_shown,DXGI_FORMAT_R16G16B16A16_FLOAT,
                 g_motion[g_midMotionSlot],g_depthFull,g_out,g_fmt);
    g_midReady=false;
  }else{
    // Warm-up / missing middle: pass the current game colour through. Also
    // keep g_current for the next rebuild.
    pass_color(cl,c,next_set(),base,g_fmt,g_current);
    storedCurrent=true;
    pass_out_copy(cl,c,next_set(),g_current,DXGI_FORMAT_R16G16B16A16_FLOAT,g_out,g_fmt);
  }
  // 2) Store this intermediate (non-NR) frame for the next capture tick to
  // rebuild from its two anchors.
  if(!storedCurrent) pass_color(cl,c,next_set(),base,g_fmt,g_current);
  if(motion_ok) pass_motion(cl,c,next_set(),motion,md.Format,(unsigned)md.Width,(unsigned)md.Height,g_motion[now]);
  if(depth_ok){
    pass_depth(cl,c,next_set(),depth,dd.Format,(unsigned)dd.Width,(unsigned)dd.Height,g_pendDepth,depth_inv);
    pass_context(cl,c,next_set(),g_pendDepth,g_context[0]);
  }
  g_pendSlot=now; g_pending=true; g_pendValid=motion_ok && depth_ok;
  // Same bridge contract as run_capture: return g_out resting in UAV.
  ensure_state(cl,g_out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  return true;
}

} // namespace

bool active(){ return g_active.load(std::memory_order_acquire); }
bool arm(ID3D12Device *dev,unsigned width,unsigned height,DXGI_FORMAT fmt){
  if(active()&&g_dev==dev&&g_w==width&&g_h==height&&g_fmt==fmt) return true;
  if(!dev||!width||!height) return false;
  release_all();
  g_dev=dev; g_w=width; g_h=height; g_fmt=fmt;
  g_mw=(width+1u)/2u; g_mh=(height+1u)/2u;
  if(!build_objects()){ release_all(); return false; }
  g_active.store(true,std::memory_order_release);
  char l[260]; snprintf(l,sizeof l,
    "[MGPU][BIDI] ARMED %ux%u fmt=%u: DLSSNR-AMD bidirectional two-sided frame reuse (context + compose 4/7/6/2/3 + display; STRICT period 2, split-style +2 display delay; NGX network unsplit).",
    width,height,(unsigned)fmt);
  mgpu::diag::info(l);
  return true;
}
ID3D12Resource *capture(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *neural,
                        ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inv){
  if(!active()||!cl||!base||!neural||!g_out) return nullptr;
  D3D12_RESOURCE_DESC bd=base->GetDesc(),nd=neural->GetDesc();
  if(bd.Width!=g_w||bd.Height!=g_h||nd.Width!=g_w||nd.Height!=g_h) return nullptr;
  bool ok=run_capture(cl,base,neural,motion,msx,msy,depth,depth_inv);
  ++g_serial;
  if(!ok) return nullptr;
  static unsigned long long ncap=0; ++ncap;
  if(ncap==1ull || ncap%300ull==0ull){
    char l[300]; snprintf(l,sizeof l,
      "[MGPU][BIDI][LIVE] captures=%llu valid=%d pending=%d mid=%d disp=%d; two-sided context+compose+display, period=2, +2 delay.",
      ncap,(int)g_valid,(int)g_pending,(int)g_midReady,(int)g_dispValid);
    mgpu::diag::info(l);
  }
  return g_out;
}
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *motion,
                        float msx,float msy,ID3D12Resource *depth,bool depth_inv){
  if(!active()||!cl||!base||!g_out) return nullptr;
  D3D12_RESOURCE_DESC bd=base->GetDesc(); if(bd.Width!=g_w||bd.Height!=g_h) return nullptr;
  ID3D12Resource *r=run_compose(cl,base,motion,msx,msy,depth,depth_inv)?g_out:nullptr;
  ++g_serial;
  return r;
}
void prepare_output_uav(ID3D12GraphicsCommandList *cl){
  if(!cl||!g_out) return;
  ensure_state(cl,g_out,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}
void invalidate(){
  g_valid=false; g_latest=0; g_pending=false; g_pendValid=false; g_pendSlot=0;
  g_midReady=false; g_midMotionSlot=0;
  g_anchorPending=false; g_anchorPendingValid=false;
  g_anchorPendingBank=0; g_anchorPendingMotion=0;
  g_dispValid=false; g_dispBank=0; g_serial=0;
}
void release(){ release_all(); }
void configure(float,float){}
// Compatibility overloads for the newer Pinochio context, which passes a
// frame id. The Silver bidi core is period-2/id-based internally; normal
// every2 Pinochio uses mgpu::reuse2, so the extra id is not needed here.
ID3D12Resource *capture(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *neural,
                        ID3D12Resource *motion,float msx,float msy,ID3D12Resource *depth,bool depth_inv,
                        unsigned long long frame_id){
  (void)frame_id;
  return capture(cl,base,neural,motion,msx,msy,depth,depth_inv);
}
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl,ID3D12Resource *base,ID3D12Resource *motion,
                        float msx,float msy,ID3D12Resource *depth,bool depth_inv,
                        unsigned long long frame_id){
  (void)frame_id;
  return compose(cl,base,motion,msx,msy,depth,depth_inv);
}

}


