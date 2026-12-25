# Dual-GPU-DLSS-5-china-FG 2.5.2（MGPU Prism 2.5｜《白银之城》专项版本）

**《白银之城》专项版本｜开发周期超过 2000 小时｜4K 实机验证｜性能提升 40%**

> **4K 实机验证声明**：本版本针对《白银之城》（TapTap UE5、D3D12、3840×2160）完成 4K 实机验证，主卡 RTX 3070 Ti 负责游戏渲染与 DLSS SR，副卡 RTX 5060 Ti 负责 DLSS NR、Prism 光流复用、FG 与 Present。
>
> **2K 分辨率没有验证**：2K 及以下分辨率未做验证，可能出现闪烁、拖影或画面异常；**有闪烁请自己调参数修复**。本项目的算法、阈值和复用参数只按 4K 画面标定，作者只做 4K，不保证 2K 效果，也不会替用户适配 2K。

## 2.5.2 版本定位

- **《白银之城》专项版本**：本发布包按《白银之城》4K 实机运行版本打包，其他游戏必须自行调参并逐项验证，不能把《白银之城》配置当作通用配置。
- **性能提升 40%**：每 2 帧模式（`NRCadence=3`：1 帧完整 NR + 2 帧 Prism Carry 复用）在 4K 实机下相比每 1 帧全量 NR，副卡性能达到每 1 帧的 140%，即性能提升约 40%。
- **开发周期超过 2000 小时**：从双卡跨适配器传输、DLSS NR 副卡链路、GPU1 全分辨率光流到 Prism Carry 两段式复用，均在大量黑箱与反复实机 A/B 中硬啃完成。
- **2.5.2 关键修复**：
  - `Cadence3Consumed=1`：每 2 帧节奏改为按已消费帧计数，修复 GPU1 落后时按游戏帧时钟判断导致复用帧退化为完整 NR 的问题，恢复稳定的 `captures:composes = 1:2`。
  - `ShakeCadence1=0`：大幅镜头晃动时不再把 cadence 3 退回 cadence 1，保持每 2 帧节奏稳定。
  - XeSS FG 2x 运行库已随包附带（`033-runtime\033-xemfg\libxell.dll`、`libxess_fg.dll` 及 VC 运行库）；需要时在面板开启 XeSS FG 2x 并重启游戏，`DcompOverlay=0` 走 HWND bridge 窗口。
  - 当前运行配置快照为 `NRCadence=3`、`Cadence3Consumed=1`、`ShakeCadence1=0`、`PrismCarry=1`、`PrismRealMV=0`、`NRScale=1.00`、`NRScale2=0.30`、`Passes=1`、`FrameGen=0`、`XeSSFG=0`、`DcompOverlay=0`。
  - 插件 SHA-256：`20E84D0A935A80981AFE04892F2FDE3357C8C626AFB444408333859AD6972449`；核心源码 `prism_reuse.cpp` SHA-256：`39EA26D7A84F392F5B859F55233C238340A04E5B130EAE4410A27F97FF26292B`。

## 算法总览

