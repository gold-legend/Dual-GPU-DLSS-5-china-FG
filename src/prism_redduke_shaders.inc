// RedDukeDev dlss5-nr-amd-custom style residual + displacement-map path.
// Four passes: capture (residual + edges/print), soften (16x16 gain), track
// (displacement map advance with occlusion), compose (surface read + halo +
// mismatch + borrow/fill fallback).
const char kPrismRdCaptureShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gBase : register(t0);
Texture2D<float4> gNeural : register(t1);
Texture2D<float4> gDepth : register(t2);
Texture2D<float4> gOldRes : register(t3);
Texture2D<float4> gOldMap : register(t4);
RWTexture2D<float4> gRes : register(u0);
RWTexture2D<float4> gEdge : register(u1);
RWTexture2D<float4> gMap : register(u2);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
static const float GONE = 1e9;
bool gone(float2 d) { return d.x >= 1e8; }
static const int EDGE_STEPS = 5;
static const float EDGE_DISTANCE[EDGE_STEPS] = {1, 2, 4, 6, 8};
static const float EDGE_REACH = 10.0;
static const float2 EDGE_DIRECTIONS[8] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
                                          float2(0.7071, 0.7071), float2(-0.7071, 0.7071),
                                          float2(0.7071, -0.7071), float2(-0.7071, -0.7071)};
float3 Dec(float3 c) { c = saturate(c); return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float closeness(float d) { return (gDepthInv != 0u) ? d : 1.0 - d; }
float pack_depth(float d) { return log2(max(closeness(d), 1e-30)); }
float unpack_depth(float p) { float c = exp2(p); return (gDepthInv != 0u) ? c : 1.0 - c; }
bool continues(float before, float now, float nearer, float farther)
{
  float wb = closeness(before);
  float wn = closeness(now);
  if (max(wb, wn) < 1e-12) return true;
  float ratio = wb / max(wn, 1e-12);
  return ratio <= 1.0 + nearer && ratio * (1.0 + farther) >= 1.0;
}
float DepthAtPx(int2 p)
{
  int2 d = clamp(int2((float2(p) + 0.5) / float2(gW, gH) * float2(gDW, gDH)),
                 int2(0, 0), int2(gDW, gDH) - int2(1, 1));
  return gDepth.Load(int3(d, 0)).r;
}
float edge_distance(Texture2D<float4> depth_of, float2 uv, float2 texel)
{
  float here = closeness(depth_of.SampleLevel(point_clamp, uv, 0).r);
  float found = EDGE_REACH;
  [unroll] for (int j = EDGE_STEPS - 1; j >= 0; --j)
  {
    [unroll] for (int i = 0; i < 8; ++i)
    {
      float2 spot = clamp(uv + EDGE_DIRECTIONS[i] * EDGE_DISTANCE[j] * texel, 0.0, 1.0);
      float there = closeness(depth_of.SampleLevel(point_clamp, spot, 0).r);
      if (there > here * 1.25 + 1e-12) found = EDGE_DISTANCE[j];
    }
  }
  return found;
}
float3 print3(float3 n) { return float3(Luma(n), n.r - n.g, n.b - n.g); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float2 uv = (float2(p) + 0.5) / float2(gW, gH);
  float4 b = gBase.Load(int3(p, 0));
  float4 n = gNeural.Load(int3(p, 0));
  // RedDukeDev ENCODING_DISPLAY: the network and the composition work in
  // the display-encoded proxy itself; residual = out - in there, not linear.
  float3 bl = saturate(b.rgb);
  float3 nl = saturate(n.rgb);
  float3 r = nl - bl;
  float depth = DepthAtPx(p);
  // EMA the residual over successive full NR captures. This removes the
  // cadence sawtooth (1/bf, 2/bf, 1 -> reset) that looked like static flicker
  // in the low-resolution neural image, while still letting lighting changes
  // converge without ever snapping in one frame.
  if ((gMode & 1u) != 0u)
  {
    float2 d = gOldMap.Load(int3(p, 0)).rg;
    float2 at = uv + d / float2(gW, gH);
    if (!gone(d) && all(at >= 0.0) && all(at <= 1.0))
    {
      float4 v = gOldRes.SampleLevel(linear_clamp, at, 0);
      if (continues(unpack_depth(v.a), depth, 0.10, 0.50))
        r = lerp(v.rgb, r, saturate(gF0));
    }
  }
  gRes[p] = float4(r, pack_depth(depth));
  gEdge[p] = float4(edge_distance(gDepth, uv, 1.0 / float2(gW, gH)), print3(saturate(b.rgb)));
  gMap[p] = float4(0.0, 0.0, 0.0, 0.0);
})SHADER";

