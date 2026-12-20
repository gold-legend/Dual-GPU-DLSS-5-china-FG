# MGPU Prism 2.5（NR杀手）

**专为《GTA6》《白银之城》《异环》等次世代重型作品开发的双卡神经渲染项目：主卡渲染游戏，副卡执行 DLSS NR、Prism 2.5 光流复用、神经呈现与 DLSS Frame Generation，目标是把双卡链路压到超高的性能表现。**

这是基于 **MGPU／Neural Coprocessor 0.6.0**、**Prism NR** 与 **LumeniteFX Kernel** 的社区二次开发版本。它不是 NVIDIA、Prism NR、LumeniteFX 或游戏厂商的官方组件，也不是简单的参数合集：2.5 新增了副卡光流估计、Prism Carry 两段式落地复用、NR 每 2／3 帧调度和双卡帧生成链路，是面向重型 4K 游戏负载的完整工程版本。

> **实验性预发布版本。** 不承诺所有游戏兼容、所有显卡组合零闪烁／零拖影或固定性能提升。当前实机验收记录来自《白银之城》；《GTA6》与《异环》作为首要适配目标和本地参数对照保留，仍需各自实机验证。优先用于离线单机。

## 2.5.1 更新：四周闪烁修复与 78% 画面干净度

2.5.1 基于《剑星》实机日志定位并修复了“闪烁只集中在显示器四周”的问题：

- **现象到代码路径**：异步复用帧通过 `q = uv + MotionUv(uv)` 取上一帧；相机移动时，屏幕边缘像素的 `q` 很容易越出 `[0,1]`。旧版 `WarpEdit()` 对越界像素直接返回 `trust=0`，而完整 NR 帧在边缘仍显示 100% 新 edit，于是边缘每 2／3 帧在“满 NR”和“仅 base”之间交替，中心区域却正常。
- **新思路一：越界转同深度 F5 Fill**。`q` 越界时不再丢弃历史，而是进入 F5 Fill，在画面内侧寻找同深度同表面残差；边缘像素重新得到可复用历史。
- **新思路二：完整帧与复用帧统一使用历史覆盖度门控**。令 `cov = ps.trust`，两边都用同一 `cov` 缩放本次显示的 edit 幅度：`cov≈0` 时两侧都显示 base；`cov` 部分有效时同比例缩放；中心 `cov≈1` 时继续运行原有 F5 Spread 异步复用，不退回每 1 帧。
- **异步节奏保持**：`ReuseGuardMaxDropped=0` 关闭 `MotionGuard` 锁存，避免 dropped 偏高时整帧退回同步 NR；日志保持 `engine=F5-detail`、`guard=0.000/OFF`、`motion=REAL`。
- **实机验收**：《剑星》4K、RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，`Passes=3`、`NRCadence=3`、`NRScale1/2/3=0.74`、`PrismX1=1`；用户实机验收画面干净度达到 **78%**（2.5 基线约 70%），四周周期性闪烁消失，中心异步复用保持生效。
- **当前构建**：`nvngx.dll_mgpu_bridge.addon64` SHA-256 `D7E34EDADBC582CDD0930C59060877B9F4FE789EC3AD2FF7CA4D698CA808C717`。

## 一、工作流程

Prism 2.5 的主路径如下：

```text
主卡 GPU0：游戏渲染／游戏自身 DLSS SR
  ↓ 按游戏帧序号绑定颜色、深度与运动向量
  ↓ 共享堆 / copy queue / fence 跨卡传输，不把神经结果回传给游戏卡
副卡 GPU1：DLSS NR 完整求值（每 NRCadence 帧一次，默认每 3 帧一次）
  ↓ 同时运行 Lumenite 光流金字塔，生成当前帧→上一帧的光流场
副卡 GPU1：Prism PX1 / Finish 编辑量拟合与当前帧重建
  ↓ 发射帧保存 landed edit，不当帧直接硬切显示
副卡 GPU1：复用帧用 Prism Carry 沿光流追踪 landed edit
  ↓ 落地帧按 Blend=0.70 与旧 carry 混合，Steady=0.50 / Band=±0.06 压偏差
  ↓ 后续复用帧继续 carry + landed warp 追踪，新露出区域用同深度邻域填充
副卡 GPU1：DLSS Frame Generation 2x／4x（可选 XeSS FG 2x 实验路径）
  ↓ Present → 显示器
```

