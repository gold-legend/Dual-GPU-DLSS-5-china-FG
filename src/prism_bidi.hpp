#pragma once
// Bidirectional, two-sided NR frame reuse, strict period 2, split-style +2
// display delay, ported from DLSSNR-AMD (context.comp + compose.comp modes
// 4/7/6/2/3 + display.comp).  The network runs on every second frame on GPU1;
// every middle frame is rebuilt from BOTH adjacent anchor edits and displayed
// two recordings after its content frame.  The NGX EvaluateFeature call is
// monolithic, so the network itself cannot be pass-split across the two frames;
// the schedule, delay, two-sided rebuild and display filter follow the split mode.
#include <windows.h>
#include <d3d12.h>
namespace mgpu::bidi
{
bool arm(ID3D12Device *dev, unsigned width, unsigned height, DXGI_FORMAT fmt);
void configure(float steady_w, float steady_band);
bool active();
ID3D12Resource *capture(ID3D12GraphicsCommandList *cl, ID3D12Resource *base,
                        ID3D12Resource *neural, ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted,
                        unsigned long long frame_id);
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl, ID3D12Resource *base,
                        ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted,
                        unsigned long long frame_id);
void prepare_output_uav(ID3D12GraphicsCommandList *cl);
void invalidate();
void release();
}