const char kPrismRdSoftenShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gBase : register(t0);
Texture2D<float4> gNeural : register(t1);
RWTexture2D<float4> gGain : register(u0);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
float3 Dec(float3 c) { c = saturate(c); return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gMW || id.y >= gMH) return;
  float3 after = 0.0, before = 0.0;
  [unroll] for (int j = 0; j < 8; ++j)
  [unroll] for (int i = 0; i < 8; ++i)
  {
    float2 uv = (float2(id.xy) * 16.0 + float2(i, j) * 2.0 + 1.0) / float2(gW, gH);
    after += saturate(gNeural.SampleLevel(point_clamp, uv, 0).rgb);
    before += saturate(gBase.SampleLevel(point_clamp, uv, 0).rgb);
  }
  const float floor_sum = 64.0 * 0.02;
  gGain[id.xy] = float4(clamp((after + floor_sum) / (before + floor_sum), 0.25, 4.0), 1.0);
})SHADER";

const char kPrismRdTrackShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
Texture2D<float4> gMapPrev : register(t0);
Texture2D<float4> gDepth : register(t1);
Texture2D<float4> gMotion : register(t2);
Texture2D<float4> gDepthPrev : register(t3);
RWTexture2D<float4> gMapNext : register(u0);
RWTexture2D<float4> gDepthNext : register(u1);
SamplerState point_clamp : register(s1);
static const float GONE = 1e9;
bool gone(float2 d) { return d.x >= 1e8; }
float closeness(float d) { return (gDepthInv != 0u) ? d : 1.0 - d; }
bool continues(float before, float now, float nearer, float farther)
{
  float wb = closeness(before);
  float wn = closeness(now);
  if (max(wb, wn) < 1e-12) return true;
  float ratio = wb / max(wn, 1e-12);
  return ratio <= 1.0 + nearer && ratio * (1.0 + farther) >= 1.0;
}
float DepthAt(int2 p)
{
  int2 d = clamp(p, int2(0, 0), int2(gDW, gDH) - int2(1, 1));
  return gDepth.Load(int3(d, 0)).r;
}
float2 nearest_motion(float2 uv)
{
  float2 best = uv;
  if (gDepthValid != 0u)
  {
    // RedDukeDev samples the depth at the network's pixel spacing, not at
    // the native depth buffer's spacing (there the 3x3 footprint is wider).
    const float2 texel = 1.0 / float2(gW, gH);
    float nearest = -1.0;
    [unroll] for (int j = -1; j <= 1; ++j)
    [unroll] for (int i = -1; i <= 1; ++i)
    {
      float2 q = clamp(uv + float2(i, j) * texel, 0.0, 1.0);
      float c = closeness(gDepth.SampleLevel(point_clamp, q, 0).r);
      if (c > nearest) { nearest = c; best = q; }
    }
  }
  int2 mp = clamp(int2(best * float2(gMW, gMH)), int2(0, 0), int2(gMW, gMH) - int2(1, 1));
  return gMotion.Load(int3(mp, 0)).rg * float2(gMvX, gMvY);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float2 uv = (float2(p) + 0.5) / float2(gW, gH);
  float2 mv = nearest_motion(uv);
  float depth = (gDepthValid != 0u) ? DepthAt(p) : 1.0;
  if ((gMode & 1u) != 0u) gDepthNext[p] = float4(depth, 0.0, 0.0, 0.0);
  float2 from = float2(p) + 0.5 + mv;
  float2 d = float2(GONE, 0.0);
  if (all(from >= 0.0) && all(from < float2(gW, gH)))
  {
    int2 at = int2(from);
    float before = gDepthPrev.Load(int3(at, 0)).r;
    bool seen = ((gHistory & 2u) == 0u) || continues(before, depth, 0.10, 0.30);
    float2 earlier = ((gHistory & 1u) != 0u) ? float2(0.0, 0.0) : gMapPrev.Load(int3(at, 0)).rg;
    if (seen && !gone(earlier)) d = mv + earlier;
  }
  gMapNext[p] = float4(d, 0.0, 0.0);
})SHADER";

