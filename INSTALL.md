# MGPU Prism 2.5（NR杀手）中文安装与排障指南

## 一、安装前

这是实验性 ReShade add-on，不是独立启动器，也不替代游戏自己的 DLSS 超分。2.5 的实机重点是 D3D12 双卡，不代表所有 D3D11／D3D12 游戏都已兼容。

1. 备份游戏目录内已有注入与配置。
2. 不要混装另一条神经处理路径，不要同时开启游戏自身帧生成。
3. 优先测试离线单机。在线游戏和反作弊系统可能禁止注入、hook 或第三方覆盖层。
4. 安装支持 add-on 的 64 位 ReShade，并选择游戏实际使用的图形 API。
5. 合法自备 `nvngx_dlssnr.dll`；需要 DLSS FG 时还需 `nvngx_dlssg.dll`。本发布不提供任何 NVIDIA DLL 或模型。

## 二、复制文件

找到游戏**实际 exe**所在目录，将运行包内容复制进去，再自行放入 NVIDIA 模块：

```text
<游戏目录>/
├─ nvngx.dll_mgpu_bridge.addon64
├─ mgpu.ini
├─ gpu1.ini
├─ ReShade2.ini
├─ panel_simple.txt
├─ mgpu/
│  ├─ nvngx_dlssnr.dll        用户自备
│  └─ nvngx_dlssg.dll         仅 DLSS FG 需要，用户自备
└─ reshade-shaders/
   └─ Shaders/
      └─ mgpu_depth_tap.fx
```

注意：

- `nvngx.dll_mgpu_bridge.addon64` 必须保留完整文件名。
- 不要把 `nvngx_dlssnr.dll` 或 `nvngx_dlssg.dll` 放在 exe 旁。游戏或 Streamline 可能提前加载它们，导致 NGX 绑定到错误的显卡。
- 运行包不包含 `dxgi.dll` 或 `d3d12.dll`；它们应由 ReShade 安装器生成，不要覆盖游戏自身文件。
- 游戏端 `ReShade.ini` 的 `EffectSearchPaths` 与 `TextureSearchPaths` 必须能找到 `mgpu_depth_tap.fx`。
- 随包 `ReShade2.ini` 是副卡运行时配置，保持 `PresetPath=.\gpu1.ini`；它不能替代游戏端的深度 tap 配置。
- `gpu1.ini` 是副卡运行时的独立预设，避免重复执行游戏端效果。

## 三、默认配置与 Prism 2.5 关键键

运行包默认 `mgpu.ini` 基于《白银之城》已验证快照，启用：

```ini
Depth=1
MVec=3
DepthInverted=1
Passes=1
NRScale=0.54
NRScale1=0.54
NRScale2=0.54
NRScale3=0.64
DcompOverlay=1
PanelOverPicture=1
NRCadence=3
PrismCarry=1
PrismRealMV=0
PrismStability=0.30
PrismSteady=0.50
PrismBand=0.06
FrameGen=4
FGX=2
FGMulti=2
FGPairFlow=1
FGRealMV=1
PrismWarp=0
PrismX1=0
PrismSync=0
ReuseSteady=0.0
ReuseGuardMaxDropped=0.0
FrameCap=0
```

- `NRCadence=3` 是稳定默认（1 帧完整 NR + 2 帧光流复用）；**不要改成 1**，连续光流-only 帧会累积误差产生大面积波浪。
- `PrismCarry=1` 启用 Prism Carry v2 两段式落地与 GPU1 全分辨率 Lumenite 光流；关闭后回退传统 F5 复用路径。
- `PrismRealMV=0` 是《白银之城》必须值：该游戏有 11 个同尺寸 MVEC 候选，开启引擎 MV 复用会误选并闪烁；《剑星》可在本地尝试 `PrismRealMV=1`。
- 当前运行配置共 122 个活动键值，逐项说明见 `PARAMETERS_AND_ALGORITHMS.md`；`configs/silver-palace.ini` 与运行中的 `mgpu.ini` 逐字节一致。
- `FrameGen=4` 需要 `mgpu\nvngx_dlssg.dll`。没有该模块或想先排障时设 `FrameGen=0` 并重启。
- 如需直接应用对应游戏配置，把 `configs/` 下目标文件复制为 exe 旁 `mgpu.ini`：
  - `configs/silver-palace.ini`：《白银之城》2.5 验收快照
  - `configs/stellar-blade.ini`：《剑星》本地对照
  - `configs/yihuan.ini`：《异环》本地对照

**修改 `FrameGen`、`FGMulti`、`FGX` 或 NR 网络后必须完整退出并重启游戏。** 面板写入配置不代表运行中的 NGX／DLSSG 代理已经重建。

## 四、启动与面板

