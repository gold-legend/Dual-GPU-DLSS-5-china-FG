#pragma once

// NR frame-reuse (OptiScaler F5 style): run DLSS-NR every N frames, and on the
// skipped frames carry the last NR detail onto the current game colour with the
// real motion vectors. No old picture is presented as colour and no reprojected
// pixels are fed back to NGX.

#include <windows.h>
#include <d3d12.h>

namespace mgpu::reuse2
{
bool arm(ID3D12Device *dev, unsigned width, unsigned height, DXGI_FORMAT fmt);
bool active();
// Prism carry in optical-flow mode (PrismCarry=1, PrismRealMV=0) does not read
// the game's transported motion vectors; reuse frames must not fall back to a
// full NR evaluation just because one frame's MV transport is missing.
bool uses_flow_carry();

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
                        ID3D12Resource *depth, bool depth_inverted,
                        unsigned long long base_frame = 0, unsigned long long mv_frame = 0);

// Reuse frame: warp the stored detail onto the current base with the current
// frame's real motion vectors, depth and colour gating. Returns an owned texture
// resting in NON_PIXEL_SHADER_RESOURCE, or nullptr if the module is not active.
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl, unsigned parity,
                        ID3D12Resource *base, ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted,
                        unsigned long long base_frame = 0, unsigned long long mv_frame = 0);

// F5 ComposeMotion: save/accumulate this reuse frame's MV so the next full NR
// evaluate can hand the model real motion accumulated across the skipped
// frames instead of multiplying a single frame's vector.
ID3D12Resource *save_motion(ID3D12GraphicsCommandList *cl, ID3D12Resource *motion,
                            float motion_scale_x, float motion_scale_y);
ID3D12Resource *compose_motion(ID3D12GraphicsCommandList *cl, ID3D12Resource *motion,
                               float motion_scale_x, float motion_scale_y);

// ExperimentalFG pixel overlay: put pass1 (top, every-frame) on top of pass2
// (bottom, every-2-frame) using a motion-vector + depth-edge mask. Moving and
// depth-edge pixels take top; static pixels keep bottom. out is a separate UAV
// texture; bottom/top are restored to UNORDERED_ACCESS on return.
bool overlay_pass(ID3D12GraphicsCommandList *cl, ID3D12Resource *bottom, ID3D12Resource *top,
                  ID3D12Resource *motion, ID3D12Resource *depth, ID3D12Resource *out,
                  float motion_scale_x, float motion_scale_y, bool depth_inverted);
// Number of game-frame motion vectors summed by the last compose_motion()
// (saved reuse frames + the capture frame). Used to scale the accumulated
// texture up when a transport skip means elapsed > accumulated frames.
unsigned compose_motion_frames();

// F5 MotionGuard: true while reuse must stand down and the scheduler should run
// full NR on this frame. Polls the GPU dropped-detail read-back without blocking;
// call once per eligible consumed frame.
bool motion_hold();
float motion_dropped();
// Average clipped real-MV length (pixels/frame) of the last Prism dispatch,
// polled without blocking. Used by the large-shake temporary cadence1 scheduler.
float motion_shake_px();
// Lightweight full-frame MV reduction, called only during temporary cadence1
// because that path does not dispatch the Prism shader. motion is read as SRV.
void probe_shake(ID3D12GraphicsCommandList *cl, ID3D12Resource *motion,
                 float motion_scale_x, float motion_scale_y);

void invalidate();
void release();
}