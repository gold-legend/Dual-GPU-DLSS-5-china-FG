# 更新记录

## 2.5.1 — 2026-12-21

### 修改思路：屏幕四周闪烁修复

- 通过《剑星》实机日志与 `WarpEdit()` 源码定位：异步复用帧的 `q = uv + MotionUv(uv)` 在屏幕边缘越出 `[0,1]` 时旧代码直接返回 `trust=0`，复用帧只剩 base；完整帧仍显示满 NR edit，导致四周在“满 NR／仅 base”之间周期交替。
- 屏幕外的 `q` 不再提前返回，改为进入同深度 F5 Fill，从画面内侧同表面取回历史残差。
- 完整 NR 帧与复用帧统一使用历史覆盖度 `cov = ps.trust` 缩放显示 edit：`cov≈0` 两侧显示 base，`cov` 部分有效同比例缩放，中心 `cov≈1` 保持 F5 Spread 异步节奏；不退回每 1 帧。
- `ReuseGuardMaxDropped=0` 关闭 MotionGuard 锁存，恢复持续异步复用。
- 更新《剑星》本地配置快照为 78% 验收配置：`Passes=3`、`NRCadence=3`、`NRScale1/2/3=0.74`、`PrismX1=1`、`ReuseGuardMaxDropped=0`。

### 实测

- 《剑星》4K，3070 Ti + 5060 Ti，D3D12，`engine=F5-detail`、`motion=REAL`、`guard=0.000/OFF`；四周闪烁消失，用户实机画面干净度达到 **78%**（2.5 约 70%）。
- DLL：`D7E34EDADBC582CDD0930C59060877B9F4FE789EC3AD2FF7CA4D698CA808C717`。

## 2.5（NR杀手）— 2026-12-21

### 修改思路

- 将 LumeniteFX Kernel 的 Flow 管线移植为 GPU1 的 7 个 D3D12 compute 着色器：亮度金字塔、ZMSAD 粗搜索、Lucas-Kanade 亚像素细化、双边中值、置信度、两遍 à-trous 平滑与 `/4` 输出。
- 引入 Prism Carry v2 两段式复用：完整 NR 发射帧保存 landed edit，下一复用帧按 `Blend=0.70` 落地混合，后续帧沿 carry + landed warp 追踪，同深度邻域填充新露出区域。
- 稳定节奏固定为 `NRCadence=3`（1 完整 NR + 2 光流复用）；验证 `NRCadence=1` 连续光流补帧会累积误差产生大波浪，自适应 cadence1 分支已移除。
- 保留副卡 DLSS FG 2x／4x、FGPairFlow、三遍串行与每遍独立网络／分辨率控制。
- 面板与叠加层标题更名为 `MGPU Prism 2.5（NR杀手）`。
- 新增《白银之城》本地参数快照 `configs/silver-palace.ini`；核对剑星／异环／白银之城三份本地配置的关键键。
- 新增实验路径源码：双向两侧复用 `src/prism_bidi.cpp`、GPU1 XeSS FG 2x `src/fg_xess.cpp`，默认关闭。
- 新增 LumeniteFX AGNYA 许可原文 `licenses/LumeniteFX-AGNYA.txt`。
- 鼠标输入修复：白银之城本地配置和默认 `mgpu.ini` 启用 `DcompOverlay=1` + `PanelOverPicture=1`，神经画面叠加在游戏窗口上，鼠标／键盘由游戏原生接收；同步修正 `DcompOverlay=0` 独立窗口模式的 click-through/NOACTIVATE 焦点处理。

### 实测与限制

- 白银之城（3070 Ti + 5060 Ti，4K，D3D12）：`engine=PRISM cadence=3 motion=FLOW`，`captures=5523 composes=10800`，约 1:1.96。
- DLSS FG 2x：`handoffs=16680 generated=16679 presented-gen=16676 presented-real=16677 dropped=2 errors=0 invalid-input=0`。
- 用户实机观感：大波浪消失，画面达到目标观感约 70%；剩余差距在遮挡边缘、新露出区域与 `/4` 光流细节。
- 光流是屏幕空间估计，不能恢复屏幕外几何；尚无 GTA6／异环实机验收、PresentMon 独立显示对照或多机型长时间记录。
- 本版为实验性预发布，不保证所有游戏／显卡零闪烁、零拖影或固定帧率提升。

## 2.2 — 2026-11-19

### 修改思路

- 从实机验证过的二进制逐字节恢复 1.1.0 PX1 着色器源码，替换 2.1 掏空版本；时域限幅器经对照实验证明是拖影来源，保持关闭。
- 移除 MVecSource=3 零场，DLSS-NR 绑定游戏 NGX 真实运动向量（链式补齐 + 帧号对齐），帧生成共用同一向量链。
- 修复 FGInstr 采样链路（Present 成功后喂帧统计），帧生成 4x 经显示侧实测：1200 次上屏零丢失，错误 0。
- 面板新增"显示 fps（含帧生成）"：pacing 线程 64 帧滚动窗口实测上屏帧数。
- DLSS-NR 升级 310.9.16，面板 P1/P2/P3 各自 Light/Full 网络实时切换（NRPreset1/2/3）。
- 面板 P1/P2/P3 每遍独立分辨率滑条 30–100%（NRScale1/2/3）实时生效。
- 帧生成面板开关改"关/4x"，默认 FGMulti=4。
- 面板更名 MGPU Prism 2.2。