1. **双卡分工与跨适配器传输**：主卡保留游戏渲染与 DLSS SR；副卡负责 DLSS NR、Prism 光流复用、FG 与 Present。颜色、深度等通过共享堆 / copy queue / fence 跨卡传递，神经结果不回传给游戏卡。
2. **副卡 DLSS NR**：在第二张显卡执行 DLSS NR 神经重建，不与主卡游戏渲染争用同一份 GPU 时间片。
3. **GPU1 全分辨率光流（Lumenite 路线）**：5 层亮度金字塔、宽范围 ZMSAD 粗搜索、Lucas-Kanade 亚像素细化、Tikhonov 先验、3×3 双边中值、置信度快速下降滤波与两遍 à-trous 平滑，最终双线性上采样到全分辨率。
4. **Prism Carry v2 两段式复用**：发射帧计算 `log2(neural/base)` 神经编辑量并保存 landed edit；落地帧做深度校验 warp 采样与同深度环形回退；后续复用帧沿 carry + landed warp 追踪，配合颜色指纹、频带分离与同深度填充。
5. **每 2 帧模式（`NRCadence=3` + `Cadence3Consumed=1`）**：3 帧中 1 帧完整 NR 锚点 + 2 帧光流复用，锚点重新清零误差；`Cadence3Consumed=1` 按实际消费帧计数，避免 GPU1 落后时节奏被游戏帧时钟冲掉。
6. **静态判定与静态滞回**：按 4K 像素尺度标定静止阈值、运动滞回、`staticLock` 与 `shake` 检测；`ShakeCadence1=0` 防止运动抖动打断 cadence 3。
7. **引擎 MV 可选分支（`PrismRealMV`）**：支持有唯一稳定真实 MV 的游戏直接使用引擎运动向量；《白银之城》存在多个同尺寸 1920×1080 MVEC 候选，开启会误选并导致闪烁，因此本版本固定 `PrismRealMV=0`。DLSS FG 仍可使用真实 MV。
8. **副卡 FG 与呈现**：支持 DLSS FG 2x／4x（`FGPairFlow`、`FGRealMV` 等控制），另随包附带 XeSS FG 2x 实验运行库；副卡本地完成呈现，不回传神经画面。
9. **Depth Tap 与窗口呈现**：通过 ReShade 深度 Tap 为 NR 和 FG 提供深度输入；支持 DComp 叠加与 HWND bridge 窗口，本版快照 `DcompOverlay=0` 用于 XeSS FG HWND bridge 路径。

完整流程、算法细节与参数见下文，以及 [ARCHITECTURE.md](ARCHITECTURE.md)、[PARAMETERS_AND_ALGORITHMS.md](PARAMETERS_AND_ALGORITHMS.md)。

## 一、工作流程

```text
主卡 GPU0：游戏渲染／游戏自身 DLSS SR
 ↓ 按游戏帧序号绑定颜色、深度与运动向量
 ↓ 共享堆 / copy queue / fence 跨卡传输，不把神经结果回传给游戏卡
副卡 GPU1：DLSS NR 完整求值（每 NRCadence 帧一次，默认每 3 帧一次）
 ↓ 同时运行 GPU1 Lumenite 光流金字塔（/128 → /64 → /32 → /16 → /8 → 全分辨率）
副卡 GPU1：Prism PX1 / Finish 编辑量拟合与当前帧重建
 ↓ 发射帧保存 landed edit，不当帧直接硬切显示
副卡 GPU1：复用帧用 Prism Carry 沿光流追踪 landed edit
 ↓ 落地帧按 Blend=0.70 与旧 carry 混合，Steady=0.50 / Band=±0.06 压偏差
 ↓ 后续复用帧继续 carry + landed warp 追踪，新露出区域用同深度邻域填充
副卡 GPU1：DLSS Frame Generation 2x／4x（可选 XeSS FG 2x 路径）
 ↓ Present → 显示器
```

关键点：

- **GPU1 自己算光流，不依赖游戏 MV 做复用追踪**；游戏 MV 仍可交给 DLSS FG 使用，两条链互不混淆。源码同时保留 `PrismRealMV=1` 的引擎 MV 复用分支，但《白银之城》必须设为 `PrismRealMV=0`。
- **`NRCadence=3` 是稳定默认**：一帧完整 NR 锚点 + 两帧 Prism 光流复用。完整 NR 每 3 帧把误差清零，避免光流连续传播累积成大波浪。
- **`NRCadence=1` 不推荐**：1 帧完整 NR 只间隔 1 帧，若落入连续光流-only 补帧会缺少新锚点，实测出现大面积波浪状扭曲；自适应 cadence1 光流补帧分支已移除。
- **光流误差不会回写 NGX 历史**：复用帧只影响当前显示画面，不把重投影像素再喂给神经网络。
- 神经遍数、NR 更新节奏和 FG 倍率是三个独立概念：`Passes` 是串行 NR 遍数，`NRCadence` 是 NR／复用节奏，`FGX／FGMulti` 是输出帧生成倍率。

