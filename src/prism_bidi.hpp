#pragma once
// Bidirectional, two-sided NR frame reuse, ported from DLSSNR-AMD's shipped
// default schedule (bidi/two_sided=true, period=2, context=true,
// display_filter=true): context.comp + compose.comp modes 4/7/6/2/3 +
// display.comp.  The network still runs every second frame on GPU1; the
// intermediate frame is rebuilt from BOTH adjacent anchors and shown one
// recording late (delay=false, unsplit bidirectional).
#include <windows.h>
#include <d3d12.h>
namespace mgpu::bidi
{
bool arm(ID3D12Device *dev, unsigned width, unsigned height, DXGI_FORMAT fmt);
bool active();
ID3D12Resource *capture(ID3D12GraphicsCommandList *cl, ID3D12Resource *base,
                        ID3D12Resource *neural, ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted);
ID3D12Resource *compose(ID3D12GraphicsCommandList *cl, ID3D12Resource *base,
                        ID3D12Resource *motion,
                        float motion_scale_x, float motion_scale_y,
                        ID3D12Resource *depth, bool depth_inverted);
void prepare_output_uav(ID3D12GraphicsCommandList *cl);
void invalidate();
void release();
}