关键点：

- **GPU1 自己算光流，不依赖游戏 MV 做复用追踪**；游戏 MV 仍可交给 DLSS FG 使用，两条链互不混淆。
- **`NRCadence=3` 是稳定默认**：一帧完整 NR 锚点 + 两帧 Prism 光流复用。完整 NR 每 3 帧把误差清零，避免光流连续传播累积成大波浪。
- **`NRCadence=1` 不推荐**：1 帧完整 NR 只间隔 1 帧，若落入连续光流-only 补帧会缺少新锚点，实测出现大面积波浪状扭曲；自适应 cadence1 光流补帧分支已移除。
- **光流误差不会回写 NGX 历史**：复用帧只影响当前显示画面，不把重投影像素再喂给神经网络。
- 神经遍数、NR 更新节奏和 FG 倍率是三个独立概念：`Passes` 是串行 NR 遍数，`NRCadence` 是 NR／复用节奏，`FGX／FGMulti` 是输出帧生成倍率。

处理链与计数器含义见[架构说明](ARCHITECTURE.md)。

## 二、项目借鉴

2.5 站在多个开源项目的肩膀上，只在自己的双卡桥接链上重新适配：

- **MGPU／Neural Coprocessor 0.6.0**（Marcelo Guibout，MIT）：双卡传输、NGX 句柄、DLSS NR／FG 基础链路。
- **Prism NR**（ChefZC／ChefDavid0815，MIT）：独立中文面板、PX1 编辑量拟合、Carry／landed／Steady／Fill 复用思路、调色与角色守护。
- **LumeniteFX Kernel**（Afzaal / Kaidō，AGNYA License Rev 1.4）：2.5 的光流金字塔核心参考。我们把其中 Flow 管线移植为 GPU1 的 D3D12 compute 着色器，而不是加载 ReShade `.fx` 效果；许可原文见 `licenses/LumeniteFX-AGNYA.txt`。AGNYA 许可允许私有修改，公开分发修改版需要作者许可，发布前请由发布者确认。
- **Prism NR dl-1.10.1** 与 **OptiScaler F5** 细节复用路线：提供 Carry 时序、复用帧混合和细节保留的对比基线。
- **DLSSNR-AMD**（mochizuki0323）：双向两侧复用的实验实现参考，对应 `src/prism_bidi.cpp`，默认不启用。
- **ReShade**（Crosire，BSD 三条款）、**Dear ImGui**、**MinHook**、**DLSSNR-Cost-Scaler**、**JetBrains Mono**：运行与界面基础。

详细归属、许可路径和不分发项见[第三方授权说明](THIRD_PARTY.md)。

## 三、功能介绍