const char kPrismRdComposeShader[] = R"SHADER(cbuffer C : register(b0)
{
  uint gW, gH, gMW, gMH;
  uint gDW, gDH, gHistory, gDepthValid;
  float gMvX, gMvY, gDepthTol, gColourTol;
  uint gDepthInv, gMode, gHaveShown, gPad0;
  float gSpreadAmount, gF0, gF1, gF2;
};
static const uint F_IDENTITY = 1;
static const uint F_PREVIOUS = 2;
static const uint F_FILL = 4;
static const uint F_EDGES = 8;
static const uint F_SHOWTRACK = 16;
Texture2D<float4> gBase : register(t0);
Texture2D<float4> gGain : register(t1);
Texture2D<float4> gResPrev : register(t2);
Texture2D<float4> gRes : register(t3);
Texture2D<float4> gMapApp : register(t4);
Texture2D<float4> gDepth : register(t5);
Texture2D<float4> gMapPrev : register(t6);
Texture2D<float4> gEdgeApp : register(t8);
Texture2D<float4> gEdgePrev : register(t9);
RWTexture2D<float4> gOut : register(u0);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
static const float GONE = 1e9;
static const float EDGE_REACH = 10.0;
static const int EDGE_STEPS = 5;
static const float EDGE_DISTANCE[EDGE_STEPS] = {1, 2, 4, 6, 8};
static const float2 EDGE_DIRECTIONS[8] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
                                          float2(0.7071, 0.7071), float2(-0.7071, 0.7071),
                                          float2(0.7071, -0.7071), float2(-0.7071, -0.7071)};