## 二、项目借鉴

2.5 站在多个开源项目的肩膀上，只在自己的双卡桥接链上重新适配：

- **MGPU／Neural Coprocessor 0.6.0**（Marcelo Guibout，MIT）：双卡传输、NGX 句柄、DLSS NR／FG 基础链路。
- **Prism NR**（ChefZC／ChefDavid0815，MIT）：独立中文面板、PX1 编辑量拟合、Carry／landed／Steady／Fill 复用思路、调色与角色守护。
- **LumeniteFX Kernel**（Afzaal / Kaidō，AGNYA License Rev 1.4）：光流金字塔核心参考。我们把其 Flow 管线移植为 GPU1 的 D3D12 compute 着色器，并在本版加入全分辨率输出、宽范围多尺度粗搜索、Patch 残差拒绝与快速下降置信度；许可原文见 `licenses/LumeniteFX-AGNYA.txt`。
- **DLSS5-Feeder / video2dlssnr 路线**：借鉴其 4 层金字塔 LK、Tikhonov 先验、3×3 median、3×3 patch 残差与低置信度快速剔除思路；本版实现于 `src/prism_reuse.cpp` 的 GPU1 compute 光流。
- **Prism NR dl-1.10.1** 与 **OptiScaler F5** 细节复用路线：提供 Carry 时序、复用帧混合和细节保留的对比基线。
- **DLSSNR-AMD**（mochizuki0323）：双向两侧复用的实验实现参考，对应 `src/prism_bidi.cpp`，默认不启用。
- **ReShade**（Crosire，BSD 三条款）、**Dear ImGui**、**MinHook**、**DLSSNR-Cost-Scaler**、**JetBrains Mono**：运行与界面基础。

详细归属、许可路径和不分发项见 [THIRD_PARTY.md](THIRD_PARTY.md)。

## 三、功能介绍

