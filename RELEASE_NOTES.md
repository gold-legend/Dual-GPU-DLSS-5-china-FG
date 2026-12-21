# MGPU Prism 2.5（NR杀手）

> 2026-12-21 重新打包：按《白银之城》最终确认“脏影子没有了”的实机运行版本替换 Prism 2.5 发布内容。发布名、Release 标题、标签与 GitHub 风格保持不变。

专为《GTA6》《白银之城》《异环》等次世代重型作品开发的双卡神经渲染方案。主卡渲染游戏，副卡执行 DLSS NR、Prism 2.5 光流复用、神经呈现与 DLSS Frame Generation；当前实机验收记录来自《白银之城》，仍在离线单机范围内使用。

## 本次 Prism 2.5 运行版本

**核心算法链：GPU1 全分辨率 Lumenite 光流 + Prism Carry v2 两段式落地 + 置信度门控 + 引擎 MV 可选分支（白银之城关闭）。**

1. **GPU1 全分辨率光流（`src/prism_reuse.cpp`，7 段 compute）**
   - 5 层亮度金字塔 `/8 → /16 /32 /64 /128`；
   - `/128` 粗层：零向量 / 上一帧光流二选一，9 点 ZMSAD + 深度惩罚，8 方向多尺度步进 `8→4→2→1`（±15 cell，约 ±1920 px @4K）再 ±3 cell 局部搜索；
   - `/64→/8`：10 候选 ZMSAD 锦标赛、6×6 高斯窗 Lucas-Kanade 2 次迭代 + 0.02 Tikhonov 先验、3×3 双边中值（亮度门限 0.05）；
   - `/8` 置信度：5 点对齐 patch 方差相似度 + patch SAD 残差拒绝（`sad/(0.75×contrast+0.02)`）+ 4 邻域空间一致性 + 运动长度衰减，接快速下降／慢速恢复时间滤波（变差 alpha=1.0，变好 alpha=0.1）；
   - 两遍 à-trous 平滑（dilation 1→2，权重 `conf³ × 亮度相似 × 深度门控`）；
   - 最终 `/8 → 全分辨率` 双线性输出，日志 `flow=full-res`，不再使用旧 `/4` 网格。
2. **Prism Carry v2 两段式复用**
   - 发射帧：计算 `log2(neural/base)` 并保存 landed edit；3×3 邻域 despeckle（±0.1 stop）、方差裁剪（±0.1）、`Steady=0.50` / `Band=0.06` 窄带限制；完整 NR 帧以 `launchTrust = saturate(flowTrust × colorTrust)` 门控旧历史混合，错误匹配时更多采用新 edit。
   - 落地帧：`warpL` 深度校验采样 landed edit，失败时用 2/4/8/16/32 px 同深度环形邻域回退。
   - 后续复用帧：沿 carry + landed warp 追踪；深度校验 + 颜色指纹（当前 3×3 log-luma 范围内 0.25 stop 满信任，偏出 0.5 stop 信任归零）；失败时同深度填充并继承 warp。
   - 频带分离：`low = LowLandedEdit(p, n)` 在**屏幕坐标**取 3×3（±2 px）同深度 landed edit 平均，低频带在 landed 可用时保留，高频带乘 `alpha × flowTrust × colorTrust`。屏幕坐标版本用于消除 warp 邻域采样造成的地面脏影子。
   - F5 分摊：`PrismStability=0.30` 对应 `target=0.70`，`NRCadence=3` 每帧 `spread_alpha=0.331`；`flowTrust = smoothstep(0.05, 0.45, flowConf)`，`alpha = lerp(gBlend+0.30, gBlend, flowTrust)`，低置信度最高提高到 0.631，更快退出错误追踪。
3. **`PrismRealMV` 引擎 MV 可选分支**
   - 源码保留 `PrismRealMV`：设为 1 且存在游戏 `motion` 时跳过 `flow_update()`，直接使用引擎 MV；《剑星》单 4K MV 候选实测 `motion=REAL`、鬼影减轻。
   - 《白银之城》存在 11 个同尺寸 1920×1080 MVEC 候选，开启会误选并导致静止／运动闪烁；**本发布白银配置固定 `PrismRealMV=0`**。
