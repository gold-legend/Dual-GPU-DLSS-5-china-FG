# MGPU Prism 2.5（NR杀手）架构说明

## 一、处理顺序

2.5 的主路径如下：

```text
主卡 GPU0：游戏渲染／游戏自身 DLSS 超分
  ↓ 按游戏帧序号绑定颜色、深度与运动向量
  ↓ 跨适配器共享堆、copy queue 与 fence，神经结果不回传游戏卡
副卡 GPU1：DLSS NR 完整求值（每 NRCadence 帧，默认每 3 帧一次）
  ↓ 同时执行 Lumenite 光流金字塔（/128 → /64 → /32 → /16 → /8 → /4）
副卡 GPU1：Prism PX1／Finish 编辑量拟合与当前原生帧重建
  ↓ 发射帧保存 landed edit；落地帧按 Blend=0.70 与旧 carry 混合
副卡 GPU1：Prism Carry 复用帧沿光流与深度校验追踪 landed edit
  ↓ 同深度邻域填充新露出区域；Steady=0.50、Band=±0.06 压偏差
副卡 GPU1：DLSS FG 2x／4x → Present → 显示器
```

游戏自身的 DLSS 超分属于主卡渲染阶段；MGPU 的 DLSS NR 是之后的另一条神经处理链。Prism 2.5 在副卡神经阶段工作，DLSS FG 位于最终神经颜色之后。

**遍数、NR 更新率和 FG 倍率是三个不同概念。** `Passes` 表示串行 NGX 求值遍数；`NRCadence=3` 表示 1 次完整 NR 加 2 次 Prism 光流复用；DLSS FG 倍率表示输出帧生成数量，不表示神经求值率变为四倍。

## 二、跨卡同帧绑定

游戏帧先记录 seal，再把颜色、深度和运动向量放入同一传输槽。fence 与序号描述的是这一槽真正携带的输入，而不是“当前最新帧大概是哪一帧”。预取路径同样按同一游戏帧序号获取输入快照，输入缺失、过期或不匹配时必须回退。

主要实现：`src/gpu1_context.cpp`、`src/gpu0_stage.cpp`、`src/native_input.cpp`。

## 三、三遍串行与独立历史

每遍创建自己的 DLSS NR feature 与历史，不把上一遍的历史句柄当作下一遍的当前输入。第 N 遍消费第 N−1 遍的重建结果；最终颜色进入 FG／Present 链。`Passes=1/2/3` 在面板与配置中独立选择。

主要实现：`src/gpu1_context.cpp`、`src/prism_x1_multi.cpp`。

## 四、PX1：搬运编辑量，不是放大小图

PX1 在每一遍的求值帧上执行三个阶段。

### 1. 线性光降采样

把显示编码颜色转换到线性光，降采样并编码后交给低分辨率神经求值。每遍可由 `NRScale1／2／3` 指定工作尺寸。

### 2. GuidedFit 拟合神经编辑量

设原始颜色为 `P`，神经输出为 `N`，计算对数亮度编辑量：

```text
E = log2(max(N, 1/512) / max(P, 1/512))
```

在低分辨率窗口内，以代理画面的对数亮度 `I` 拟合：

```text
E ≈ A × (I − Iref) + B
Iref = −2.5
```

A、B 按 RGB 三通道保存。拟合用于描述神经编辑如何随亮度变化，而不是保存一张待拉伸的神经小图。

### 3. 当前原生颜色重建

在当前原生像素位置采样 A、B，计算编辑量并合成：

```text
输出 = 编码(当前线性颜色 × 2^E)
```

编辑量为零时保留原像素，形成恒等路径。角色守护与肤色／高饱和保护用于减少不必要编辑，不等于 NVIDIA 自动人脸遮罩。

## 五、NR 复用与 Prism 2.5 光流

### 1. NRCadence 节奏

- `NRCadence=3`：每 3 帧执行 1 次完整 NR，其余 2 帧为复用帧；复用帧不调用 NGX，只把上次编辑场沿运动场映射到当前原生颜色。
- `NRCadence=2`：每 2 帧执行 1 次完整 NR 和 1 次复用。
- `NRCadence=1` 与已移除的 `adaptive_cad1` 不在发布路径中：连续光流-only 帧没有新 NR 锚点，实测会累积误差出现大面积波浪状扭曲。

### 2. GPU1 Lumenite 光流（`src/prism_reuse.cpp`）

在复用帧与完整 NR 帧开头调用 `flow_update()`，用 GPU1 compute 执行 7 段：

1. 亮度金字塔：`/8` 直接取亮度，box 降采样到 `/16 /32 /64 /128`。
2. 粗层 `/128`：上一帧光流与零向量二选一，`7×7` 窗口，9 点零均值 SAD（ZMSAD）+ 深度惩罚（深度不一致最高乘 4）。
3. 逐级放大 `/64→/8`：`3×3` 粗层邻域 + 上一帧光流共 10 候选锦标赛；6×6 高斯窗 Lucas-Kanade 2 次迭代；3×3 双边中值（亮度门限 0.05）。
4. 置信度 `/8`：pattern 方差相似度、4 邻域空间一致性、运动长度惩罚，接非对称时间 EMA。
5. 两遍 à-trous 平滑 `/8`：`置信度^3 × 亮度相似 × 深度门控`，dilation 1 后 2。
6. 双线性上采样 `/8 → /4`，作为 `gMotion` 输出给 Prism。

光流仅用于 Prism 复用 warp，不替代游戏 MV 给 DLSS FG；复用帧的合成结果不回写 NGX 历史。

