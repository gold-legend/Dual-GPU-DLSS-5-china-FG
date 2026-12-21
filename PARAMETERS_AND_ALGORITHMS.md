# MGPU Prism 2.5（NR杀手）当前运行版本：算法与参数清单

> 本文件对应 2026-12-21 在《白银之城》实机确认“脏影子没有了”的 Prism 2.5 运行版本，用于替代 GitHub `Dual-GPU-DLSS-5-china-FG` 的 v2.5.0 发布内容；发布名、标签与 GitHub 风格保持不变。

## 一、版本与校验标识

| 项目 | 值 |
|---|---|
| 发布名 | MGPU Prism 2.5（NR杀手） |
| 运行模式 | `NRCadence=3`：1 帧完整 NR + 2 帧 Prism Carry 光流复用 |
| 复用引擎 | `PRISM-CARRY` / `motion=FLOW`（GPU1 自算光流） |
| 运行插件 DLL | `nvngx.dll_mgpu_bridge.addon64`，SHA-256 `D1EC01A6F4BC5D22CADB58F158B1A4E1D0B7FF35921048811BEDEB1DE87C4B57` |
| 核心源码 `src/prism_reuse.cpp` | SHA-256 `27DE9BD8FCFE1B2F79C698CACF79EB743CFBA84CEEADE0F55882085899E715C5` |
| 接口 `src/prism_reuse.hpp` | SHA-256 `6C1A47AA2A28E673B0EF5AC5C4E551A51DEB1800DB85DF5A85DF0465275F313E` |
| 启动配置 `src/gpu1_context.cpp` | SHA-256 `119A0664C5AAB98047AC0C57CC178C5CE94B494DAF962FF9A5BEE52BE5E194D2` |
| 《白银之城》运行配置快照 | `configs/silver-palace.ini`，SHA-256 `DC360F56BDA7352032B07DA4C42CA29DD17977393C61D2BD409E8AB71288D77F` |
| 默认运行包配置 | `mgpu.ini`（同活动键值，重写清晰头注释），SHA-256 `661C4D47C560AA4976BC9AF34911678BE661EF8ED8FD6691BCA1B1CCCDC0F4D8` |

实机环境：Windows 11，RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12，《白银之城》。

当前运行日志确认：

```text
[MGPU][NRREUSE] ARMED 3840x2160 fmt=24: engine=PRISM-CARRY(log2 edit + landed + warp + fill + F5 spread + flow-conf + band-split + colour-conf + despeckle + variance-clip) cadence=3 depth_tol=0.051 steady=0.50 guard=0.000; uniform spread across cadence (F5 Spread), flow-confidence gated.
[MGPU][NRREUSE] prism carry params: stability=0.30 steady=0.50 band=0.060 target=0.70 per-frame spread=0.331 flow=full-res.
[MGPU][NRREUSE][LIVE] engine=PRISM captures=6914 composes=13020 cadence=3 since=1 mode=1 blend=0.70 motion=FLOW stability=0.30 steady=0.50 band=0.060.
```

> 说明：`ARMED` 行中的引擎标记沿用源码现有日志字符串，当前源码还包含 `launchTrust = saturate(flowTrust * colorTrust)` 对完整 NR 帧历史混合的门控；源码与构建产物以本节 SHA-256 为准。

## 二、当前实际运行的算法

### 1. GPU1 Lumenite 光流（`src/prism_reuse.cpp`，7 段 compute）

当前发布版已将光流从旧 `/4` 网格升级为**全分辨率输出**，日志标记 `flow=full-res`。

1. **亮度金字塔**
   - `/8` 亮度：从当前游戏颜色取 4×4 采样点平均后转 Rec.709 亮度（0.2126/0.7152/0.0722）。
   - `/16 → /32 → /64 → /128`：逐级 2×2 box 降采样；历史帧使用上一帧已生成的亮度层。

2. **粗层 `/128` 搜索（宽范围多尺度）**
   - 种子：零向量与上一帧光流（折算到 `/128` 后限制在 ±512 cell）二选一，先各算一次代价。
   - 代价函数：9 点零均值 SAD（ZMSAD，采样点 `(0,±1,±3)` 与 `(±1,±3,0)`），并乘深度惩罚 `1 + 3 × (1 − DepthW)`；深度差越大代价最高放大 4 倍。
   - 宽范围候选：从种子出发按 8 方向、步长 `8 → 4 → 2 → 1` 多尺度搜索，覆盖约 ±15 个 `/128` cell（4K 下约 ±1920 px），再做 ±3 cell 局部搜索；相比旧版仅 ±3 cell（约 ±384 px），快速相机运动不再超出候选范围而拖住复用画面。