- **Prism 2.5（NR杀手）**：独立中文面板与叠加层标题已更名为 `MGPU Prism 2.5（NR杀手）`，面板控制遍数、每遍网络、每遍分辨率、强度、风格、调色、角色守护、NR 节奏、DLSS FG 和实验选项。
- **副卡 Lumenite 光流估计**：GPU1 compute 完整实现亮度金字塔、ZMSAD 粗搜索、Lucas-Kanade 亚像素细化、双边中值、置信度、两遍 à-trous 平滑，输出 `/4` 光流场给 Prism 复用。
- **Prism Carry v2 两段式复用**：发射帧只计算并保存 `log2(neural/base)` 编辑量；落地帧才用深度校验 warp 采样并按 `Blend=0.70` 混合；复用帧继续 carry 追踪，同深度邻域填充新露出区域；完整帧保留 `Steady=0.50`、`PrismBand=±0.06` 窄带限制。
- **NR 节奏**：支持 `NRCadence=2/3`，发布默认 `NRCadence=3`；每 3 帧完成 1 次完整 NR 与 2 次 Prism 复用，降低副卡神经求值压力。
- **DLSS FG 2x／4x**：副卡 DLSS Frame Generation，2x 每组一张中间帧，4x 每组三张不同时间位置生成帧；默认配置 `FrameGen=4`、`FGX=2`、`FGMulti=2`（已实测 2x），4x 可通过配置或面板切到 4。
- **FGPairFlow**：2.4 起为全局缺省，FG 从两张最终颜色图独立估计运动，不改变 NR 的向量选择；`FGPairFlow=0` 可回退旧 FG 输入。
- **每遍独立控制**：三遍串行、每遍独立网络 Light／Full 与 30%–100% 分辨率滑条、第三遍最终输出。
- **双卡零回传呈现**：GPU1 本地完成 NR、Prism、FG 和 Present；提供 DcompOverlay 与独立窗口两种呈现方式。
- **实验路径**：`XeSSFG=1` 的 GPU1 XeSS Frame Generation 2x（`src/fg_xess.cpp`）；`PrismBidi` 双向复用（`src/prism_bidi.cpp`）。两者默认关闭，不作为本次验收结论。
- **测试与诊断**：`Perf11`、`FGInstr`、`LatSplit`、`[MGPU][NRREUSE]` 周期日志、`[MGPU][FG]` 计数可用于定位瓶颈。

## 四、新算法写明

### 1. GPU1 Lumenite 光流（`src/prism_reuse.cpp`）

从 LumeniteFX Kernel 的 Flow 管线移植为 7 个 D3D12 compute 着色器：

1. **亮度金字塔**：`/8` 直接取亮度，再 box 降采样到 `/16 /32 /64 /128`；只比亮度，规避色彩与曝光差异。
2. **粗层 `/128` 搜索**：候选为上一帧光流和零向量二选一；`7×7` 窗口搜索；代价函数为 **9 点零均值 SAD（ZMSAD）+ 深度惩罚**，亮度整体变化不影响匹配，深度不一致最高乘 4。
3. **逐级放大 `/64→/8`**：每级对粗层 `3×3` 邻域 + 上一帧光流共 10 个候选做 ZMSAD 锦标赛；随后 **6×6 高斯窗 Lucas-Kanade 亚像素细化** 2 次迭代，用结构张量特征值把弱纹理解拉向种子；最后过 **3×3 双边中值**（亮度门限 0.05）砍掉光流尖刺。
4. **置信度 `/8`**：由 pattern 方差相似度、4 邻域空间一致性、运动长度惩罚合成；采用非对称时间 EMA（变差快速降权，变好慢跟）。
5. **两遍 à-trous 平滑 `/8`**：权重为 `置信度^3 × 亮度相似 × 深度门控`，dilation 先 1 后 2；填补低纹理区域的光流洞且不跨物体边缘扩散。
6. **最终上采样 `/8 → /4`**：双线性上采样后交给 Prism 读取；这是当前精度边界，也是剩余细节损失的主要来源之一。

移植中保留了 Lumenite 的逐级结构，但把 ReShade 全局 shader 改成了 MGPU 的双缓冲 descriptor heap 与 GPU1 compute PSO，每帧在 `capture_prism`／`compose_prism` 开头更新。

### 2. Prism Carry v2 两段式复用

