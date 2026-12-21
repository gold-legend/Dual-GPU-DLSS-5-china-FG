# MGPU Prism 2.5（NR杀手）实测与验收边界

## 测试环境

| 项目 | 记录 |
|---|---|
| 游戏 | 《白银之城》 |
| 系统 | Windows 11 |
| 游戏渲染卡 | NVIDIA RTX 3070 Ti |
| 神经处理卡 | NVIDIA RTX 5060 Ti |
| 输出 | 3840×2160，D3D12 |
| 神经路径 | `Passes=1`、`NRScale=0.54`、`NRScale1=0.54`、`NRScale2=0.54`、`NRScale3=0.64`、`NRCadence=3` |
| 复用引擎 | `PrismCarry=1`、`PrismRealMV=0`、`PrismStability=0.30`、`PrismSteady=0.50`、`PrismBand=0.06` |
| 光流 | GPU1 Lumenite 全分辨率输出（`flow=full-res`），不使用游戏 MV |
| 帧生成 | 副卡 DLSS FG 2x（`FrameGen=4`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`） |
| 呈现 | `DcompOverlay=1`、`PanelOverPicture=1`、`Present=nr`、`PresentVsync=1` |

这些是单机、单游戏的开发运行记录，不是 GTA6／异环或跨硬件兼容性证明。

## 本次最终版本实机日志证据

2026-12-21 运行版本 `ReShade.log` 记录：

```text
[MGPU][NRREUSE] ARMED 3840x2160 fmt=24: engine=PRISM-CARRY(log2 edit + landed + warp + fill + F5 spread + flow-conf + band-split + colour-conf + despeckle + variance-clip) cadence=3 depth_tol=0.051 steady=0.50 guard=0.000; uniform spread across cadence (F5 Spread), flow-confidence gated.
[MGPU][NRREUSE] prism carry params: stability=0.30 steady=0.50 band=0.060 target=0.70 per-frame spread=0.331 flow=full-res.
[MGPU][NRREUSE][LIVE] engine=PRISM captures=6914 composes=13020 cadence=3 since=1 mode=1 blend=0.70 motion=FLOW stability=0.30 steady=0.50 band=0.060.
```

- `captures=6914`、`composes=13020`：每次完整 NR 捕获后约 2 次复用合成，比例约 1:1.88，符合 `NRCadence=3`。
- `engine=PRISM`、`motion=FLOW`、`flow=full-res`：复用 warp 使用 GPU1 自算全分辨率光流场，不是游戏 MV，也不是旧 `/4` 网格。
- 插件 SHA-256：`D1EC01A6F4BC5D22CADB58F158B1A4E1D0B7FF35921048811BEDEB1DE87C4B57`；核心源码 `src/prism_reuse.cpp` SHA-256：`27DE9BD8FCFE1B2F79C698CACF79EB743CFBA84CEEADE0F55882085899E715C5`。
- 用户实机曾确认：“这个白银之城才是我想要的双显卡异步方案”；回退 warp 坐标低频采样后确认“脏影子没有了”。
- 后续反馈：快速运动时建筑立面仍有大面积拖影。本版未修复该问题，尝试改低频带 warp 邻域采样会进一步加重，已回退。

## 画面观察与已知边界

- **当前版本**：GPU1 全分辨率光流 + Prism Carry v2 + `launchTrust` + 屏幕坐标 `LowLandedEdit`；地面脏影子消失，但快速运动时建筑立面仍有大面积拖影（已知未修复）。
- **剩余边界**：遮挡背后与屏幕外新露出区域仍无法真实恢复，只能依赖同深度填充与 1–2 帧后的新 NR 锚点；高速转动边缘仍可能出现短时错误匹配。
- **`NRCadence=1`**：已移除的自适应 cadence1 光流补帧缺少完整 NR 锚点，误差累积产生大面积波浪状扭曲，不作为发布配置。
- **`PrismRealMV`**：《白银之城》有 11 个同为 1920×1080 的 MVEC 候选，`PrismRealMV=1` 会误选并产生静止／运动闪烁；本发布固定为 `0`。《剑星》单 4K MV 候选下 `PrismRealMV=1` 曾实测 `motion=REAL`、鬼影减轻，但需本地验证。
- **置信度门控**：当前源码保留 `flowTrust`、`colorTrust` 与 `launchTrust` 并与 F5 分摊联动；早期“完全无置信度门控”的说明已过时。

## 历史基线数据（2.0／2.1／2.2）

- 2.1 优化三遍 Fit＋Compose 合计由 3.992 ms 降至 3.807 ms（约 0.185 ms，4.6%）；两轮样本 600 与累计 1200 帧，场景不完全一致，不是严格同帧 A/B。
- 2.2 剑星开发机（4K、三遍 30/30/41、DLSS FG 4x）：日志 `requested=4x`、`errors=0`；真实神经帧 ~28.8 fps，显示约 105 fps（3.6x 有效）；帧间距标准差 2.82 ms。
- 上述历史数据只代表对应版本与场景，不作为 2.5 跨游戏性能承诺。

## 未完成验收

1. **GTA6／异环实机验收**：当前验收记录只来自《白银之城》，剑星与异环本地参数仅作配置对照。
2. **PresentMon 独立显示对照**：尚无 2.5 开／关 A/B 连续采样记录。
3. **长时间稳定性**：多场景切换、菜单、暂停、Alt＋Tab、退出与多次重启仍需覆盖。
4. **多硬件**：不同显卡组合、驱动、分辨率与游戏引擎未验证。
5. **输入延迟与帧间隔**：不能从总 FPS 推导输入延迟或均匀帧间距。
6. **LumeniteFX AGNYA 许可确认**：当前仅内部修改；公开分发修改版前需确认作者许可要求。

## 社区反馈格式

请附游戏与版本、exe 名称、API、两张显卡、驱动、显示连接、分辨率、`NRCadence`、`Passes`、每遍实际网络尺寸、`PrismRealMV`、`PrismCarry`／`PrismStability`／`PrismSteady`／`PrismBand`、FG 倍率，以及脱敏日志。性能报告应分别给出游戏生产、神经更新、Present 与真实显示 FPS，不要只报告一个总数。