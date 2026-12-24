#pragma once

// Experimental Intel XeSS Frame Generation 2x on the neural adapter (GPU 1).
// OFF unless XeSSFG=1 in mgpu.ini. The bridge wraps its HWND swapchain; the
// real frame is the Prism NR/PX1/Finish output on GPU 1, and NV MVs/depth are
// copied/downsampled into GPU1-local proxy textures so nothing crosses back to
// the game GPU after the neural stage.

#include <cstdint>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>

namespace mgpu::xess
{
struct arm_info
{
    ID3D12Device *ndev = nullptr;
    ID3D12CommandQueue *nqueue = nullptr;
    unsigned w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    unsigned mvec_w = 0, mvec_h = 0;
    unsigned depth_w = 0, depth_h = 0;
    bool depth_inverted = true;
    float mvec_scale_x = 1.0f, mvec_scale_y = 1.0f;
};

// Reads XeSSFG/XeSSMultiplier and related keys from mgpu.ini once per run.
bool cfg_enabled();
int cfg_multiplier();

// Wraps a Prism HWND swapchain with XeSS-FG. On success sc1 is replaced by
// the XeSS proxy swapchain (XeSS owns and destroys the original) and true is
// returned. On failure fatal=false leaves sc1 untouched; fatal=true means the
// original swapchain was already transferred and must not be used.
bool wrap_swapchain(ID3D12Device *dev, ID3D12CommandQueue *queue,
                    IDXGISwapChain1 *&sc1, UINT width, UINT height,
                    DXGI_FORMAT fmt, bool &fatal);

// Called when the stream arms (GPU1 neural sizes / MV conventions).
void arm(const arm_info &i);

// True only when XeSSFG=1 and dependencies are ready.
bool on();

// Number of frames XeSS presented for the most recent real frame (1 when
// interpolation is off/failed, 2 when 2x interpolation succeeded). Used by
// the panel so "画面 FPS" reports final output frames, not only real frames.
uint32_t frames_per_present();

// Records GPU1-local MV copy and depth resample for the neural frame that just
// finished. MV and depth are expected in NON_PIXEL_SHADER_RESOURCE on cl.
// Returns true only when the frame was accepted for interpolation. A frame
// whose MV size differs from the armed XeSS MV size is rejected instead of
// rebuilding the proxy ring mid-run (which hung GPU 1).
bool record(ID3D12GraphicsCommandList *cl, ID3D12Resource *mvec,
            ID3D12Resource *depth, float mv_el, uint64_t game_frame,
            uint64_t src_qpc_submit = 0);

// Records a validated optical-flow field (PairFlow) as XeSS's motion source.
// flow is full-output-resolution RG16F current->previous displacement in output
// pixels, in NON_PIXEL_SHADER_RESOURCE. It is resampled into the existing
// armed-size proxy MV (never rebuilding the proxy ring) and tagged with
// motionVectorScale=1, independent of the title's unverified game MV unit/sign.
bool record_flow(ID3D12GraphicsCommandList *cl, ID3D12Resource *flow,
                 ID3D12Resource *depth, uint64_t game_frame,
                 uint64_t src_qpc_submit = 0);

// Called in present_frame before the present command list is closed. Tags the
// MV/depth proxies and frame constants. Returns true when a tagged frame is
// ready for this Present.
bool tag_frame(ID3D12GraphicsCommandList *cl);

// Called immediately before the proxy swapchain's Present. Enables/disables
// interpolation to match tag_frame's outcome, sets the present id, and emits
// XeLL markers.
void before_present();

// Called immediately after Present for markers/status logging.
void after_present(HRESULT present_hr);

// Releases XeSS/XeLL contexts and our own proxy resources. Call after the
// proxy swapchain reference is released and before the device is released.
void shutdown();

// Resets interpolation history (e.g. after a chain resize).
void notify_resize();

// Neural stage toggled: its throughput changed, so drop the auto cap target
// and let the continuity detector re-seed from the new tagged-present rate.
void reset_auto_cap();
}