- **Prism 2.5（NR杀手）**：独立中文面板与叠加层标题为 `MGPU Prism 2.5（NR杀手）`，面板控制遍数、每遍网络、每遍分辨率、强度、风格、调色、角色守护、NR 节奏、DLSS FG 和实验选项。
- **副卡 Lumenite 光流估计**：GPU1 compute 完整实现 5 层亮度金字塔、宽范围 ZMSAD 粗搜索、10 候选逐级放大、Lucas-Kanade 亚像素细化、Tikhonov 先验、3×3 双边中值、5 点对齐置信度、快速下降时间滤波与两遍 à-trous 平滑；最终双线性上采样到**全分辨率**交给 Prism 复用。
- **Prism Carry v2 两段式复用**：发射帧只计算并保存 `log2(neural/base)` 编辑量，入场用 `launchTrust = saturate(flowTrust × colorTrust)` 门控完整 NR 混合；落地帧用深度校验 warp 采样并按 `Blend=0.70` 混合；后续帧沿 carry + landed warp 追踪。包含 3×3 邻域 despeckle、方差裁剪、低频／高频带分离、颜色指纹、`colour-confidence` 与同深度填充。
- **低频带屏幕坐标采样**：`LowLandedEdit` 在当前屏幕坐标做 3×3 同深度邻域平均，避免 warp 坐标邻居采样在略偏地面光流下拖出脏影子。
- **NR 节奏**：支持 `NRCadence=2/3`，发布默认 `NRCadence=3` 并开启 `Cadence3Consumed=1`；每 3 帧完成 1 次完整 NR 与 2 次 Prism 复用，降低副卡神经求值压力。
- **引擎 MV 复用分支（可选）**：`PrismRealMV=1` 时跳过 GPU1 光流并直接使用游戏 `motion` 纹理；《白银之城》存在多个同尺寸 MVEC 候选，**本发布配置固定 `PrismRealMV=0`**。
- **DLSS FG 2x／4x**：副卡 DLSS Frame Generation，2x 每组一张中间帧，4x 每组三张不同时间位置的生成帧；当前《白银之城》快照 `FrameGen=0`（默认关闭，面板可开启），`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`。
- **XeSS FG 2x（实验路径）**：`XeSSFG=1` 时由 GPU1 走 XeSS FG 2x；运行库已随包放在 `033-runtime\033-xemfg\`，当前快照 `XeSSFG=0`，在面板开启后需重启游戏生效。
- **每遍独立控制**：支持三遍串行、每遍独立网络 Light／Full 与 30%–100% 分辨率滑条、第三遍最终输出；当前《白银之城》快照使用 `Passes=1`、`NRScale=1.00`。
- **双卡零回传呈现**：GPU1 本地完成 NR、Prism、FG 和 Present，不把神经画面回传游戏卡；本版快照 `DcompOverlay=0`、`PanelOverPicture=1`。
- **测试与诊断**：`Perf11`、`FGInstr`、`LatSplit`、`[MGPU][NRREUSE]` 周期日志、`[MGPU][FG]` 计数可用于定位瓶颈。

## 四、新算法写明

### 1. GPU1 Lumenite 光流（`src/prism_reuse.cpp`）

从 LumeniteFX Kernel 的 Flow 管线移植并增强为 7 个 D3D12 compute 着色器，最终输出全分辨率运动场（`flow=full-res`）：

1. **亮度金字塔**：`/8` 从当前颜色 4×4 采样平均转亮度，再 box 降采样到 `/16 /32 /64 /128`；只比亮度，规避色彩与曝光差异。

2. **粗层 `/128` 宽范围搜索**：
   - 候选为上一帧光流（折算到 `/128`，限 ±512 cell）和零向量二选一；
   - 代价函数为 **9 点零均值 SAD（ZMSAD）+ 深度惩罚**，亮度整体变化不影响匹配，深度不一致最高乘 4；
   - 以种子为中心做 8 方向多尺度步进 `8 → 4 → 2 → 1`，覆盖约 ±15 个粗层 cell（4K 下约 ±1920 px），再补 ±3 cell 局部搜索；旧版只做 ±3 cell（约 ±384 px），快速相机运动容易超出范围并拖住复用画面。

3. **逐级放大 `/64→/32→/16→/8`**：每级对粗层 `3×3` 邻域 + 上一帧光流共 10 个候选做 ZMSAD + 深度惩罚锦标赛；随后 **6×6 高斯窗 Lucas-Kanade 亚像素细化** 2 次迭代，带 **0.02 Tikhonov 先验权重**，用结构张量特征值把弱纹理解拉向种子；最后过 **3×3 双边中值**（亮度门限 0.05，至少 3 个有效值）砍掉光流尖刺。

4. **置信度 `/8`**：
   - 5 点对齐 patch 的方差相似度；
   - 5 点 patch SAD 相对局部对比度的残差拒绝：`saturate(1 − sad/(0.75×contrast+0.02))`；
   - 4 邻域空间一致性；
   - 运动长度惩罚 `1/(0.05×|mv|+1)`；
   - **快速下降／慢速恢复时间滤波**：置信度变差时 `alpha=1.0` 当帧立即降权，变好时 `alpha=0.1` 缓慢恢复。

5. **两遍 à-trous 平滑 `/8`**：权重为 `置信度^3 × 亮度相似 × 深度门控`，dilation 先 1 后 2；无深度时改用光流相似度门控；填补低纹理区域的光流洞且不跨物体边缘扩散。

6. **全分辨率输出**：最终把 `/8 → 全分辨率` 双线性上采样写入 `gMotion`；置信度仍以 `/8` 保存并在完整分辨率双线性采样。旧 `/4` 输出网格已移除，消除 4 px 子像素吸附。

### 2. Prism Carry v2 两段式复用

- **发射帧（完整 NR 帧）**：先沿上一帧 carry 显示旧状态；新 NR 结果先计算为 `log2(neural/base)`，做 3×3 亮度 despeckle（±0.1 stop），把旧 carry 做方差裁剪到当前邻域编辑范围（±0.1），再以 `Steady=0.50`、`Band=±0.06` 窄带限制只压同表面偏差；保存为新的 landed edit 与深度。完整 NR 帧本身按 `launchTrust = saturate(flowTrust × colorTrust)` 计算 `launchFresh = lerp(1.0, alpha, launchTrust)` 与 carry 混合，并立即保存，避免错误匹配把旧高频细节留在移动边缘。

- **落地帧（下一复用帧）**：发射帧的进行中 warp 转为 landed warp，通过 `warpL` 采样新的 landed edit 并做深度校验；采样失败时按 2／4／8／16／32 px 同深度环形邻域回退，最后兜底同像素 landed edit。

- **后续复用帧**：沿 carry + landed warp 双线性追踪，深度必须匹配；另外用当前帧 3×3 log-luma 范围做颜色指纹检查（范围内 0.25 stop 满信任，偏出 0.5 stop 信任归零）。新露出或追踪失败区域用 2／4／8／16／32 px 同深度邻域填充并继承 warp。

- **频带分离**：`low = LowLandedEdit`，取当前屏幕坐标 3×3（偏移 ±2 px）同深度 landed edit 平均；`high = n − low`。低频光照带在 landed 可用时无条件保留，高频细节带才乘 `alpha × flowTrust × colorTrust`。

- **F5 分摊与置信度联动**：`PrismStability=0.30` 表示每周期目标收敛 `1−0.30=0.70`；`NRCadence=3` 时每帧 `spread_alpha = 1 − 0.70^(1/3) = 0.331`。`flowTrust = smoothstep(0.05, 0.45, flowConf)`，实际混合比例 `alpha = lerp(0.331+0.30, 0.331, flowTrust)`，低置信度最高升到 0.631，让失败光流更快退出而不是拖尾。

- **稳定约束**：`ReuseSteady=0.0`、`ReuseGuardMaxDropped=0.0` 关闭旧复用门限；当前版本保留 `launchTrust`、`flowTrust`、`colorTrust`，没有再回退为“完全无置信度门控”。

### 3. F5 细节复用基础、引擎 MV 分支与路径边界

- Prism 2.5 底层保留 OptiScaler F5 风格的 `log2` 细节编辑量复用、深度门控与 F5 Spread；2.5 在其上叠加 Prism Carry 两段式落地、GPU1 全分辨率光流、置信度门控与频带分离。
- `PrismRealMV` 分支仍在共享源码中：`PrismRealMV=1` 且存在引擎 `motion` 时，`capture_prism/compose_prism` 跳过 `flow_update()` 并使用游戏 MV，此时 `FlowConfAt` 返回 1.0。《白银之城》开启会因同尺寸 MVEC 候选误选导致闪烁，所以发布配置为 `0`。
- 先前 `adaptive_cad1`（`NRCadence=1` 自适应光流补帧）因实机大波浪已移除，不包含在发布路径中。

### 4. 实验算法（默认关闭）

- **双向两侧复用**（`src/prism_bidi.cpp`）：移植 DLSSNR-AMD 默认调度，相邻两个 NR 锚点共同重建中间帧，`delay=false` 非拆分双向；仅作研究选项。
- **XeSS FG 2x**（`src/fg_xess.cpp`）：在 GPU1 包装 Prism 交换链，使用 GPU1 本地代理运动／深度纹理，让 XeSS-FG 在副卡生成 2x 中间帧；运行库位于 `033-runtime\033-xemfg\`（`libxell.dll`、`libxess_fg.dll`），当前配置 `XeSSFG=0`，面板开启后重启生效。

## 五、实机数据与验收边界

测试环境：《白银之城》，Windows 11，RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12。

本版 4K 实机日志记录：

```text
[MGPU][NRREUSE] ARMED 3840x2160 fmt=24: engine=PRISM-CARRY(log2 edit + landed + warp + fill + F5 spread + flow-conf + band-split + colour-conf + despeckle + variance-clip) cadence=3 ...
[MGPU][NRREUSE] prism carry params: stability=0.30 steady=0.50 band=0.060 target=0.70 per-frame spread=0.331 flow=full-res.
[MGPU][NRREUSE][LIVE] engine=PRISM captures=900 composes=1800 cadence=3 since=2 mode=2 spread_alpha=0.331 motion=FLOW mvpair_rej=0 flow_frames=2700.
```

- `captures=900` 与 `composes=1800` 稳定为 `1:2`，对应 `NRCadence=3` + `Cadence3Consumed=1` 的“1 次完整 NR + 2 次 Prism 复用”节奏。
- `engine=PRISM`、`motion=FLOW`、`flow=full-res` 证明复用帧使用 GPU1 自算全分辨率光流，不是游戏 MV；`mvpair_rej=0`。
- **性能提升 40%**：每 2 帧模式在 4K 实机下相比每 1 帧全量 NR，副卡性能达到 140%，即提升约 40%。
- **4K 实机验证通过；2K 分辨率没有验证**。2K 及以下可能出现闪烁、拖影，遇到闪烁请自己修改参数修复，本版本不提供 2K 适配承诺。
- 本版为《白银之城》专项记录，不是 GTA6／异环或跨硬件兼容性证明；PresentMon 独立显示对照、长时间稳定性与多游戏验收仍未完成。

更多边界见 [RESULTS.md](RESULTS.md) 与 [PARAMETERS_AND_ALGORITHMS.md](PARAMETERS_AND_ALGORITHMS.md)。

## 六、运行环境与安装

- 64 位 Windows；本机为 Windows 11。
- 两张可用 NVIDIA 显卡；副卡必须能运行 DLSS NR（以及使用 DLSS FG 时的 DLSSG）。
- 游戏需安装支持 add-on 的 64 位 ReShade；2.5 实机重点是 D3D12。
- 用户需自备 `nvngx_dlssnr.dll`、`nvngx_dlssg.dll`；**项目不分发 NVIDIA DLL、模型或 SDK 头文件**。

核心目录（`<游戏目录>` 为实际 exe 所在目录）：

```text
<游戏目录>/
├─ nvngx.dll_mgpu_bridge.addon64
├─ mgpu.ini
├─ gpu1.ini
├─ ReShade.ini
├─ ReShade2.ini
├─ d3d12.dll
├─ D3D12/
│ └─ D3D12Core.dll
├─ panel_simple.txt
├─ mgpu/
│ ├─ nvngx_dlssnr.dll 用户自备，不随包提供
│ └─ PUT_NVIDIA_DLSSNR_MODEL_HERE.txt
├─ reshade-shaders/
│ └─ Shaders/
│  └─ mgpu_depth_tap.fx
└─ 033-runtime/
  └─ 033-xemfg/
   ├─ libxell.dll
   └─ libxess_fg.dll