1. 完整退出游戏及其他大型 GPU 负载。
2. 启动游戏，等待神经画面出现；首次建立资源和编译着色器可能较慢。
3. **DcompOverlay=1 输入说明**：单显示器默认使用 `DcompOverlay=1` + `PanelOverPicture=1`，神经画面叠加在游戏自身窗口，游戏原生接收鼠标和键盘，面板可用鼠标操作。若强制改成 `DcompOverlay=0` 的独立窗口模式，鼠标可能无法操作 NR 画面，此时需要手柄辅助操作（属于机制 bug，推荐玩支持手柄的游戏）。
3. 按小键盘 `*` 打开独立 Prism 面板；方向键调整，Tab 翻页，Enter 进入自定义调色台。面板标题应为 `MGPU Prism 2.5（NR杀手）`。
4. 先确认两张显卡分配、输出尺寸、神经更新、`NRCadence` 与 DLSS FG 状态，再继续修改画质参数。
5. 如果键盘没有小键盘，在 `mgpu_panel.ini` 中设置：

```ini
[Panel]
OverlayKey=F8
```

修改热键后完整重启游戏。

## 五、画面与性能设置

- **NR 节奏**：推荐 `NRCadence=3`；`NRCadence=2` 可作对照；不要用 1。
- **Prism Carry**：`PrismCarry=1`；`PrismStability=0.30`（cadence 3 下每帧 spread_alpha=0.331），`PrismSteady=0.50`、`PrismBand=0.06` 控制完整帧窄带；`PrismRealMV=0` 强制走 GPU1 光流。
- **遍数**：每增加一遍都会增加真实神经求值成本；`Passes=1` 为发布快照，三遍可手工配置但需自行验证。
- **网络模型**：Light-FP8 通常更快，Full-FP8 更耗费副卡；可用模型取决于用户自备的 DLSS NR 版本。
- **每遍网络分辨率**：降低比例可减少求值成本；当前向上调节存在已知失效问题，不要把滑块数字单独当成实际工作尺寸。
- **强度与风格**：更强不代表更稳定。出现色偏、黑雾或过度编辑时先恢复默认。
- **角色守护**：用于角色与肤色区域的保护，不等于 NVIDIA 自动人脸遮罩，也不是通用抗拖影开关。
- **DLSS FG 2x／4x**：2x 每组一张生成帧，4x 每组三张生成帧加一张真实帧；显示刷新率、输入缺失和回退都会影响最终上屏。
- **实验选项**：`XeSSFG=1` 的 XeSS FG 2x 与 `PrismBidi` 双向复用默认关闭，不属于本次稳定验收路径。

## 六、常见问题

### 没有神经画面

依次检查：

1. ReShade 是否支持 add-on，日志是否注册 `MGPU Bridge`；
2. 插件完整文件名是否正确；
3. NVIDIA 模块是否只在 `mgpu` 子目录；
4. 深度 tap 是否存在且搜索路径正确；
5. 游戏是否提供了可识别的 DLSS／NGX 输入；
6. `ReShade.log` 中的 NGX、资源创建和 Arm 错误。

### 画面出现大面积波浪或扭曲

1. 检查 `mgpu.ini` 的 `NRCadence` 是否为 3；
2. 确认不是旧版自适应 cadence1 光流补帧 DLL；
3. 查看日志 `[MGPU][NRREUSE][LIVE]` 应为 `engine=PRISM cadence=3 motion=FLOW`；
4. 若仍有问题，先复制保存的 `stable_lumenite_v3_70pct` 参数／备份或改用 `configs/silver-palace.ini`。

### DLSS FG 没有启动

1. 确认 `mgpu/nvngx_dlssg.dll` 存在且与当前驱动、显卡兼容。
2. 修改开关或倍率后必须完整重启。
3. 关闭游戏自身 FG 和其他神经插件。
4. 查看 `[MGPU][FG]` 的 `requested`、`generated`、`presented-gen`、`invalid-input` 与 `errors`。
5. `generated` 只证明生成调用产出，`presented-gen` 只证明 Present 提交；真实显示对照还需 PresentMon 或等效测量。

### 高转动边缘拖影／细节不足

这是当前全分辨率屏幕空间光流的边界：遮挡背后与屏幕外新露出区域无法恢复，只能靠同深度填充与 1–2 帧后的新 NR 锚点修正。`NRCadence=3` 已把误差限制在 1–2 个复用帧内；继续调低 cadence 或强行增加光流覆盖会引入大波浪，不建议。

## 七、日志观察点

- `[MGPU][NRREUSE][LIVE] engine=PRISM ... cadence=3 ... motion=FLOW`
- `[MGPU][NRREUSE][LIVE] ... stability=0.30 steady=0.50 band=0.060`
- `[MGPU][FG] handoffs=... generated=... presented-gen=... presented-real=... errors=0`
- `[MGPU][P7.2] mgpu.ini read from ...`：确认读取的是正确目录下的配置
- `[MGPU][R53] ... TAP = ON`：确认游戏端深度 tap 已加载