#pragma once

// NR frame-reuse (OptiScaler F5 style): run DLSS-NR every N frames, and on the
// skipped frames carry the last NR detail onto the current game colour with the
// real motion vectors. No old picture is presented as colour and no reprojected
// pixels are fed back to NGX.

#include <windows.h>
#include <d3d12.h>

namespace mgpu::reuse
{
bool arm(ID3D12Device *dev, unsigned width, unsigned height, DXGI_FORMAT fmt);
bool active();

// F5 quality parameters (defaults match OptiScaler F5 0.1.30). Read once at startup.
void configure(float depth_tol, float clip_gamma, float clip_falloff, float sigma_floor,
               float motion_reject, float steady, float fill, float fill_radius_1080);
void configure_guard(float max_dropped);
// Prism Core 1.5.1 / Quasar 1.10.1 style carry: log2(neural/base) edit, a
// landed-edit texture, a depth-checked warp back to the launch frame, same-depth
// hole fill, Stability on the landed blend and narrow-band Steady on full frames.
void configure_prism(bool enabled, float stability, float steady, float steady_band,
                     bool prefer_real_mv = false);
void set_cadence(unsigned cadence);

// Full NR frame: capture detail = neural - base, then show the F5-spread full
// frame (1/3 new + 2/3 previous shown) along the current motion vectors.
// base/motion/depth stay NON_PIXEL_SHADER_RESOURCE; neural is UAV on entry and
// restored. Returns the displayed texture resting in NON_PIXEL_SHADER_RESOURCE,
// or nullptr when no edit was captured (module inactive or size mismatch).
ID3D12Resource *capture(ID3D12GraphicsCommandList *cl, ID3D12Resource *base,
                        ID3D12Resource *neural, ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted);

// Reuse frame: warp the stored detail onto the current base with the current
// frame's real motion vectors, depth and colour gating. Returns an owned texture
// resting in NON_PIXEL_SHADER_RESOURCE, or nullptr if the module is not active.
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl, unsigned parity,
                        ID3D12Resource *base, ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted);

// F5 ComposeMotion: save/accumulate this reuse frame's MV so the next full NR
// evaluate can hand the model real motion accumulated across the skipped
// frames instead of multiplying a single frame's vector.
ID3D12Resource *save_motion(ID3D12GraphicsCommandList *cl, ID3D12Resource *motion,
                            float motion_scale_x, float motion_scale_y);
ID3D12Resource *compose_motion(ID3D12GraphicsCommandList *cl, ID3D12Resource *motion,
                               float motion_scale_x, float motion_scale_y);

// F5 MotionGuard: true while reuse must stand down and the scheduler should run
// full NR on this frame. Polls the GPU dropped-detail read-back without blocking;
// call once per eligible consumed frame.
bool motion_hold();
float motion_dropped();

void invalidate();
void release();
}