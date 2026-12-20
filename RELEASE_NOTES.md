# MGPU Prism 2.5（NR杀手）

专为《GTA6》《白银之城》《异环》等次世代重型作品开发的双卡神经渲染方案。主卡渲染游戏，副卡执行 DLSS NR、Prism 2.5 光流复用、神经呈现与 DLSS Frame Generation；目标是在 4K 双卡负载下提供超高的性能表现，并显著改善 NR 复用画面的稳定性。

> **实验性预发布版本。** 不承诺所有游戏兼容、所有显卡零闪烁／零拖影或固定性能提升。当前实机验收记录来自《白银之城》，GTA6／异环仍需各自实机验证。优先用于离线单机。

## 2.5 修改思路

2.5 的核心是**把复用链路从“游戏 MV + 硬切”换成“GPU1 自算光流 + Prism Carry 两段式落地”**：

1. **GPU1 Lumenite 光流**：在副卡上实现亮度金字塔、ZMSAD 粗搜索、Lucas-Kanade 亚像素细化、双边中值、置信度与两遍 à-trous 平滑，输出 `/4` 光流场，替代游戏 MV 喂给 Prism 复用。
2. **Prism Carry v2 两段式时序**：完整 NR 发射帧只保存 `log2(neural/base)` landed edit，不当帧直接硬切显示；下一复用帧才通过深度校验 warp 采样新 edit，按 `Blend=0.70` 与旧 carry 混合。新 NR 与上一轮复用不再逐帧硬切，整屏闪烁被压下去。
3. **`NRCadence=3` 稳定节奏**：1 帧完整 NR 锚点 + 2 帧光流复用。完整 NR 每 3 帧重置误差，避免连续光流传播累积成大面积波浪。实测 `captures=5523 / composes=10800`，约 1:1.96。
4. **双卡 DLSS FG 与零回传呈现**：FG 继续在 GPU1 运行，2x 已验证 `errors=0`、`invalid-input=0`；保留 4x、FGPairFlow 与每遍独立网络／分辨率控制。
5. **面板更名**：独立面板与叠加层标题改为 `MGPU Prism 2.5（NR杀手）`。
6. **本地参数**：新增《白银之城》本地配置快照 `configs/silver-palace.ini`；保留剑星、异环本地参数对照，并全部核对 Prism 2.5 关键键。
7. **新增实验源码**：双向两侧复用 `prism_bidi.cpp`（DLSSNR-AMD 调度参考）与 GPU1 XeSS FG 2x `fg_xess.cpp`，默认关闭。
8. **鼠标输入修复**：单显示器默认启用 `DcompOverlay=1` + `PanelOverPicture=1`，神经画面叠加在游戏自身窗口上，游戏原生接收鼠标／键盘，面板打开时仍可用鼠标操作；同时修复 `DcompOverlay=0` 独立窗口模式下点击穿透与焦点回收逻辑。

## 实机验证（白银之城开发机）

RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12，`NRCadence=3`、`PrismCarry=1`、`Passes=1`、`NRScale=0.74`、DLSS FG 2x：

- `[MGPU][NRREUSE][LIVE] engine=PRISM cadence=3 motion=FLOW stability=0.30 steady=0.50 band=0.060`。
- `[MGPU][FG] handoffs=16680 generated=16679 presented-gen=16676 presented-real=16677 dropped=2 errors=0 invalid-input=0`。
- 用户实机观感：大波浪消失，画面达到目标观感的约 70%；剩余差距在高速转动新露出区域、遮挡边缘与 `/4` 光流场细节。
- `NRCadence=1` 实测出现大面积波浪状扭曲，已从发布路径移除；发布默认固定 `NRCadence=3`。

## 项目借鉴

- MGPU／Neural Coprocessor 0.6.0（Marcelo Guibout，MIT）
- Prism NR（ChefZC／ChefDavid0815，MIT）
- LumeniteFX Kernel（Afzaal / Kaidō，AGNYA License Rev 1.4；公开分发修改版前需作者许可）
- OptiScaler F5 细节复用路线
- DLSSNR-AMD（双向复用参考）
- ReShade、Dear ImGui、MinHook、DLSSNR-Cost-Scaler、JetBrains Mono

## 已知限制

- 光流为屏幕空间、`/4` 网格估计，遮挡背后与屏幕外新露出区域无法真实恢复。
- 不承诺所有游戏无闪烁／无拖影；DLSS FG 自身可能产生果冻、遮挡或小物体伪影。
- 尚无 GTA6／异环实机验收、PresentMon 独立显示对照、多机型与长时间稳定性记录。
- 项目不分发 NVIDIA DLL、模型或 SDK 头文件；用户需自备 `nvngx_dlssnr.dll` 与 `nvngx_dlssg.dll`。
- **鼠标操作 NR 画面**：本版在单显示器默认 `DcompOverlay=1` + `PanelOverPicture=1` 下已可直接用鼠键操作；仅在强制 `DcompOverlay=0` 的独立窗口模式下，手柄辅助操作 NR 画面属于已知机制 bug，推荐游玩支持手柄的游戏或切回 `DcompOverlay=1`。