# MGPU Prism 2.5.1（NR杀手）：四周闪烁修复，画面干净度 78%

2.5.1 是基于《剑星》实机日志定位并修复**屏幕四周周期性闪烁**的更新版本。主路径仍为双卡 DLSS 神经渲染：主卡渲染游戏，副卡执行 DLSS NR、Prism 复用与 DLSS Frame Generation。

> **实验性构建。** 实机验收来自《剑星》4K、RTX 3070 Ti + RTX 5060 Ti、D3D12；不承诺所有游戏、显卡组合零闪烁／零拖影或固定性能提升。优先用于离线单机。

## 2.5.1 新思路

### 1. 从现象倒推：为什么闪烁只在显示器四周

异步复用帧用 `q = uv + MotionUv(uv)` 取上一帧残差。画面中心 `q` 通常在 `[0,1]` 内，但相机移动时，屏幕边缘像素的 `q` 会越出画面：

- 旧版 `WarpEdit()` 对 `q` 越界直接 `return trust=0`，复用帧在边缘没有历史、残差归零，只剩 base；
- 完整 NR 帧仍在边缘显示 100% 新 edit；
- 于是边缘每 2／3 帧在“满 NR”与“仅 base”之间交替，中心区域却正常。

### 2. 新思路一：越界不丢历史，转同深度 F5 Fill

`q` 越出画面时不再提前返回，而是继续执行同深度 F5 Fill：从画面内侧同表面邻居取回残差。这样边缘像素在复用帧也能得到可用的历史状态。

### 3. 新思路二：完整帧与复用帧共用历史覆盖度门控

令 `cov = ps.trust`，完整 NR 帧和异步复用帧都用同一 `cov` 缩放显示的 edit 幅度：

- `cov≈0`：两侧都回退 base；
- `cov` 部分有效：两侧等比例缩放，不再一边满 NR、一边 0；
- 中心 `cov≈1`：继续执行原 F5 Spread 异步复用，不退回每 1 帧。

### 4. 保持异步节奏

- `ReuseGuardMaxDropped=0` 关闭 `MotionGuard` 强制接管，避免高 dropped 时整帧退回同步 NR；
- 日志保持 `engine=F5-detail`、`guard=0.000/OFF`、`motion=REAL`；
- Prism Carry／Lumenite 光流实验路径仍保留在源码中，本次验收配置不依赖它。

## 实机验证（《剑星》）

- 环境：RTX 3070 Ti 渲染 + RTX 5060 Ti 神经处理，3840×2160，D3D12。
- 配置：`Passes=3`、`NRCadence=3`、`NRScale/NRScale1/NRScale2/NRScale3=0.74`、`NRPreset1/2/3=1`、`PrismX1=1`、`NRVectors=chain`、`PrismNRVecZero=0`、`ReuseGuardMaxDropped=0`、`FrameGen=4`、`FGX=2`、`FGMulti=2`。
- 日志确认：`engine=F5-detail`、`motion=REAL`、`guard=0.000/OFF`；异步复用持续生效。
- 用户实机验收：四周周期性闪烁消失，**画面干净度到达 78%**（2.5 基线约 70%，提升约 7–8 个百分点）。

## 主要文件与校验

- `nvngx.dll_mgpu_bridge.addon64` SHA-256：`D7E34EDADBC582CDD0930C59060877B9F4FE789EC3AD2FF7CA4D698CA808C717`
- 源码：`src/prism_reuse.cpp` 已替换为 2.5.1（`WarpEdit` 越界转 Fill + `cov = ps.trust` 双帧一致门控）
- 默认配置：`mgpu.ini` 与 `configs/stellar-blade.ini` 为本次《剑星》78% 验收快照
- 附件：`MGPU-Prism-2.5.1-Runtime.zip`、`MGPU-Prism-2.5.1-Source.zip`、`SHA256SUMS.txt`

## 项目借鉴与已知限制

- 基于 MGPU／Neural Coprocessor 0.6.0、Prism NR、LumeniteFX Kernel 光流参考、OptiScaler F5 细节复用路线与 DLSSNR-AMD 研究参考；许可见仓库 `THIRD_PARTY.md` 与 `licenses/`。
- 光流／复用均为屏幕空间处理，不能恢复屏幕外几何；不声称所有场景零闪烁／零拖影，DLSS FG 仍可能产生果冻、遮挡或小物体伪影。
- 尚无 GTA6／异环实机验收、PresentMon 独立显示对照、多机型与长时间稳定性记录。
- 项目不分发 NVIDIA DLL、模型或 SDK 头文件；用户需自备 `nvngx_dlssnr.dll` 与 `nvngx_dlssg.dll`。