```

插件文件名中的 `nvngx.dll` 是完整文件名的一部分，不能修改。NVIDIA 模块必须放在 `mgpu` 子目录，不要放在 exe 旁。从 TapTap 启动器启动游戏，不要直接运行 exe。详细步骤见 [INSTALL.md](INSTALL.md)。

## 七、面板与快捷键

| 操作 | 按键 |
|---|---|
| 打开／关闭独立 Prism 面板 | 小键盘 `*` |
| 选择与调整 | 方向键 |
| 翻页 | `Tab` |
| 进入自定义调色台 | `Enter` |
| 手动 Arm | `Ctrl＋Alt＋F10` |
| 仅在 Dcomp 模式隐藏／恢复神经画面 | `Ctrl＋Alt＋F6` |

`Home` 属于 ReShade。独立面板配置位于 `mgpu_panel.ini`；可把 `[Panel]` 下的 `OverlayKey=Multiply` 改为 `OverlayKey=F8` 等受支持键名。

## 八、游戏本地参数对照

以下文件是实机配置快照，用于玩家对照，不代表所有机器都应照抄。先退出游戏，把目标文件复制为游戏 exe 旁的 `mgpu.ini`；替换前保留自己的配置。

- **[白银之城本地参数](configs/silver-palace.ini)**：本次 2.5.2 最终验收快照，与发布包内 `mgpu.ini` 逐字节一致。RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，4K，`Depth=1`、`MVec=3`、`DepthInverted=1`、`Passes=1`、`NRScale=1.00`、`NRScale1=1.00`、`NRScale2=0.30`、`NRScale3=1.00`、`NRPreset1=0`、`NRCadence=3`、`Cadence3Consumed=1`、`ShakeCadence1=0`、`PrismCarry=1`、`PrismRealMV=0`、`PrismStability=0.30`、`PrismSteady=0.50`、`PrismBand=0.06`、`PrismWarp=0`、`PrismX1=0`、`PrismSync=0`、`ReuseSteady=0.0`、`ReuseGuardMaxDropped=0.0`、`FrameCap=0`、`FrameGen=0`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`、`FGPace=1`、`XeSSFG=0`、`DcompOverlay=0`、`PanelOverPicture=1`。**不要把这个配置的 `NRCadence` 改成 1，也不要在《白银之城》把 `PrismRealMV` 改为 1。**
- **剑星本地参数**（`configs/stellar-blade.ini`）：三遍串行网络的本地对照快照；NR 保留真实游戏向量，`NRVectors=chain`、`PrismNRVecZero=0`，FG 4x。文件故意不写 `FGPairFlow`，用于对照全局缺省开启规则。`FrameCap=115`、`Perf11=1`、`FGInstr=1`、`LatSplit=1` 为测试值，不是通用推荐。
- **异环本地参数**（`configs/yihuan.ini`）：保留该游戏的 NR 零向量路线，`MVecTap=0`、`MVecLearned=99`；`FGPairFlow=1` 是 FG 独立运动来源，不改变 NR 的每游戏向量选择。另附 `configs/yihuan_finish_grade.ini` 的 17 项自定义调色。