- **发射帧（完整 NR 帧）**：先沿上一帧 carry 显示旧 landed edit；新 NR 结果只计算为 `log2(neural/base)` 并保存为新的 landed edit，不在本帧直接切换显示。
- **落地帧（下一复用帧）**：发射帧的进行中 warp 转为 landed warp，通过深度校验采样新的 landed edit，按 `Blend=0.70` 与旧 carry 混合后显示。
- **后续复用帧**：沿 carry + landed warp 追踪，避免逐帧二次重采样；新露出区域用 2／4／8／16／32 px 同深度邻域填充。
- **稳定约束**：完整帧 `Steady=0.50`、`PrismBand=±0.06` 档窄带限制只压偏差，不整段拉旧值；`PrismStability=0.30` 控制 carry 扩散强度，`ReuseGuardMaxDropped=0.0` 关闭额外丢弃门限。
- 这套“保存—落地—追踪”流程，避免新 NR 与上一轮复用画面在同帧硬切造成整屏闪烁；这是 2.5 画质改善的核心之一。

### 3. F5 细节复用基础与 2.5.1 活动路径

Prism 2.5.1 在《剑星》实机验证的活动路径是 **F5-detail + F5 Spread + 游戏真实运动向量**（日志 `engine=F5-detail`、`motion=REAL`）：保留 OptiScaler F5 风格的 `log2` 细节编辑量复用、深度校验与同深度 F5 Fill；2.5.1 新增越界转 Fill 与 `cov = ps.trust` 历史覆盖度门控，解决屏幕边缘在完整帧／复用帧之间的幅度交替。Prism Carry v2 与 GPU1 Lumenite 光流代码仍保留在源码中作为可选／实验路径，但本次 78% 验收配置不依赖该路径。`adaptive_cad1`（NRCadence=1 连续光流补帧）仍因大面积波浪而不包含在发布配置中。

### 4. 实验算法（默认关闭）

- **双向两侧复用**（`src/prism_bidi.cpp`）：移植 DLSSNR-AMD 默认调度，相邻两个 NR 锚点共同重建中间帧，`delay=false` 非拆分双向；仅作研究选项。
- **XeSS FG 2x**（`src/fg_xess.cpp`）：在 GPU1 包装 Prism 交换链，使用 GPU1 本地代理运动／深度纹理，让 XeSS-FG 在副卡生成 2x 中间帧；需要 XeSS SDK 运行库，默认关闭。

## 五、实机数据与验收边界

测试环境：《白银之城》，Windows 11，RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12。

本次稳定版日志记录（`ReShade.log`）：

```text
[MGPU][NRREUSE][LIVE] engine=PRISM captures=5523 composes=10800
                       cadence=3 since=1 mode=1 blend=0.70 motion=FLOW
[MGPU][NRREUSE][LIVE] engine=PRISM ... stability=0.30 steady=0.50 band=0.060
[MGPU][FG] handoffs=16680 generated=16679 presented-gen=16676
           presented-real=16677 dropped=2 real-fallbacks=0
           invalid-input=0 busy=0 errors=0 pace=1 phase=75 pair-pairs=16679
           pair-history-fallback=1 half-ms=5.50; GPU1 imports=0
```

- `captures=5523` 与 `composes=10800` 的比例约 `1:1.96`，对应 `NRCadence=3` 的“1 次完整 NR + 2 次 Prism 复用”节奏。
- `engine=PRISM`、`motion=FLOW` 证明复用帧使用的是 GPU1 自算 Lumenite 光流，不是游戏 MV 或 Prism fg_pair_flow 冒充。
- FG 计数约 `handoffs ≈ generated ≈ presented-gen ≈ presented-real`，`errors=0`、`invalid-input=0`，说明 2x DLSS FG 路径稳定生成并提交。
- 2.5 历史基线：`NRCadence=3` 下大波浪消失，画面达到目标观感的约 **70%**；剩余差距主要在高速转动新露出区域、遮挡边缘与 `/4` 光流场造成的细节锐度。
- **2.5.1《剑星》实机验收**：4K、3070 Ti + 5060 Ti、`Passes=3`、`NRCadence=3`、`NRScale1/2/3=0.74`、`PrismX1=1`、`ReuseGuardMaxDropped=0`；日志为 `engine=F5-detail`、`guard=0.000/OFF`、`motion=REAL`。用户实机确认四周闪烁消失，画面干净度到达 **78%**（较 2.5 基线约 70% 提升约 7–8 个百分点）。
- 这些是单机单游戏记录，不是 GTA6／异环／跨硬件兼容性证明；PresentMon 独立显示对照、长时间稳定性与多游戏验收仍未完成。

