# MGPU Prism 2.5（NR杀手）实测与验收边界

## 2.5.1 四周闪烁修复记录（2026-12-21）

### 复现现象与定位

- 现象：画面静止/中心基本正常，闪烁集中在显示器四周，按每 2／3 帧的异步复用周期出现。
- 运行路径：日志 `engine=F5-detail`、`motion=REAL`，活动路径是 F5-detail + F5 Spread + 游戏真实 MV，而非 Prism Carry 光流路径。
- 代码根因：复用帧 `WarpEdit()` 先做 `q = uv + MotionUv(uv)`；相机运动时屏幕边缘像素的 `q` 越出 `[0,1]`，旧代码 `if (!onScreen) return r;` 返回 `trust=0`。复用帧在边缘只剩 base，而完整帧在边缘仍显示满 NR edit，形成周期交替。

### 修复

1. `WarpEdit()` 不再因 `q` 越界提前返回，继续执行同深度 F5 Fill，从画面内侧同表面邻居取回残差。
2. 完整帧与复用帧统一用 `cov = ps.trust` 缩放显示 edit：`cov≈0` 两侧都回退 base；部分覆盖时等比例缩放；中心 `cov≈1` 继续 F5 Spread。
3. `ReuseGuardMaxDropped=0` 关闭 MotionGuard 锁存，避免 dropped 偏高时退回同步 NR。

### 2.5.1《剑星》实机验收

| 项目 | 记录 |
|---|---|
| 游戏 | 《剑星》 |
| 渲染/神经卡 | RTX 3070 Ti + RTX 5060 Ti |
| 输出 | 3840×2160，D3D12 |
| 配置 | `Passes=3`、`NRCadence=3`、`NRScale1/2/3=0.74`、`PrismX1=1`、`ReuseGuardMaxDropped=0` |
| 日志 | `engine=F5-detail`、`motion=REAL`、`guard=0.000/OFF` |
| 实机结果 | 四周周期闪烁消失，画面干净度达到 **78%**（2.5 基线约 70%） |
| DLL SHA-256 | `D7E34EDADBC582CDD0930C59060877B9F4FE789EC3AD2FF7CA4D698CA808C717` |

该 78% 为用户实机主观验收，不是自动化指标；其余限制与未完成验收项仍适用。

## 2.5 基线（白银之城）测试环境

| 项目 | 记录 |
|---|---|
| 游戏 | 《白银之城》 |
| 系统 | Windows 11 |
| 游戏渲染卡 | NVIDIA RTX 3070 Ti |
| 神经处理卡 | NVIDIA RTX 5060 Ti |
| 输出 | 3840×2160，D3D12 |
| 神经路径 | `Passes=1`、`NRScale=0.51`、`NRCadence=3` |
| 帧生成 | 副卡 DLSS FG 2x（`FrameGen=4`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`） |
| 复用引擎 | `PrismCarry=1`、`PrismStability=0.30`、`PrismSteady=0.50`、`PrismBand=0.06` |

这些是单机、单游戏的开发运行记录，不是 GTA6／异环或跨硬件兼容性证明。

## 2.5 实机日志证据

稳定版本运行时 `ReShade.log` 持续记录：

```text
[MGPU][NRREUSE][LIVE] engine=PRISM captures=5523 composes=10800
                       cadence=3 since=1 mode=1 blend=0.70 motion=FLOW
[MGPU][NRREUSE][LIVE] engine=PRISM ... stability=0.30 steady=0.50 band=0.060
[MGPU][FG] handoffs=16680 generated=16679 presented-gen=16676
           presented-real=16677 dropped=2 real-fallbacks=0
           invalid-input=0 busy=0 errors=0 pace=1 phase=75 pair-pairs=16679
           pair-history-fallback=1 half-ms=5.50; GPU1 imports=0
```

- `captures=5523`、`composes=10800`：每次完整 NR 捕获后约 2 次复用合成，比例 1:1.96，符合 `NRCadence=3`。
- `engine=PRISM`、`motion=FLOW`：复用 warp 使用 GPU1 自算 Lumenite 光流场。
- FG 2x 路径 `handoffs≈generated≈presented-gen≈presented-real`，`errors=0`、`invalid-input=0`、`real-fallbacks=0`；`dropped=2` 发生在长会话中，不是持续丢帧。
- `GPU1 imports=0`：该日志窗口内没有额外回传导入。

## 画面观察与已知边界

- `NRCadence=3`：用户实机观察大波浪消失，画面达到目标观感的约 **70%**。
- 剩余差距：高速转动新露出区域、遮挡边缘以及 `/4` 光流场造成的细节锐度；光流是屏幕空间估计，看不到屏幕外几何。
- `NRCadence=1`（已移除的自适应 cadence1 光流补帧）：连续光流-only 帧缺少完整 NR 锚点，误差累积产生大面积波浪状扭曲，不作为发布配置。
- 置信度门控变体曾尝试用低置信度像素回退原生画面，但收益不足并已回退；当前发布源码不包含该门控。

## 历史基线数据（2.0／2.1／2.2）

- 2.1 优化三遍 Fit＋Compose 合计由 3.992 ms 降至 3.807 ms（约 0.185 ms，4.6%）；两轮样本 600 与累计 1200 帧，场景不完全一致，不是严格同帧 A/B。
- 2.2 剑星开发机（4K、三遍 30/30/41、DLSS FG 4x）：日志 `requested=4x`、`errors=0`；真实神经帧 ~28.8 fps，显示约 105 fps（3.6x 有效）；帧间距标准差 2.82 ms。
- 上述历史数据只代表对应版本与场景，不作为 2.5 跨游戏性能承诺。

## 未完成验收

1. **GTA6／异环实机验收**：当前验收记录只来自《白银之城》，剑星与异环本地参数仅作配置对照。
2. **PresentMon 独立显示对照**：历史 2.6.0 采样出现 ETW 事件丢失，无可用 CSV；2.5 尚未补做开／关 A/B。
3. **长时间稳定性**：多场景切换、菜单、暂停、Alt＋Tab、退出与多次重启仍需覆盖。
4. **多硬件**：不同显卡组合、驱动、分辨率与游戏引擎未验证。
5. **输入延迟与帧间隔**：不能从总 FPS 推导输入延迟或均匀帧间距。
6. **LumeniteFX AGNYA 许可确认**：当前仅内部修改；公开分发修改版前需确认作者许可要求。

## 社区反馈格式

请附游戏与版本、exe 名称、API、两张显卡、驱动、显示连接、分辨率、`NRCadence`、`Passes`、每遍实际网络尺寸、FG 倍率、`PrismCarry`／`PrismStability`／`PrismSteady`／`PrismBand`，以及脱敏日志。性能报告应分别给出游戏生产、神经更新、Present 与真实显示 FPS，不要只报告一个总数。