完整活动参数逐项说明与原始键值见 [PARAMETERS_AND_ALGORITHMS.md](PARAMETERS_AND_ALGORITHMS.md)。以上快照只说明对应实机配置和运行验证条件，不承诺其他机器无闪烁、无拖影或相同帧率。

## 九、已知问题与使用边界

- **2K 分辨率没有验证**：2K 及以下可能出现闪烁、拖影；项目只按 4K 标定，**有闪烁请自己修改参数修复**，不保证 2K 效果。
- `NRCadence=1` 在连续光流补帧下会累积误差并产生大面积波浪；发布默认必须使用 `NRCadence=3`（或回退到 2）。
- 光流是屏幕空间估计：遮挡背后和屏幕外新露出区域无法真正恢复，只能依赖同深度填充与 1–2 帧后的新 NR 锚点。
- 《白银之城》`PrismRealMV=1` 会因同尺寸 MVEC 候选误选导致静止／运动闪烁；该开关只建议在 MV 候选唯一稳定的游戏本地测试。
- 不声称“所有场景零闪烁／零拖影”；DLSS FG 自身还可能产生果冻、遮挡或细小物体伪影。
- 运行中不要修改游戏分辨率、DLSS 模式或会重建交换链的选项；先退出再修改。
- XeSS FG 运行库虽已随包附带，但 `XeSSFG=1` 仍属实验分支；面板切换后需重启游戏。`DcompOverlay=0` 为本版快照设置，用于保持 HWND bridge 窗口与 XeSS FG 兼容。
- 注入、窗口 hook 与第三方覆盖层可能触发反作弊；在线游戏账号风险由使用者承担。
- 尚无 GTA6／异环／多机型／长时间稳定性／端到端输入延迟验收。