static const int REACHES = 9;
static const float REACH[REACHES] = {6, 12, 24, 48, 96, 192, 384, 768, 1536};
static const int FILL_REACHES = 16;
static const float FILL_REACH[FILL_REACHES] = {4, 6, 9, 13, 19, 28, 42, 63, 94, 141, 211, 316, 474, 711, 1066, 1600};
static const float FILL_FADE = 768.0;
static const float HALO_REACH[4] = {4, 8, 12, 16};
bool gone(float2 d) { return d.x >= 1e8; }
float3 Dec(float3 c) { c = saturate(c); return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 Enc(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float closeness(float d) { return (gDepthInv != 0u) ? d : 1.0 - d; }
float pack_depth(float d) { return log2(max(closeness(d), 1e-30)); }
float unpack_depth(float p) { float c = exp2(p); return (gDepthInv != 0u) ? c : 1.0 - c; }
float DepthAtPx(int2 p)
{
  int2 d = clamp(int2((float2(p) + 0.5) / float2(gW, gH) * float2(gDW, gDH)),
                 int2(0, 0), int2(gDW, gDH) - int2(1, 1));
  return gDepth.Load(int3(d, 0)).r;
}
bool same_depth(float a, float b, float tolerance)
{
  float apart = abs(a - b);
  return apart <= max(tolerance * max(abs(a), abs(b)), 1e-9) &&
         apart <= max(tolerance * max(abs(1.0 - a), abs(1.0 - b)), 1e-9);
}
bool same_surface(float a, float b) { return same_depth(a, b, 0.05); }
bool continues(float before, float now, float nearer, float farther)
{
  float wb = closeness(before);
  float wn = closeness(now);
  if (max(wb, wn) < 1e-12) return true;
  float ratio = wb / max(wn, 1e-12);
  return ratio <= 1.0 + nearer && ratio * (1.0 + farther) >= 1.0;
}
float edge_distance(Texture2D<float4> depth_of, float2 uv, float2 texel)
{
  float here = closeness(depth_of.SampleLevel(point_clamp, uv, 0).r);
  float found = EDGE_REACH;
  [unroll] for (int j = EDGE_STEPS - 1; j >= 0; --j)
  {
    [unroll] for (int i = 0; i < 8; ++i)
    {
      float2 spot = clamp(uv + EDGE_DIRECTIONS[i] * EDGE_DISTANCE[j] * texel, 0.0, 1.0);
      float there = closeness(depth_of.SampleLevel(point_clamp, spot, 0).r);
      if (there > here * 1.25 + 1e-12) found = EDGE_DISTANCE[j];
    }
  }
  return found;
}
float3 print3(float3 n) { return float3(Luma(n), n.r - n.g, n.b - n.g); }
float3 apply_residual(float3 proxy, float3 r)
{
  float travel = 1.0;
  [unroll] for (int i = 0; i < 3; ++i)
  {
    if (r[i] > 1e-6) travel = min(travel, (1.0 - proxy[i]) / r[i]);
    else if (r[i] < -1e-6) travel = min(travel, -proxy[i] / r[i]);
  }
  return proxy + saturate(travel) * r;
}
float3 to_oklab(float3 c)
{
  float3 lms = float3(dot(c, float3(0.4122214708, 0.5363325363, 0.0514459929)),
                      dot(c, float3(0.2119034982, 0.6806995451, 0.1073969566)),
                      dot(c, float3(0.0883024619, 0.2817188376, 0.6299787005)));
  lms = sign(lms) * pow(abs(lms), 1.0 / 3.0);
  return float3(dot(lms, float3(0.2104542553, 0.7936177850, -0.0040720468)),
                dot(lms, float3(1.9779984951, -2.4285922050, 0.4505937099)),
                dot(lms, float3(0.0259040371, 0.7827717662, -0.8086757660)));
}
float3 from_oklab(float3 lab)
{
  float3 lms = float3(dot(lab, float3(1.0, 0.3963377774, 0.2158037573)),
                      dot(lab, float3(1.0, -0.1055613458, -0.0638541728)),
                      dot(lab, float3(1.0, -0.0894841775, -1.2914855480)));
  lms = lms * lms * lms;
  return float3(dot(lms, float3(4.0767416621, -3.3077115913, 0.2309699292)),
                dot(lms, float3(-1.2684380046, 2.6097574011, -0.3413193965)),
                dot(lms, float3(-0.0041960863, -0.7034186147, 1.7076147010)));
}
float3 into_gamut(float3 c)
{
  float y = Luma(c);
  float3 scale = c < 0.0 ? y / max(y - c, 1e-8) : 1.0;
  float k = saturate(min(scale.r, min(scale.g, scale.b)));
  float3 result = y <= 1e-8 ? max(c, 0.0) : (k >= 1.0 ? c : y + (c - y) * k);
  return all(isfinite(result)) ? result : 0.0;
}
float3 with_hue(float3 c, float3 hue_of)
{
  float3 lab = to_oklab(c);
  float2 ab = to_oklab(hue_of).yz;
  float target = length(ab);
  lab.yz = target > 1e-5 ? ab / target * length(lab.yz) : 0.0;
  return into_gamut(from_oklab(lab));
}
float3 proxy_of(float3 normalised)
{
  normalised = max(normalised, 0.0);
  return saturate(normalised);
}
float3 compose_color(float3 frame, float3 r)
{
  float3 proxy = proxy_of(frame);
  float3 answer = apply_residual(proxy, r);
  float frame_y = Luma(frame);
  float proxy_y = Luma(proxy);
  float answer_y = Luma(answer);
  float ratio = frame_y < proxy_y ? frame_y / max(proxy_y, 1e-6)
                                  : (answer_y + (frame_y - proxy_y)) / max(answer_y, 1e-5);
  float3 detailed = with_hue(answer * ratio, answer);
  const float floor_y = 1.0 / 512.0;
  float change = (Luma(detailed) + floor_y) / (frame_y + floor_y);
  float guard = max(gF1, 1.0);
  float bounded = clamp(change, 1.0 / guard, guard);
  detailed *= bounded / max(change, 1e-6);
  return answer_y <= 1e-5 ? frame : detailed;
}
float3 surface_read(Texture2D<float4> residual, float2 at, float depth, float2 texel)
{
  const float2 pos = at / texel - 0.5;
  const float2 f = pos - floor(pos);
  const int2 i0 = int2(floor(pos));
  uint w, h;
  residual.GetDimensions(w, h);
  float3 sum = 0.0;
  float weight = 0.0;
  [unroll] for (int k = 0; k < 4; ++k)
  {
    const int2 o = int2(k & 1, k >> 1);
    const int2 t = clamp(i0 + o, int2(0, 0), int2(w, h) - 1);
    const float4 v = residual.Load(int3(t, 0));
    const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
    const float wd = continues(unpack_depth(v.a), depth, 0.10, 0.5) ? 1.0 : 0.0;
    sum += v.rgb * wb * wd;
    weight += wb * wd;
  }
  return weight > 1e-3 ? sum / weight : residual.SampleLevel(linear_clamp, at, 0).rgb;
}
float3 without_halo(Texture2D<float4> residual, Texture2D<float4> edges, float2 at, float now, float2 texel,
                    float3 r, inout float taken)
{
  float then = edges.SampleLevel(point_clamp, at, 0).r;
  if (then >= EDGE_REACH && now >= EDGE_REACH) return r;
  float moved = saturate((abs(then - now) - 1.0) / 2.0);
  if (moved <= 0.0) return r;
  float depth = unpack_depth(residual.SampleLevel(point_clamp, at, 0).a);
  float3 sum = 0.0;
  float count = 0.0;
  [unroll] for (int j = 0; j < 4; ++j)
  {
    if (count > 0.0) continue;
    [unroll] for (int i = 0; i < 8; ++i)
    {
      float2 spot = at + EDGE_DIRECTIONS[i] * (then + HALO_REACH[j]) * texel;
      if (any(spot < 0.0) || any(spot > 1.0)) continue;
      float4 v = residual.SampleLevel(point_clamp, spot, 0);
      if (edges.SampleLevel(point_clamp, spot, 0).r < EDGE_REACH) continue;
      if (!continues(unpack_depth(v.a), depth, 0.15, 0.15)) continue;
      sum += v.rgb;
      count += 1.0;
    }
  }
  if (count > 0.0) taken = max(taken, moved);
  return count > 0.0 ? lerp(r, sum / count, moved) : r;
}
float mismatch(float3 seen, float3 lo, float3 hi)
{
  float3 off = max(max(lo - seen, seen - hi), 0.0);
  float light = saturate((off.x - 0.02 - 0.05 * max(seen.x, hi.x)) / 0.05);
  float colour = saturate((max(off.y, off.z) - 0.03) / 0.05);
  return max(light, colour);
}
void around(int2 p, int step, out float3 lo, out float3 hi)
{
  lo = 1e9;
  hi = -1e9;
  [unroll] for (int j = -1; j <= 1; ++j)
  [unroll] for (int i = -1; i <= 1; ++i)
  {
    int2 q = clamp(p + int2(i, j) * step, int2(0, 0), int2(gW, gH) - 1);
    float3 y = print3(saturate(gBase.Load(int3(q, 0)).rgb));
    lo = min(lo, y);
    hi = max(hi, y);
  }
}
bool borrow(Texture2D<float4> residual, Texture2D<float4> map, float2 uv, float depth, out float3 r, out float2 from)
{
  const float2 texel = 1.0 / float2(gW, gH);
  r = 0.0;
  from = uv;
  bool found = false;
  [loop] for (int j = 0; j < REACHES && !found; ++j)
  {
    [loop] for (int i = 0; i < 8 && !found; ++i)
    {
      float2 spot = uv + EDGE_DIRECTIONS[i] * REACH[j] * texel;
      if (any(spot < 0.0) || any(spot > 1.0)) continue;
      float2 d = map.SampleLevel(point_clamp, spot, 0).rg;
      if (gone(d) || !same_surface(DepthAtPx(int2(spot * float2(gW, gH))), depth)) continue;
      float2 at = uv + d * texel;
      if (any(at < 0.0) || any(at > 1.0)) continue;
      if (!continues(unpack_depth(residual.SampleLevel(point_clamp, at, 0).a), depth, 0.10, 0.5)) continue;
      r = residual.SampleLevel(linear_clamp, at, 0).rgb;
      from = at;
      found = true;
    }
  }
  return found;
}
bool fill_in(float2 uv, float depth, out float3 gain)
{
  const float2 texel = 1.0 / float2(gW, gH);
  float3 sum = 0.0;
  float count = 0.0;
  [loop] for (int i = 0; i < 8; ++i)
  {
    [loop] for (int j = 0; j < FILL_REACHES; ++j)
    {
      float2 spot = uv + EDGE_DIRECTIONS[i] * FILL_REACH[j] * texel;
      if (any(spot < 0.0) || any(spot > 1.0)) break;
      float2 d = gMapApp.SampleLevel(point_clamp, spot, 0).rg;
      const float there = DepthAtPx(int2(spot * float2(gW, gH)));
      if (gone(d) || !same_depth(there, depth, 0.25)) continue;
      float2 at = spot + d * texel;
      if (any(at < 0.0) || any(at > 1.0)) continue;
      const float trust = exp(-FILL_REACH[j] / FILL_FADE);
      sum += 1.0 + (gGain.SampleLevel(linear_clamp, at, 0).rgb - 1.0) * trust;
      count += 1.0;
      break;
    }
  }
  gain = count > 0.0 ? sum / count : 1.0;
  return count > 0.0;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= gW || id.y >= gH) return;
  int2 p = int2(id.xy);
  float2 uv = (float2(p) + 0.5) / float2(gW, gH);
  float2 texel = 1.0 / float2(gW, gH);
  float4 c = gBase.Load(int3(p, 0));
  float4 result = c;
  float2 d = ((gMode & F_IDENTITY) != 0u) ? float2(0.0, 0.0) : gMapApp.SampleLevel(point_clamp, uv, 0).rg;
  float2 at = uv + d * texel;
  // ENCODING_DISPLAY: the frame stays display encoded, as the network saw it.
  float3 frame = max(c.rgb, 0.0);
  float depth_now = DepthAtPx(p);
  float3 r = 0.0;
  float3 tint = 0.0;
  if (!gone(d) && all(at >= 0.0) && all(at <= 1.0))
  {
    r = ((gMode & F_FILL) != 0u) ? surface_read(gRes, at, depth_now, texel)
                                  : gRes.SampleLevel(linear_clamp, at, 0).rgb;
    float now = ((gMode & F_EDGES) != 0u) ? edge_distance(gDepth, uv, texel) : EDGE_REACH;
    float halo = 0.0;
    float3 light = saturate(frame) * (gGain.SampleLevel(linear_clamp, at, 0).rgb - 1.0);
    if ((gMode & F_EDGES) != 0u) r = without_halo(gRes, gEdgeApp, at, now, texel, r, halo);
    float3 lo = 0.0, hi = 1.0;
    float wrong = 0.0;
    if ((gMode & F_EDGES) != 0u)
    {
      around(p, 1, lo, hi);
      wrong = mismatch(gEdgeApp.SampleLevel(linear_clamp, at, 0).gba, lo, hi);
      r = lerp(r, light, wrong);
    }
    if ((gMode & F_PREVIOUS) != 0u && gSpreadAmount < 1.0)
    {
      float2 od = gMapPrev.SampleLevel(point_clamp, uv, 0).rg;
      float2 there = uv + od * texel;
      if (!gone(od) && all(there >= 0.0) && all(there <= 1.0))
      {
        float3 before = ((gMode & F_FILL) != 0u) ? surface_read(gResPrev, there, depth_now, texel)
                                                 : gResPrev.SampleLevel(linear_clamp, there, 0).rgb;
        if ((gMode & F_EDGES) != 0u)
        {
          before = without_halo(gResPrev, gEdgePrev, there, now, texel, before, halo);
          float wb = mismatch(gEdgePrev.SampleLevel(linear_clamp, there, 0).gba, lo, hi);
          before = lerp(before, light, wb);
          wrong = max(wrong, wb * (1.0 - gSpreadAmount));
        }
        r = lerp(before, r, gSpreadAmount);
      }
    }
    tint = float3(0.3, 0.3, 0.0) * halo;
    tint = lerp(tint, float3(0.35, 0.15, 0.0), wrong);
  }
  else if ((gMode & F_FILL) != 0u)
  {
    float2 older = ((gMode & F_PREVIOUS) != 0u) ? gMapPrev.SampleLevel(point_clamp, uv, 0).rg : float2(GONE, 0.0);
    float2 there = uv + older * texel;
    float2 from;
    float halo = 0.0;
    bool found = true;
    float3 seen = 0.0;
    bool checked = false;
    if (borrow(gRes, gMapApp, uv, depth_now, r, from))
    {
      if ((gMode & F_EDGES) != 0u)
      {
        r = without_halo(gRes, gEdgeApp, from, EDGE_REACH, texel, r, halo);
        seen = gEdgeApp.SampleLevel(linear_clamp, from, 0).gba;
        checked = true;
      }
      tint = float3(0.0, 0.25, 0.25);
    }
    else if (!gone(older) && all(there >= 0.0) && all(there <= 1.0))
    {
      r = gResPrev.SampleLevel(linear_clamp, there, 0).rgb;
      if ((gMode & F_EDGES) != 0u && (gMode & F_PREVIOUS) != 0u)
      {
        r = without_halo(gResPrev, gEdgePrev, there, edge_distance(gDepth, uv, texel), texel, r, halo);
        seen = gEdgePrev.SampleLevel(linear_clamp, there, 0).gba;
        checked = true;
      }
      tint = float3(0.0, 0.0, 0.3);
    }
    else if ((gMode & F_PREVIOUS) != 0u && borrow(gResPrev, gMapPrev, uv, depth_now, r, from))
    {
      if ((gMode & F_EDGES) != 0u)
      {
        r = without_halo(gResPrev, gEdgePrev, from, EDGE_REACH, texel, r, halo);
        seen = gEdgePrev.SampleLevel(linear_clamp, from, 0).gba;
        checked = true;
      }
      tint = float3(0.0, 0.0, 0.3);
    }
    else
    {
      found = false;
    }
    if (halo > 0.0) tint = lerp(tint, float3(0.3, 0.3, 0.0), halo);
    float wrong = 0.0;
    if (found && checked)
    {
      float3 lo, hi;
      around(p, 1, lo, hi);
      wrong = mismatch(seen, lo, hi);
    }
    if (!found || wrong > 0.0)
    {
      float3 gain = 1.0;
      const bool lit = fill_in(uv, depth_now, gain);
      const float3 light = saturate(frame) * (gain - 1.0);
      if (found)
      {
        r = lerp(r, light, wrong);
        tint = lerp(tint, float3(0.35, 0.15, 0.0), wrong);
      }
      else
      {
        r = light;
        tint = lit ? float3(0.0, 0.25, 0.0) : float3(0.25, 0.0, 0.0);
      }
    }
  }
  else
  {
    tint = float3(0.25, 0.0, 0.0);
  }
  if ((gMode & F_SHOWTRACK) == 0u) tint = 0.0;
  r *= gF2;
  float3 composed = compose_color(frame, r);
  result.rgb = saturate(max(composed, 0.0)) + tint;
  result.a = 1.0;
  gOut[p] = result;
})SHADER";