更多边界见[实测与验收边界](RESULTS.md)。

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
├─ ReShade2.ini
├─ panel_simple.txt
├─ mgpu/
│  ├─ nvngx_dlssnr.dll        用户自备，不随包提供
│  └─ nvngx_dlssg.dll         仅 DLSS FG 需要，用户自备
└─ reshade-shaders/
   └─ Shaders/
      └─ mgpu_depth_tap.fx
```

插件文件名中的 `nvngx.dll` 是完整文件名的一部分，不能修改。NVIDIA 模块必须放在 `mgpu` 子目录，不要放在 exe 旁。详细步骤见[中文安装与排障指南](INSTALL.md)。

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

以下文件是本机实机配置快照，用于玩家对照，不代表所有机器都应照抄。先退出游戏，把目标文件复制为游戏 exe 旁的 `mgpu.ini`；替换前保留自己的配置。

- **[白银之城本地参数](configs/silver-palace.ini)**：本次 Prism 2.5 实机验收快照。RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，4K，`Depth=1`、`MVec=3`、`DepthInverted=1`、`Passes=1`、`NRScale=0.51`、`NRCadence=3`、`PrismCarry=1`、`PrismStability=0.30`、`PrismSteady=0.50`、`PrismBand=0.06`、`FrameGen=4`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`、`DcompOverlay=1`、`PanelOverPicture=1`。**不要把这个配置的 `NRCadence` 改成 1。**
- **[剑星本地参数](configs/stellar-blade.ini)**：2.5.1 的 78% 实机验收快照。RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，4K，`Passes=3`、`NRCadence=3`、`NRScale1/2/3=0.74`、`NRPreset1/2/3=1`、`PrismX1=1`、`NRVectors=chain`、`PrismNRVecZero=0`、`ReuseGuardMaxDropped=0`、`FrameGen=4`、`FGX=2`、`FGMulti=2`。`FrameCap=115`、`Perf11=1`、`FGInstr=1`、`LatSplit=1` 为本地测试值，不是通用推荐。发布包默认 `mgpu.ini` 即采用此快照。
- **[异环本地参数](configs/yihuan.ini)**：保留该游戏的 NR 零向量路线，`MVecTap=0`、`MVecLearned=99`；`FGPairFlow=1` 是 FG 独立运动来源，不改变 NR 的每游戏向量选择。另附 `configs/yihuan_finish_grade.ini` 的 17 项自定义调色。

本地化参数已验证：三份配置关键开关与本机 `mgpu.ini` 一致；`silver-palace.ini` 新增的 `PrismCarry`、`NRCadence`、`PrismStability`、`PrismSteady`、`PrismBand`、`ReuseGuardMaxDropped` 键均存在于解析器且值在合法范围。以上快照只说明对应实机配置和运行验证条件，不承诺其他机器无闪烁、无拖影或相同帧率。

## 九、已知问题与使用边界