## 十、源码与构建

核心实现：

```text
src/prism_reuse.cpp GPU1 Lumenite 光流 + Prism Carry v2 复用 / F5 细节复用 / PrismRealMV 分支
src/prism_reuse.hpp 复用模块接口与配置
src/prism_bidi.cpp 双向两侧复用实验路径
src/fg_xess.cpp GPU1 XeSS FG 2x 实验路径
src/gpu1_context.cpp 多遍神经链、跨卡输入、NR 节奏、最终输出与分段计时
src/prism_x1_multi.cpp 独立 PX1 实例与三遍包装
src/prism_x1.cpp GuidedFit、当前帧重建、GuardEdit 与合成
src/prism_finish.cpp Prism 调色、风格与角色守护
src/fg_gpu1.cpp 副卡 DLSS FG 2x／4x、调度和 Present 交接
src/fg_pair_flow.cpp FG 颜色对独立运动估计（FGPairFlow）
src/poverlay.cpp 独立中文面板与叠加层
src/worker.cpp 神经开关与呈现线程交接
```

发布副本已完成 CMake + Visual Studio 17 2022 Release 构建验证（`mgpu_bridge.addon64` SHA-256 `20E84D0A935A80981AFE04892F2FDE3357C8C626AFB444408333859AD6972449`），并已部署到《白银之城》4K 实机验证。构建工具、依赖获取和复现边界见 [BUILD.md](BUILD.md)。源码包不附带 NVIDIA SDK 头文件；构建者需阅读官方许可后运行 `tools/fetch_ngx_headers.ps1` 获取固定版本。