### 实测与限制

- 剑星开发机（3070 Ti + 5060 Ti，4K，三遍 30/30/41，FG 4x）：静止运动均无闪烁无拖影（用户判决）；真实神经帧 ~28.8 fps → 显示 ~105 fps（3.6x 有效）；每游戏帧均进入帧生成组。
- 帧间距标准差 2.82 ms：4x 间隔与 165 Hz vblank 不成整数比，DWM 吸附产生 1–2 vblank 散布，非丢帧。
- 大小网络选择需要 nvngx_dlssnr.dll ≥ 310.9.16。
- 本版仍是实验性预发布；其他游戏与显卡组合的闪烁/拖影特性需各自验证。

## 2.1 — 2026-11-18

### 修改思路

- 增加每遍 input＋Down、NGX、Fit＋Compose 的只读副卡 GPU 分段计时，先定位再优化。
- 当前 PX1 路径不读取 `gHistory`，移除每遍无消费者的 `CS_Capture` 调度、描述符写入和资源状态转换；旧路径代码保留。
- `SkinMask` 每像素只计算一次，复用于两次 GuardEdit 和肤色分支，颜色数学不变。
- 网络分辨率面板读取第一遍实际比例，修正全部 30% 时仍显示旧全局值的问题。
- 保留三遍串行、第三遍最终输出、每遍自定义控制、角色守护和 DLSS FG 2x／4x；发布默认配置不变。

### 实测与限制

- 三遍 Fit＋Compose 合计由 3.992 ms 降至 3.807 ms，减少约 0.185 ms（4.6%）；三遍主体合计由 16.660 ms 降至 16.273 ms。
- 两轮分别为 600 帧和累计 1200 帧，不是严格同场景同帧 A/B，不能据此承诺固定 FPS 提升。
- 2.1 Release 构建成功，CTest 10／10 通过；三遍＋4x 路径未见着色器、PSO 或 NGX EvaluateFeature 错误。
- 优化后的实机画质仍待用户复验；本版不是闪烁／拖影修复版本。
- PresentMon 独立真实上屏、自定义分辨率上调和神经开关实机交接仍未完成验收。

## 2.0 — 2026-11-18

### 新增与变更

- 基线更新到 MGPU／Neural Coprocessor 0.6.0。
- 主帧生成路径由 1.0 的 AMD Optical Flow／XeSS FG 改为副卡 NVIDIA DLSS FG。
- 面板开放 DLSS FG 关闭、2x 与 4x；4x 使用三张不同时间位置的生成帧。
- 三遍串行神经处理，第三遍输出作为最终颜色；各遍具有独立历史与控制。
- 保留 Prism 独立中文面板、PX1 当前帧重建、调色、风格与角色守护。
- 加入 PX1 运动残余约束，针对运动闪烁而非牺牲静止清晰度。
- 加入跨卡预取的同帧颜色／深度／运动向量绑定。
- 加入神经开关与 FG pacing 的呈现线程交接。
- 发布默认不启用 FrameCap。

### 验证与限制

- Release 构建成功，CTest 10／10 通过。
- 4x 日志与 DXGI 显示统计持续运行；PresentMon 因 ETW 事件丢失尚未得到独立有效 CSV。
- 运动闪烁减轻但未完全消除；自定义分辨率上调仍待修复。
- 神经开关交接尚待完整实机复验。
- 本版为实验性预发布，不承诺所有游戏零闪烁、零拖影或精确四倍。

### 发布约束

- 不分发 NVIDIA DLL、模型、SDK 头文件或 ReShade 安装器。
- 不把生成或 Present 计数误写成已经独立验证的真实显示 FPS。
- 旧版 1.0 源码与文档保留在 `v1.0.0` 标签。

## 1.0 — 2026-10-31

### 新增

- 固定 1.5 帧神经节奏：三帧两次求值，不按复杂场景自动回退。
- PX1 低分辨率网络、GuidedFit 编辑量拟合和当前原生帧重建。
- Carry 保持帧编辑场对齐、去遮挡填充与失效处理。
- 同尺寸时域稳定、运动自适应历史权重、全分辨率 AMD Optical Flow。
- 位于神经处理之后的 XeSS FG，1.0 面板开放 X2。
- 双卡中间帧、目标帧队列、独立中文面板、六页 66 项自定义调色。
- 全中文安装、算法、实测、构建和手动发布文档。

### 保留与适配

- 基于 MGPU 0.4 的双卡传输、DLSS NR、深度与运动信息链。
- Prism NR 1.5.1 的界面、调色和部分算法，以及 1.9.1 的编辑场对齐思路。
- 保留研发诊断和旧路径源码，但不在 1.0 面板开放每 2／4 帧或 X3／X4。

### 发布约束

- 不分发 NVIDIA DLL、模型或 ReShade 安装器。
- 不把单次显示输出 FPS 写成神经求值性能，不承诺所有场景精确翻倍或零拖影。
- 启用 XeSS 的完整重启复验、多游戏兼容、严格性能对照和端到端延迟仍待补充。