3. **逐级重建 `/64 → /32 → /16 → /8`**
   - 每级先做 10 候选锦标赛：粗层 `3×3` 邻域 8 个候选 + 粗层中心 + 上一帧同分辨率光流；代价为 ZMSAD × 深度惩罚。
   - 再做 6×6 高斯窗 Lucas-Kanade 亚像素细化：σ=2、2 次迭代，带 0.02 Tikhonov 先验权重，并用结构张量特征值把弱纹理解拉向种子，避免孔径问题漂移。
   - 每级后接 3×3 双边中值：只统计当前亮度差 ≤0.05 的邻域，至少 3 个有效值才取中值，否则保留原向量，砍掉光流尖刺。

4. **置信度 `/8`**
   - 5 点对齐 patch：以亚像素光流终点为中心，同时比较当前与上一帧的 patch 方差相似度和 patch SAD 残差；`residConf = saturate(1 − sad / (0.75 × contrast + 0.02))`，低对比错误匹配直接被压低。
   - 空间一致性：与上下左右 4 邻域光流均值比较，阈值 `0.5 × |mv| + 1 px`。
   - 运动长度衰减：`magPx > 1` 时乘 `1 / (0.05 × magPx + 1)`。
   - **快速下降 / 慢速恢复时间滤波**：当前置信度低于历史置信度时 `alpha=1.0`（错误匹配当帧失去信任）；恢复时 `alpha=0.1`（信任缓慢回升）。

5. **两遍 à-trous 平滑 `/8`**
   - 先 dilation=1，再 dilation=2。
   - 邻域权重：`置信度³ × 亮度相似(1 − 10×|Δluma|) × 门控`；有深度时门控为相对深度差 `< depth_tol` 则 1 否则 0，无深度时退化为光流相似度门控；不跨物体边缘扩散。

6. **全分辨率输出**
   - 最终将 `/8 → 全分辨率` 双线性上采样，写入全分辨率 `gMotion` 给 Prism Carry 读取；不再把 `/4` 网格最近/双线性放大后送进复用，移除 4 px 子像素吸附。
   - 置信度仍存 `/8`，`FlowConfAt` 在完整分辨率以双线性采样读取。

7. **运动开关（当前《白银之城》走光流）**
   - `PrismRealMV=0`：每个复用帧与完整 NR 帧开头运行 `flow_update()`；引擎 MV 仍交给 DLSS FG，不参与 Prism 复用追踪。

### 2. Prism Carry v2 两段式复用

- **编辑量定义**：`E = clamp(log2(max(neural,1/512) / max(base,1/512)), -3, 3)`；若原画面过暗而神经输出低于原亮度 5%（`by > 8/512 && ny < 0.05×by`），将编辑量置零保护。
- **发射帧（mode 0，完整 NR 帧）**
  1. 沿上一帧 carry 显示旧状态；新 landed edit 先不硬切。
  2. **3×3 despeckle**：新 edit 的亮度被夹到 8 邻域亮度的 `[lmin−0.1, lmax+0.1]`。
  3. **方差裁剪**：把旧 carry 的 edit 夹到当前邻域 RGB 编辑量范围 `[nlo−0.1, nhi+0.1]`，避免旧细节覆盖新画面。
  4. **窄带 Steady**：用上一帧 carry 沿当前运动方向双线性取样，按 `band = PrismBand + 0.15×|Luma(ne)|` 限幅，权重 `PrismSteady × flowTrust × colorTrust`；只压同表面亮度抖动，不做整段历史覆盖。
  5. 保存新 landed edit 与深度；本帧显示混合使用 **`launchTrust = saturate(flowTrust × colorTrust)`**：
     `launchFresh = gHistory==0 ? 1.0 : lerp(1.0, alpha, launchTrust)`；
     `e = reached ? lerp(e, ne, launchFresh) : ne`。光流和颜色都可信时才按 F5 分摊比例显示，错误匹配时更多采用新 edit，避免移动边缘残留颗粒鬼影。