- `NRCadence=1` 在连续光流补帧下会累积误差并产生大面积波浪；发布默认必须使用 `NRCadence=3`（或回退到 2）。
- 2.5.1 修复的是**屏幕边缘**在完整帧与复用帧之间的周期闪烁；中心区域仍依赖 F5 Spread 异步复用，画面干净度实机验收为 **78%**，不是零闪烁或 100% 完美。若改用 Prism Carry／Lumenite 光流实验路径，仍是屏幕空间光流，无法恢复屏幕外几何。
- 不声称“所有场景零闪烁／零拖影”；DLSS FG 自身还可能产生果冻、遮挡或细小物体伪影。
- 运行中不要修改游戏分辨率、DLSS 模式或会重建交换链的选项；先退出再修改。
- 注入、窗口 hook 与第三方覆盖层可能触发反作弊；在线游戏账号风险由使用者承担。
- **鼠标操作 NR 画面（本版已修复）**：单显示器默认 `DcompOverlay=1` + `PanelOverPicture=1`，神经画面直接叠加在游戏自身窗口上，游戏原生接收鼠标和键盘，面板打开时也可用鼠标操作。仅在强制 `DcompOverlay=0` 的独立呈现窗口模式下，分屏/覆盖窗口可能无法用鼠标操作 NR 画面，需要手柄辅助操作（属于机制 bug，推荐玩支持手柄的游戏，或切回 `DcompOverlay=1`）。
- 尚无 GTA6／异环／多机型／长时间稳定性／端到端输入延迟验收；`GTA6` 为面向开发的首要目标之一，不是已完成实机认证的结论。

## 十、源码与构建

核心实现：

```text
src/prism_reuse.cpp        F5-detail + F5 Spread 异步复用、边缘同深度 Fill、历史覆盖度门控；含 Lumenite 光流与 Prism Carry 实验路径
src/prism_reuse.hpp        复用模块接口与配置
src/prism_bidi.cpp         双向两侧复用实验路径
src/fg_xess.cpp            GPU1 XeSS FG 2x 实验路径
src/gpu1_context.cpp       多遍神经链、跨卡输入、NR 节奏、最终输出与分段计时
src/prism_x1_multi.cpp     独立 PX1 实例与三遍包装
src/prism_x1.cpp           GuidedFit、当前帧重建、GuardEdit 与合成
src/prism_finish.cpp       Prism 调色、风格与角色守护
src/fg_gpu1.cpp            副卡 DLSS FG 2x／4x、调度和 Present 交接
src/fg_pair_flow.cpp       FG 颜色对独立运动估计（FGPairFlow）
src/poverlay.cpp           独立中文面板与叠加层
src/worker.cpp             神经开关与呈现线程交接
```

2.5.1 发布副本由当前源码经 CMake + Visual Studio 17 2022 Release 编译；`mgpu_bridge.addon64` SHA-256 为 `D7E34EDADBC582CDD0930C59060877B9F4FE789EC3AD2FF7CA4D698CA808C717`（含 overlay panel），实机日志正常加载 `engine=F5-detail`、`guard=0.000/OFF`、`motion=REAL`。构建工具、依赖获取和复现边界见[构建说明](BUILD.md)。源码包不附带 NVIDIA SDK 头文件；构建者需阅读官方许可后运行 `tools/fetch_ngx_headers.ps1` 获取固定版本。

## 十一、致谢与授权

- MGPU／Neural Coprocessor：Marcelo Guibout，MIT。
- Prism NR：ChefZC／ChefDavid0815，MIT。
- LumeniteFX Kernel：Afzaal（Kaidō），AGNYA License Rev 1.4（见 `licenses/LumeniteFX-AGNYA.txt`）。
- ReShade：Crosire 与贡献者，BSD 三条款。
- Dear ImGui、MinHook、DLSSNR-Cost-Scaler、JetBrains Mono：各自原许可。

项目主体与新增代码沿用 [MIT 许可](LICENSE)，不代表上述作者或厂商为本分支背书。公开分发本修改版前，请特别确认 LumeniteFX AGNYA 许可对公开分发修改版的要求。

## 发布文件

- `MGPU-Prism-2.5.1-Runtime.zip`：2.5.1 插件、当前《剑星》78% 快照配置、深度 tap、中文安装说明与许可。
- `MGPU-Prism-2.5.1-Source.zip`：可审阅源码、构建脚本、测试、本地参数与文档。
- `SHA256SUMS.txt`：附件完整性校验。