## 十一、致谢与授权

- MGPU／Neural Coprocessor：Marcelo Guibout，MIT。
- Prism NR：ChefZC／ChefDavid0815，MIT。
- LumeniteFX Kernel：Afzaal（Kaidō），AGNYA License Rev 1.4（见 `licenses/LumeniteFX-AGNYA.txt`）。
- DLSSNR-AMD、OptiScaler F5、DLSS5-Feeder / video2dlssnr 贡献的算法思路：仅作研究参考与重新实现依据。
- ReShade：Crosire 与贡献者，BSD 三条款。
- Dear ImGui、MinHook、DLSSNR-Cost-Scaler、JetBrains Mono：各自原许可。

项目主体与新增代码沿用 [MIT 许可](LICENSE)，不代表上述作者或厂商为本分支背书。公开分发本修改版前，请特别确认 LumeniteFX AGNYA 许可对公开分发修改版的要求。

## 发布文件

```text
MGPU-Prism-SilverPalace-2.5.2-Runtime.zip
MGPU-Prism-2.5.2-Source.zip
SHA256SUMS-2.5.2.txt
```

- 运行包：`nvngx.dll_mgpu_bridge.addon64`、`mgpu.ini`、`configs\silver-palace.ini`、`gpu1.ini`、`ReShade.ini`、`ReShade2.ini`、`ReShadePreset.ini`、`d3d12.dll`、`D3D12\D3D12Core.dll`、`panel_simple.txt`、`mgpu_panel.ini`、深度 tap、`033-runtime\033-xemfg\` 运行库、中文安装说明与许可。
- 源码包：完整源码、`PARAMETERS_AND_ALGORITHMS.md`、文档、资源与测试；不包含 NVIDIA DLL、模型与 SDK 头文件。
- 校验：`SHA256SUMS-2.5.2.txt` 给出两个 ZIP 的 SHA-256；包内 `SHA256SUMS.txt` 给出运行包文件的逐项 SHA-256。