- **落地帧（mode 1）**
  - 进行中的 warp 转为 landed warp；通过 `warpL` 采样 landed edit，并用深度检查拒绝遮挡错误。
  - 采样失败时按屏幕空间同深度环形回退：半径 2/4/8/16/32 px，8 方向，深度容差 `2×depth_tol×|curD|`，最后兜底取同像素 landed edit，保证 cadence 2/3 帧不会掉回原生画面。
- **后续复用帧（mode 2）**
  - 沿上一帧 carry 与 warp/warpL 双线性追踪；深度必须匹配。
  - **颜色指纹**：上一帧 log 亮度必须落在当前帧 3×3 log 亮度范围附近；范围内 0.25 stop 内满信任，偏出 0.5 stop 信任降为 0。`colorTrust` 为有效样本颜色信任加权平均。
  - 若 warp 不可达或深度不匹配，用上一帧 carry 的同深度 2/4/8/16/32 px 环形邻域填充并继承对应 warp。
- **频带分离与低频保护**
  - `n` 为经 warp 采样的 landed edit；`low = LowLandedEdit(p, n)` 在当前屏幕坐标取 3×3、间隔 2 px、同深度的 landed edit 采样并与 `n` 平均；`high = n − low`。
  - 最终 `e = reached ? low + high × (alpha × flowTrust × colorTrust) : low`：低频光照带在已落地时直接保留，高频细节带受置信度门控。
  - `LowLandedEdit` 必须保持在**屏幕坐标**；此前改为 warp 坐标邻域采样会把略偏的地面低频暗部拖成“脏影子”，本版已回退并验证脏影子消失。
- **F5 分摊与置信度联动**
  - 目标每周期收敛到新 edit 的 `target = 1 − PrismStability = 0.70`；每帧分摊 `gBlend = 1 − (1 − target)^(1/frames)`；`NRCadence=3` 时 `frames=3`，实际 `spread_alpha=0.331`（cadence 2 时为 0.452）。
  - `flowTrust = smoothstep(0.05, 0.45, flowConf)`；当前帧混合比例 `alpha = lerp(saturate(gBlend + 0.30), saturate(gBlend), flowTrust)`：高置信度按 0.331 分摊，低置信度最高提高到 0.631，让错误光流更快退出而不是拖尾。
- **输出合成**：`base × exp2(clamp(e, -3, 3))`，线性光合成后重新编码输出；复用帧不回写 NGX 历史。

### 3. `PrismRealMV` 引擎 MV 分支（源码保留，本配置关闭）

- `src/gpu1_context.cpp` 读取 `PrismRealMV` 并传给 `configure_prism`。
- `PrismRealMV=1` 且游戏提供了可用 `motion` 纹理时，Prism 跳过 `flow_update()`，直接使用引擎 MV（`msx/msy` 缩放）；此时没有光流置信度纹理，`FlowConfAt` 返回 1.0。
- **《剑星》**：日志中只有一个 `3840×2160 R16G16_FLOAT` 候选，`PrismRealMV=1` 时 `motion=REAL`，实测鬼影减轻。
- **《白银之城》**：日志存在 11 个同为 `1920×1080` 的 MVEC 候选且 transport source 指针会变化，`MVec=3` 不能稳定选中真实 MV；开启 `PrismRealMV=1` 会导致静止与运动闪烁，因此本发布配置强制 `PrismRealMV=0`，走已验证的 GPU1 光流路径。

### 4. 当前启用的其他链路

- **DLSS FG**：`FrameGen=4`、`FGX=2`、`FGMulti=2`、`FGPairFlow=1`、`FGRealMV=1`，在 GPU1 输出 2x 帧生成；`Pace=1`、`Phase=75`。FG 使用独立颜色对运动估计与真实 MV，不改变 Prism 复用引擎选择。
- **呈现**：`Present=nr`、`PresentVsync=1`、`DcompOverlay=1`、`PanelOverPicture=1`；神经画面叠加在游戏窗口上，鼠标键盘由游戏原生接收。
- **神经路径**：`Neural=1`、`Passes=1`、`Intensity=2.05`、`Finish=1`、`FinishLook=5`；每遍网络分辨率 `NRScale=0.54`、`NRScale1=0.54`、`NRScale2=0.54`、`NRScale3=0.64`、`NRScaleCap=1.00`；实际只运行 1 遍，所以生效的是 `NRScale=0.54` / `NRScale1=0.54`。
- **关闭项**：`PrismWarp=0`、`PrismX1=0`、`PrismSync=0`、`XeSSFG=0`、`ReFrameFilter=0`、`ReuseSteady=0.0`、`ReuseGuardMaxDropped=0.0`、`FrameCap=0`、`Reflex=0`。
- **历史回退说明**：`NRCadence=1` 连续光流补帧没有新 NR 锚点，实测会累积误差并产生大面积波浪，发布默认固定 `NRCadence=3`；此前 warp 坐标低频采样导致地面脏影子，已回退为屏幕坐标 `LowLandedEdit`；此前《白银之城》启用 `PrismRealMV=1` 引发闪烁，已回退为 0。