4. **其他主链路**
   - `NRCadence=3`（1 完整 NR + 2 复用）；`NRCadence=1` 已移除并会产生大波浪，不要使用；
   - `Passes=1`、`NRScale=0.54`、`NRScale1=0.54`、`NRScale2=0.54`、`NRScale3=0.64`、`NRScaleCap=1.00`（实际生效第 1 遍 0.54）；
   - 副卡 DLSS FG：`FrameGen=4`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`、`FGSkipCarry=1`、`FGPace=1`、`FGPhase=75`；
   - 呈现：`DcompOverlay=1`、`PanelOverPicture=1`、`Present=nr`、`PresentVsync=1`，鼠键由游戏原生接收；
   - 关闭项：`PrismWarp=0`、`PrismX1=0`、`PrismSync=0`、`XeSSFG=0`、`ReuseSteady=0.0`、`ReuseGuardMaxDropped=0.0`、`FrameCap=0`、`Reflex=0`。

## 实机验证（《白银之城》开发机）

RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12：

```text
[MGPU][NRREUSE] ARMED 3840x2160 fmt=24: engine=PRISM-CARRY(log2 edit + landed + warp + fill + F5 spread + flow-conf + band-split + colour-conf + despeckle + variance-clip) cadence=3 depth_tol=0.051 steady=0.50 guard=0.000; uniform spread across cadence (F5 Spread), flow-confidence gated.
[MGPU][NRREUSE] prism carry params: stability=0.30 steady=0.50 band=0.060 target=0.70 per-frame spread=0.331 flow=full-res.
[MGPU][NRREUSE][LIVE] engine=PRISM captures=6914 composes=13020 cadence=3 since=1 mode=1 blend=0.70 motion=FLOW stability=0.30 steady=0.50 band=0.060.
```

- 用户实机曾确认：“这个白银之城才是我想要的双显卡异步方案”；回退 warp 坐标低频采样后确认“脏影子没有了”。
- **已知问题**：快速运动时建筑立面仍有大面积拖影，本版未修复；曾尝试改为 warp 邻域低频带采样但会加重建筑拖影，已回退。
- 当前快照文件：`configs/silver-palace.ini`（与运行配置逐字节一致，122 个活动键值）；默认 `mgpu.ini` 使用同一活动键值集合并重写清晰头注释。
- 插件 SHA-256：`D1EC01A6F4BC5D22CADB58F158B1A4E1D0B7FF35921048811BEDEB1DE87C4B57`。
- 核心源码 `src/prism_reuse.cpp` SHA-256：`27DE9BD8FCFE1B2F79C698CACF79EB743CFBA84CEEADE0F55882085899E715C5`。

**完整算法说明、参数表、122 项活动键值清单与回退原因见仓库 [PARAMETERS_AND_ALGORITHMS.md](https://github.com/gold-legend/Dual-GPU-DLSS-5-china-FG/blob/main/PARAMETERS_AND_ALGORITHMS.md)。**

## 项目借鉴

- MGPU／Neural Coprocessor 0.6.0（Marcelo Guibout，MIT）
- Prism NR（ChefZC／ChefDavid0815，MIT）
- LumeniteFX Kernel（Afzaal / Kaidō，AGNYA License Rev 1.4；公开分发修改版前需作者许可）
- DLSS5-Feeder / video2dlssnr（LK、Tikhonov、3×3 median、patch 残差拒绝思路）
- OptiScaler F5 细节复用路线
- DLSSNR-AMD（双向复用参考）
- ReShade、Dear ImGui、MinHook、DLSSNR-Cost-Scaler、JetBrains Mono

## 已知限制

- 光流为屏幕空间估计，遮挡背后与屏幕外新露出区域无法真实恢复；需要 1–2 帧后的新 NR 锚点或同深度填充。
- 《白银之城》不要开启 `PrismRealMV=1`；该分支只在 MV 候选唯一稳定的游戏本地测试。
- `NRCadence=1` 会产生大面积波浪，不要使用；发布默认固定 `NRCadence=3`。
- 不承诺所有游戏零闪烁／零拖影；DLSS FG 自身可能产生果冻、遮挡或小物体伪影。
- 尚无 GTA6／异环实机验收、PresentMon 独立显示对照、多机型与长时间稳定性记录。
- 项目不分发 NVIDIA DLL、模型或 SDK 头文件；用户需自备 `nvngx_dlssnr.dll` 与 `nvngx_dlssg.dll`。
- **鼠标操作 NR 画面**：单显示器默认 `DcompOverlay=1` + `PanelOverPicture=1` 已可直接用鼠键操作；仅在强制 `DcompOverlay=0` 独立窗口模式下，手柄辅助操作 NR 画面属于已知机制 bug。

## 发布附件

- `MGPU-Prism-2.5-Runtime.zip`：运行包（DLL、默认 `mgpu.ini`、辅助配置、深度 tap、安装文档、配置示例与许可）。
- `MGPU-Prism-2.5-Source.zip`：源码包（完整源码、`PARAMETERS_AND_ALGORITHMS.md`、文档、资源与测试；不含 NVIDIA DLL、模型或 SDK 头文件）。
- `SHA256SUMS.txt`：两个 ZIP 的 SHA-256 校验值。