// Faithful port of RedDukeDev/dlss5-nr-amd-custom's asynchronous frame
// alignment (residual + displacement map + halo/mismatch/borrow/fill) onto the
// existing GPU1 cadence pipeline. Kept in a separate include so the previous
// Prism carry code stays intact for rollback comparison.

void rd_srv(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, unsigned char &st)
{
    if (r && st == 0) { barrier(cl, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); st = 1; }
}
void rd_uav(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, unsigned char &st)
{
    if (r && st != 0) { barrier(cl, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); st = 0; }
}
void dispatch_rd(ID3D12GraphicsCommandList *cl, unsigned group, ID3D12PipelineState *pso, const consts_t &c,
                 unsigned du, unsigned dv)
{
    ID3D12DescriptorHeap *heaps[1] = {g_heap};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(pso);
    cl->SetComputeRoot32BitConstants(0, 20, &c, 0);
    cl->SetComputeRootDescriptorTable(1, gpu_slot(group, 0));
    cl->Dispatch((du + 7u) / 8u, (dv + 7u) / 8u, 1u);
}

static bool rd_track(ID3D12GraphicsCommandList *cl, unsigned group, unsigned slot,
                     bool depth_ok, ID3D12Resource *depth, DXGI_FORMAT dfmt,
                     ID3D12Resource *mvres, DXGI_FORMAT mfmt, float fmx, float fmy,
                     bool depth_inv, bool identity, bool depth_check, bool keep_depth)
{
    if (!cl || !g_pso_rd_track || slot > 1u || !g_pmap[slot][0] || !g_pmap[slot][1] || !g_pdhist[0] || !g_pdhist[1])
        return false;
    const unsigned cur = g_pmap_cur[slot] & 1u, next = 1u - cur;
    const unsigned dcur = g_pdh_cur & 1u, dnext = 1u - dcur;
    ID3D12Resource *map_in = g_pmap[slot][cur];
    ID3D12Resource *map_out = g_pmap[slot][next];
    rd_srv(cl, map_in, g_pmap_st[slot][cur]);
    rd_uav(cl, map_out, g_pmap_st[slot][next]);
    rd_srv(cl, g_pdhist[dcur], g_pdhist_st[dcur]);
    rd_uav(cl, g_pdhist[dnext], g_pdhist_st[dnext]);
    srv(group, 0, map_in, DXGI_FORMAT_R32G32_FLOAT);
    srv(group, 1, depth_ok ? depth : mvres, depth_ok ? dfmt : mfmt);
    srv(group, 2, mvres, mfmt);
    srv(group, 3, g_pdhist[dcur], DXGI_FORMAT_R32_FLOAT);
    uav(group, 0, map_out, DXGI_FORMAT_R32G32_FLOAT);
    uav(group, 1, g_pdhist[dnext], DXGI_FORMAT_R32_FLOAT);
    consts_t c{};
    fill_consts(c, mvres, depth_ok ? depth : nullptr, 0, keep_depth ? 1u : 0u, fmx, fmy, depth_inv, 0.0f);
    c.history = (identity ? 1u : 0u) | (depth_check ? 2u : 0u);
    c.mode = keep_depth ? 1u : 0u;
    dispatch_rd(cl, group, g_pso_rd_track, c, g_w, g_h);
    barrier(cl, map_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_pmap_st[slot][next] = 1;
    barrier(cl, g_pdhist[dnext], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_pdhist_st[dnext] = 1;
    g_pmap_cur[slot] = next;
    g_pmap_identity[slot] = 0;
    if (keep_depth) { g_pdh_cur = dnext; g_pdh_valid = true; }
    return true;
}

static ID3D12Resource *rd_dispatch_compose(ID3D12GraphicsCommandList *cl, unsigned group,
                                           ID3D12Resource *base, ID3D12Resource *depth, bool depth_ok, DXGI_FORMAT dfmt,
                                           ID3D12Resource *mvres, DXGI_FORMAT mfmt, float fmx, float fmy,
                                           bool depth_inv, unsigned app_slot, unsigned prev_slot, bool prev_valid,
                                           unsigned flags, float blend)
{
    if (!cl || !g_pso_prism || !g_out || !g_pgain || !g_pres[app_slot] || !g_pedge[app_slot]) return nullptr;
    rd_srv(cl, g_pgain, g_pgain_st);
    for (unsigned i = 0; i < 2; ++i)
    {
        rd_srv(cl, g_pres[i], g_pres_st[i]);
        rd_srv(cl, g_pedge[i], g_pedge_st[i]);
        rd_srv(cl, g_pmap[i][0], g_pmap_st[i][0]);
        rd_srv(cl, g_pmap[i][1], g_pmap_st[i][1]);
    }
    if (g_out_srv) { barrier(cl, g_out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g_out_srv = false; }
    srv(group, 0, base, g_fmt);
    srv(group, 1, g_pgain, DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(group, 2, prev_valid ? g_pres[prev_slot] : g_pres[app_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(group, 3, g_pres[app_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(group, 4, g_pmap[app_slot][g_pmap_cur[app_slot] & 1u], DXGI_FORMAT_R32G32_FLOAT);
    srv(group, 5, depth_ok ? depth : base, depth_ok ? dfmt : g_fmt);
    srv(group, 6, prev_valid ? g_pmap[prev_slot][g_pmap_cur[prev_slot] & 1u]
                             : g_pmap[app_slot][g_pmap_cur[app_slot] & 1u], DXGI_FORMAT_R32G32_FLOAT);
    srv(group, 7, base, g_fmt);
    srv(group, 8, g_pedge[app_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv(group, 9, prev_valid ? g_pedge[prev_slot] : g_pedge[app_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(group, 0, g_out, g_fmt);
    consts_t c{};
    fill_consts(c, mvres, depth_ok ? depth : nullptr, 0, 0, fmx, fmy, depth_inv, blend);
    c.mode = flags;
    c.have_shown = prev_valid ? 1u : 0u;
    c.spread_amount = blend;
    c.f0 = 1.0f;   // detail strength (RedDukeDev default 1.0)
    c.f1 = 2.0f;   // max_ratio (RedDukeDev default 2.0)
    c.f2 = 1.0f;   // fade
    dispatch_rd(cl, group, g_pso_prism, c, g_w, g_h);
    barrier(cl, g_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_out_srv = true;
    return g_out;
}

static ID3D12Resource *capture_prism_rd(ID3D12GraphicsCommandList *cl, ID3D12Resource *base, ID3D12Resource *neural,
                                        ID3D12Resource *motion, float msx, float msy, ID3D12Resource *depth,
                                        bool depth_inverted)
{
    if (!active() || !cl || !base || !neural || !g_out || !g_pso_prism || !g_pso_rd_cap || !g_pso_rd_soft || !g_pso_rd_track)
        return nullptr;
    D3D12_RESOURCE_DESC bd = base->GetDesc(), nd = neural->GetDesc();
    if (bd.Width != g_w || bd.Height != g_h || nd.Width != g_w || nd.Height != g_h) { invalidate(); return nullptr; }
    // RedDukeDev's main path uses the game's own motion vectors; optical flow
    // is the fallback when game MV is absent. Flow's zero-field noise was
    // shifting the residual every frame and visible as static shimmer.
    const bool use_real = motion != nullptr;
    ID3D12Resource *flow = use_real ? nullptr : flow_update(cl, base, depth, depth_inverted);
    const bool use_flow = !use_real && flow != nullptr;
    ID3D12Resource *mvres = use_real ? motion : (use_flow ? flow : base);
    DXGI_FORMAT mfmt = use_real ? (DXGI_FORMAT)motion->GetDesc().Format
                                : (use_flow ? DXGI_FORMAT_R32G32_FLOAT : g_fmt);
    const float fmx = use_real ? msx : (use_flow ? 1.0f : 0.0f);
    const float fmy = use_real ? msy : (use_flow ? 1.0f : 0.0f);
    D3D12_RESOURCE_DESC dd{};
    if (depth) dd = depth->GetDesc();
    const bool depth_ok = depth && (dd.Format == DXGI_FORMAT_R32_FLOAT || dd.Format == DXGI_FORMAT_R16_FLOAT) && dd.Width != 0;
    const DXGI_FORMAT dfmt = depth_ok ? dd.Format : g_fmt;
    // RedDukeDev measures result_interval in game frames and caps
    // blend_frames to it; our cadence count is the same measurement.
    const unsigned measured = g_p_app_valid ? (unsigned)g_since_capture + 1u
                                            : ((g_cadence >= 2u) ? g_cadence : 3u);
    const unsigned interval = std::min(8u, std::max(1u, measured));
    const unsigned bf = std::min(4u, std::max(1u, interval));
    const float ema_alpha = 1.0f / (float)bf;

    const bool had_app = g_p_app_valid;
    const unsigned old_app = g_papp;
    const bool had_prev = g_p_prev_valid;
    const unsigned old_prev = g_pprev;
    const unsigned new_slot = had_app ? (1u - old_app) : 0u;
    const bool depth_check = g_pdh_valid;

    // Advance the old result maps to this frame before blending/fallback.
    if (had_app && had_prev)
    {
        rd_track(cl, 10, old_app, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                 g_pmap_identity[old_app] != 0u, depth_check, false);
        rd_track(cl, 11, old_prev, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                 g_pmap_identity[old_prev] != 0u, depth_check, true);
    }
    else if (had_app)
    {
        rd_track(cl, 10, old_app, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                 g_pmap_identity[old_app] != 0u, depth_check, true);
    }
    else
    {
        // No live map yet: keep the depth history updated for the next frame.
        rd_track(cl, 10, new_slot, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                 true, false, true);
    }

    // Capture: residual = neural_linear - base_linear, pack capture depth,
    // edge distance + print(base), zero the new slot's displacement map.
    rd_uav(cl, g_pres[new_slot], g_pres_st[new_slot]);
    rd_uav(cl, g_pedge[new_slot], g_pedge_st[new_slot]);
    g_pmap_cur[new_slot] = 0;
    rd_uav(cl, g_pmap[new_slot][0], g_pmap_st[new_slot][0]);
    barrier(cl, neural, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    srv(12, 0, base, g_fmt);
    srv(12, 1, neural, g_fmt);
    srv(12, 2, depth_ok ? depth : base, depth_ok ? dfmt : g_fmt);
    if (had_app)
    {
        rd_srv(cl, g_pres[old_app], g_pres_st[old_app]);
        rd_srv(cl, g_pmap[old_app][g_pmap_cur[old_app] & 1u], g_pmap_st[old_app][g_pmap_cur[old_app] & 1u]);
        srv(12, 3, g_pres[old_app], DXGI_FORMAT_R16G16B16A16_FLOAT);
        srv(12, 4, g_pmap[old_app][g_pmap_cur[old_app] & 1u], DXGI_FORMAT_R32G32_FLOAT);
    }
    else
    {
        srv(12, 3, base, g_fmt);
        srv(12, 4, base, g_fmt);
    }
    uav(12, 0, g_pres[new_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(12, 1, g_pedge[new_slot], DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav(12, 2, g_pmap[new_slot][0], DXGI_FORMAT_R32G32_FLOAT);
    consts_t cap{};
    fill_consts(cap, mvres, depth_ok ? depth : nullptr, 0, 0, fmx, fmy, depth_inverted, 0.0f);
    cap.mode = had_app ? 1u : 0u; cap.f0 = ema_alpha; cap.history = 0; cap.have_shown = had_app ? 1u : 0u; cap.spread_amount = 0.0f;
    dispatch_rd(cl, 12, g_pso_rd_cap, cap, g_w, g_h);
    barrier(cl, neural, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl, g_pres[new_slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_pres_st[new_slot] = 1;
    barrier(cl, g_pedge[new_slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_pedge_st[new_slot] = 1;
    barrier(cl, g_pmap[new_slot][0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_pmap_st[new_slot][0] = 1;

    // 16x16 average gain, used when no real residual reaches a pixel.
    const unsigned sw = (g_w + 15u) / 16u, sh = (g_h + 15u) / 16u;
    rd_uav(cl, g_pgain, g_pgain_st);
    srv(13, 0, base, g_fmt);
    srv(13, 1, neural, g_fmt);
    uav(13, 0, g_pgain, DXGI_FORMAT_R16G16B16A16_FLOAT);
    consts_t soft{};
    soft.w = g_w; soft.h = g_h; soft.mw = sw; soft.mh = sh;
    soft.depth_valid = depth_ok ? 1u : 0u; soft.depth_inv = depth_inverted ? 1u : 0u;
    dispatch_rd(cl, 13, g_pso_rd_soft, soft, sw, sh);
    barrier(cl, g_pgain, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_pgain_st = 1;

    // Compose the capture frame with the just-stored EMA residual at identity.
    // No cadence crossfade here: the EMA lives in the stored residual, so the
    // same residual is shown across capture and reuse frames without a reset.
    unsigned flags = 1u;   // F_IDENTITY
    if (had_app) flags |= 2u;   // F_PREVIOUS (fallback-only with blend=1)
    if (depth_ok) flags |= 4u | 8u;   // F_FILL | F_EDGES
    rd_dispatch_compose(cl, 14, base, depth, depth_ok, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                        new_slot, old_app, had_app, flags, 1.0f);

    g_pprev = had_app ? old_app : new_slot;
    g_p_prev_valid = had_app;
    g_papp = new_slot;
    g_p_app_valid = true;
    g_pmap_identity[new_slot] = 1;
    g_pmap_cur[new_slot] = 0;
    g_pdh_valid = true;
    g_valid = true;
    g_since_capture = 0;
    g_last_kind = 1;
    ++g_captures;
    if (g_captures == 1ull || g_captures % 300ull == 0ull)
    {
        char line[360];
        snprintf(line, sizeof line,
                 "[MGPU][NRREUSE][LIVE] engine=REDDUKE async-align captures=%llu composes=%llu cadence=%u interval=%u ema=%.2f motion=%s depth=%d.",
                 g_captures, g_composes, g_cadence, interval, (double)ema_alpha,
                 use_real ? "REAL" : (use_flow ? "FLOW" : "MISSING"), depth_ok ? 1 : 0);
        mgpu::diag::info(line);
    }
    return g_out;
}

static ID3D12Resource *compose_prism_rd(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *base,
                                        ID3D12Resource *motion, float msx, float msy, ID3D12Resource *depth,
                                        bool depth_inverted)
{
    if (!active() || !cl || !base || !g_out || !g_pso_prism || !g_pso_rd_track || !g_p_app_valid) return nullptr;
    D3D12_RESOURCE_DESC bd = base->GetDesc();
    if (bd.Width != g_w || bd.Height != g_h) return nullptr;
    const unsigned app = g_papp;
    const bool prev_valid = g_p_prev_valid;
    const unsigned prev = g_pprev;
    // RedDukeDev's main path uses the game's own motion vectors; optical flow
    // is the fallback when game MV is absent. Flow's zero-field noise was
    // shifting the residual every frame and visible as static shimmer.
    const bool use_real = motion != nullptr;
    ID3D12Resource *flow = use_real ? nullptr : flow_update(cl, base, depth, depth_inverted);
    const bool use_flow = !use_real && flow != nullptr;
    ID3D12Resource *mvres = use_real ? motion : (use_flow ? flow : base);
    DXGI_FORMAT mfmt = use_real ? (DXGI_FORMAT)motion->GetDesc().Format
                                : (use_flow ? DXGI_FORMAT_R32G32_FLOAT : g_fmt);
    const float fmx = use_real ? msx : (use_flow ? 1.0f : 0.0f);
    const float fmy = use_real ? msy : (use_flow ? 1.0f : 0.0f);
    D3D12_RESOURCE_DESC dd{};
    if (depth) dd = depth->GetDesc();
    const bool depth_ok = depth && (dd.Format == DXGI_FORMAT_R32_FLOAT || dd.Format == DXGI_FORMAT_R16_FLOAT) && dd.Width != 0;
    const DXGI_FORMAT dfmt = depth_ok ? dd.Format : g_fmt;
    const bool depth_check = g_pdh_valid;
    const unsigned bg = (parity & 1u) * 5u;

    rd_track(cl, bg + 0u, app, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
             g_pmap_identity[app] != 0u, depth_check, !prev_valid);
    if (prev_valid)
        rd_track(cl, bg + 1u, prev, depth_ok, depth, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                 g_pmap_identity[prev] != 0u, depth_check, true);

    ++g_since_capture;
    // The EMA already lives in the applied residual. Keep the old result only
    // as a fallback for pixels the displacement map marks gone.
    const float blend = 1.0f;
    const bool use_prev = prev_valid;
    unsigned flags = 0u;
    if (use_prev) flags |= 2u;
    if (depth_ok) flags |= 4u | 8u;
    rd_dispatch_compose(cl, bg + 2u, base, depth, depth_ok, dfmt, mvres, mfmt, fmx, fmy, depth_inverted,
                        app, prev, use_prev, flags, blend);
    g_last_kind = 2;
    ++g_composes;
    if (g_composes == 1ull || g_composes % 600ull == 0ull)
    {
        char line[340];
        snprintf(line, sizeof line,
                 "[MGPU][NRREUSE][LIVE] engine=REDDUKE async-align captures=%llu composes=%llu cadence=%u since=%u blend=%.2f motion=%s.",
                 g_captures, g_composes, g_cadence, g_since_capture, (double)blend,
                 use_real ? "REAL" : (use_flow ? "FLOW" : "MISSING"));
        mgpu::diag::info(line);
    }
    return g_out;
}