## 三、当前 `mgpu.ini` 核心参数表

| 参数 | 当前值 | 说明 |
|---|---|---|
| `Depth` / `DepthInverted` | `1` / `1` | 启用深度传输，深度反转约定 |
| `MVec` | `3` | 引擎 MVEC 候选选择；只用于 FG 等路径，当前 Prism 复用不走引擎 MV |
| `MVecScaleX` / `MVecScaleY` | `1.0` / `1.0` | MV 缩放 |
| `MVecExtractOff` / `MVecTap` / `MVecLearned` | `1` / `0` / `99` | D3D12 MV 提取与自适应选择设置 |
| `CopyQueue` | `2` | 跨卡拷贝队列选择 |
| `Neural` / `Passes` | `1` / `1` | 神经处理开启，1 遍串行 NR |
| `NRScale` / `NRScale1` | `0.54` / `0.54` | 第 1 遍（实际生效）网络分辨率比例 |
| `NRScale2` / `NRScale3` | `0.54` / `0.64` | 第 2/3 遍预留值；`Passes=1` 时未生效 |
| `NRScaleCap` | `1.00` | 分辨率上限 |
| `NRPreset1` | `0` | 第 1 遍网络预设 |
| `NRCadence` | `3` | 1 帧完整 NR + 2 帧 Prism Carry 复用；不要改为 1 |
| `PrismCarry` | `1` | 启用 Prism Carry v2 与 GPU1 光流 |
| `PrismRealMV` | `0` | 关闭引擎 MV 复用分支；《白银之城》必须为 0 |
| `PrismStability` | `0.30` | 每周期目标收敛 70%，cadence 3 时每帧 spread_alpha=0.331 |
| `PrismSteady` | `0.50` | 完整 NR 帧窄带 Steady 权重 |
| `PrismBand` | `0.06` | Steady 基础窄带半宽（另加 `0.15×|Luma(ne)|`） |
| `PrismWarp` / `PrismX1` / `PrismSync` | `0` / `0` / `0` | 旧独立 warp/PX1 复用/同步路径关闭 |
| `ReuseSteady` / `ReuseGuardMaxDropped` | `0.0` / `0.0` | 旧复用门限关闭 |
| `TemporalStrength` / `TemporalMotionAdaptive` | `70` / `1` | 时域稳定设置 |
| `TemporalResidual` / `TemporalResidDelta` | `1` / `0.10` | 残差时域设置 |
| `FrameGen` / `FGX` / `FGMulti` | `4` / `2` / `2` | 副卡 DLSS FG 2x 输出组 |
| `FGPairFlow` / `FGRealMV` | `1` / `1` | FG 颜色对独立运动估计 + 使用真实游戏 MV |
| `FGPace` / `FGPhase` / `FGSkipCarry` | `1` / `75` / `1` | FG 节奏与相位 |
| `Intensity` / `Intensity1` / `Intensity2` / `Intensity3` | `2.05` | 强度值 |
| `Finish` / `FinishLook` / `FinishGuard` / `FinishAnime` | `1` / `5` / `1.00` / `1` | 最终 Finish 调色与角色保护 |
| `Style` / `Preset` / `Tuning` / `AutoMask` | `1.00` / `manual` / `1` / `1` | 风格与手动预设 |
| `DcompOverlay` / `PanelOverPicture` / `Present` / `PresentVsync` | `1` / `1` / `nr` / `1` | 叠加呈现、鼠标键盘原生输入、垂直同步 |
| `FrameCap` / `Reflex` / `XeSSFG` / `SLTags` | `0` / `0` / `0` / `0` | 不限帧、不启用 Reflex/XeSS FG/SL 标签 |
| `MvecFromEval` / `MVecBarrierSource` / `MVecSealValid` | `2` / `2` / `1` | MV 提取与同步设置 |