### 3. Prism Carry v2 两段式时序

- **发射帧（完整 NR 帧）**：先沿上一帧 carry 显示旧 landed edit；新 NR 结果只算成新的 `log2(neural/base)` 并保存为 landed edit，不在本帧直接显示。
- **落地帧（下一复用帧）**：发射帧的进行中 warp 转为 landed warp，通过深度校验采样新的 landed edit，按 `Blend=0.70` 与旧 carry 混合后显示。
- **后续复用帧**：沿 carry + landed warp 追踪，避免逐帧二次重采样；深度不连续的新露出区域用 2／4／8／16／32 px 同深度邻域填充。
- **稳定约束**：完整帧 `Steady=0.50`、`PrismBand=±0.06` 档窄带限制只压偏差；`PrismStability=0.30` 控制 carry 扩散强度；`ReuseGuardMaxDropped=0.0` 关闭额外丢弃门限。

此前版本的“新 NR 结果当帧直接显示、下帧复用旧 carry”会在两者噪声／亮度不一致时产生整屏硬切闪烁；两段式落地让新编辑先成为待落地场，下一帧再以混合方式接管，从而消除该闪烁源。

### 4. 2.5.1 活动路径：屏幕边缘 Fill 与覆盖度门控

2.5.1 的《剑星》验收路径为 F5-detail + F5 Spread（游戏真实 MV），日志 `engine=F5-detail`、`motion=REAL`。关键实现位于 `src/prism_reuse.cpp` 的 `WarpEdit()` 与 `main()`：

- 复用帧按 `q = uv + MotionUv(uv)` 回取上一帧；`q` 越过 `[0,1]` 时不再返回 `trust=0`，而是进入同深度 F5 Fill，从画面内侧同表面邻居取回残差；
- 完整帧和复用帧都使用历史覆盖度 `cov = ps.trust` 缩放显示 edit：`cov≈0` 两侧都只显示 base，部分覆盖等比例缩放，中心 `cov≈1` 保持 F5 Spread 异步节奏；
- `ReuseGuardMaxDropped=0` 关闭 MotionGuard 强制接管，保持每 2／3 帧持续复用。

这修复的是屏幕边缘在完整帧与复用帧之间的幅度交替；中心异步复用和游戏真实向量路径不变。Prism Carry v2／Lumenite 光流仍作为可选实验路径保留。

## 六、DLSS FG 2x／4x 与 FGPairFlow

DLSSG 在副卡上运行，输入为：

- 神经链的最终颜色；
- 已复制到 GPU1 本地的运动向量与深度；
- 当前可用的相机参数或估算参数；
- 正确资源状态、历史与帧常量。

2x 每组生成一张中间帧；4x 在 `1/3、2/3、3/3` 时间位置生成三张不同输出，然后呈现真实帧。4x 不是重复 Present 同一张图来凑计数。

`FGPairFlow=1`（2.4 起缺省）让 FG 从相邻两张最终颜色对独立估计运动，不改变 NR 的每游戏向量路线；`FGPairFlow=0` 可回退旧 FG 输入。`FGRealMV=1` 在《白银之城》快照中启用，把真实游戏 MV 交给 FG。

缺少有效输入时路径会回退到真实颜色，日志中的 `invalid-input`、`dropped`、`busy` 和 `errors` 需要一起检查。

主要实现：`src/fg_gpu1.cpp`、`src/fg_pace.hpp`、`src/fg_instr.cpp`、`src/fg_pair_flow.cpp`。

## 七、神经开关与 Present 交接

神经开启时，主 worker 把最终颜色交给 FG 路径；FG pacing 线程拥有这一组的呈现。关闭神经时不能只让主 worker 立即直接 Present，否则两个线程可能同时操作共享 Present allocator、fence 与交换链。

交接顺序为：

1. 主 worker 读取当前神经开关；
2. 调用 `fg::sync_neural(false)`；
3. FG 停止接收新组，完成已接受组并 join pacing 线程；
4. 交接完成后，主 worker 才可走直接 Present；
5. 重新开启时，仅在 FG 无故障的情况下重建调度状态。

## 八、实验路径

- **双向两侧复用**（`src/prism_bidi.cpp`）：移植 DLSSNR-AMD 默认调度，两个相邻 NR 锚点共同重建中间帧，`delay=false` 非拆分双向；当前默认关闭。
- **GPU1 XeSS FG 2x**（`src/fg_xess.cpp`）：包装 Prism 的 HWND 交换链，将 NV MVs／深度下采样为 GPU1 本地代理纹理，由 XeSS-FG 在副卡生成 2x 输出；需要 XeSS SDK 运行库，默认关闭。

## 九、四种帧率必须分开

| 指标 | 意义 | 不能证明什么 |
|---|---|---|
| 游戏生产 FPS | 主卡向链路提供游戏帧的速度 | 不等于神经求值或显示 FPS |
| 神经更新 FPS | 实际神经输出组的速度 | 不等于每遍单独成本或 FG 输出 FPS |
| Present FPS | 向交换链提交真实帧与生成帧的频率 | 不等于全部帧实际上屏 |
| 真实显示 FPS | 显示事件确认的屏幕帧变化频率 | 不证明输入延迟或帧间隔均匀 |

`generated` 证明生成器产出，`presented-gen` 证明提交成功；真实显示需要 PresentMon 的显示事件或等效证据。桥接器内部 `DXGI_FRAME_STATISTICS` 可辅助判断，但不能代替独立开／关对照。