## 四、完整活动参数清单（直接来自当前运行配置）

当前运行 `mgpu.ini` 共有 122 个非注释活动键值，以下逐项列出；与 `configs/silver-palace.ini` 完全一致，默认 `assets/mgpu.ini` 仅替换了注释头，活动键值相同。

```ini
Depth=1
MVec=3
MVecSealValid=1
MVecHoldD3D12=0
MVecLateProbe=0
MVecLatchOffset=0
MVecExtractOff=1
MVecTap=0
MVecLearned=99
FrameGen=4
FGPairFlow=1
FGRealMV=1
FGX=2
FGMulti=2
FGMvScaleNow=1
FGMvUnit=1
FGSkipCarry=1
FGPace=1
FGSkipJump=0
MVecScaleX=1.0
MVecScaleY=1.0
MVecDX=0.0
MVecDY=0.0
DepthInverted=1
CopyQueue=2
NRScale=0.54
NRScaleCap=1.00
NRScale2=0.54
Calib=2
CalibRung=0
MvecFromEval=2
MVecBarrierSource=2
HistoryGate=1
JitterComp=0
RingWindow=1
Stride=0
Neural=1
Passes=1
Intensity=2.05
Intensity1=2.05
Intensity2=2.05
PrismSync=0
PrismSyncIntensity=1.00
PrismSyncGuard=1.00
PrismSyncFilter=1
NRCadence=3
PrismX1=0
PrismX1Intensity=2.15
PrismX1Guard=1.00
PrismX1DetailKeep=0.85
XeSSFG=0
XeSSMultiplier=2
TemporalStrength=70
TemporalMotionAdaptive=1
TemporalResidual=1
TemporalResidDelta=0.10
PresentQueue=0
Finish=1
FinishLook=5
FinishGuard=1.00
PassReset=0
Tuning=1
ToneStrength=1.0
StructureStrength=1.0
SkinStrength=0.30
Style=1.00
AutoMask=1
Subrect=100
CostCurve=0
SRUpscale=0
SRSnippet=1
SRPreset=0
SRQuality=2
SRScale=0
SRMvLowRes=2
Reflex=0
ReflexSleep=0
ReflexLatency=0
Auto=0
AutoTargetFps=60
AutoArm=1
DcompOverlay=1
Frames=0
CloseGameWithBridge=1
Present=nr
PresentVsync=1
Window=FIT
Monitor=auto
NoActivate=2
SwapGuard=0
DepthCompare=0
Profile=0
DcompFit=auto
DcompSafeMode=3
NRFrameFilter=0
ResidualPass=2
ResidualScale=0.75
SLTags=0
SLTagsMvec=0
SLTagsCapture=0
MVecStepAside=0
MVecProbe=0
MVecProbeIndex=0
ArmCrashed=0
FinishAnime=1
Intensity3=2.05
Preset=manual
NRScale1=0.54
FGPhase=75
NRPreset1=0
FaceMaskStrength=0.50
PrismWarp=0
FrameCap=0
ReuseSteady=0.0
NRScale3=0.64
ReuseGuardMaxDropped=0.0
PrismCarry=1
PrismRealMV=0
PrismStability=0.30
PrismSteady=0.50
PrismBand=0.06
PanelOverPicture=1
```

## 五、已知边界

- 光流是屏幕空间估计，看不到屏幕外几何；遮挡背后与新露出区域只能依赖同深度填充与 1–2 帧后的新 NR 锚点恢复。
- 《白银之城》上 `PrismRealMV=1` 会因同尺寸 MVEC 候选歧义导致闪烁；该分支只为《剑星》等 MV 候选稳定的游戏保留。
- **已知画面问题**：快速相机运动时建筑立面仍会出现大面积拖影，本版未修复；尝试把低频带改为 warp 邻域采样会进一步加重，已回退。
- 不承诺所有游戏／显卡零闪烁、零拖影或固定帧率提升；当前验收记录来自《白银之城》单机 4K D3D12 环境。
- `NRCadence=1` 不在发布路径中；不要用连续光流补帧替代完整 NR 锚点。
- 项目不分发 NVIDIA DLL、模型或 SDK 头文件；使用者需自备 `nvngx_dlssnr.dll` 与 `nvngx_dlssg.dll`。