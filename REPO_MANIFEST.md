# MGPU Prism 2.5（NR杀手）仓库内容与发布清单

## 文档

- `README.md`：项目定位、工作流程、项目借鉴、功能介绍、新算法、安装入口与已知问题。
- `ARCHITECTURE.md`：双卡处理顺序、同帧绑定、PX1、Lumenite 光流、Prism Carry v2 与 DLSS FG。
- `RESULTS.md`：2.5 白银之城日志证据、画面观察、历史基线与未完成验收。
- `INSTALL.md`：中文安装、配置、快捷键和排障。
- `BUILD.md`：依赖布局、构建命令和复现边界。
- `THIRD_PARTY.md`：第三方归属、许可路径和不分发项（含 LumeniteFX AGNYA 与 DLSSNR-AMD）。
- `PARAMETERS_AND_ALGORITHMS.md`：当前运行版本的算法说明、常量、回退记录与完整 122 项活动参数清单。
- `RELEASE_NOTES.md`：GitHub Release 正文。
- `MANUAL_PUBLISH.md`：发布与发布后核验步骤。
- `CHANGELOG.md`：2.5 与历史版本更新范围。

## 源码与资源

- `src`：2.5 插件完整源码，包括 `prism_reuse.cpp`（全分辨率 Lumenite 光流 + Prism Carry v2 + 可选 PrismRealMV 分支）、`prism_bidi.cpp`、`fg_xess.cpp` 及保留的诊断路径；`src/xess_sdk` 为 XeSS-FG 接口头文件（Intel XeSS 许可）。
- `ext/reshade`：ReShade 公开 add-on 头文件及许可。
- `third_party/minhook`：MinHook 源码与许可。
- `third_party/mgpu_native_input/include`：本分支 native-input ABI 头文件。
- `tests`：可选 CPU 侧测试与源码结构检查。
- `assets`：默认 `mgpu.ini`、深度 tap、副卡配置、面板布局和安装说明。
- `configs`：游戏本地参数对照，包括 `silver-palace.ini`、`stellar-blade.ini`、`yihuan.ini`、`yihuan_finish_grade.ini`。
- `tools/fetch_ngx_headers.ps1`：从官方固定版本获取并校验 NVIDIA 构建头文件。
- `tools/latency_tools`：PresentMon 采样与分析脚本，不附采样器二进制。
- `licenses`：随源码和二进制需要保留的许可原文，新增 `LumeniteFX-AGNYA.txt`。

## 打包布局调整

原始开发目录通过 sibling `Mgpu-native-input/include` 提供 native-input ABI。发布副本把同一个头文件放到 `third_party/mgpu_native_input/include`，并保留 CMake 引用路径，使仓库可以独立构建。没有为打包改写算法实现。

## 明确不包含

- `_nvngx.dll`、`nvngx_dlssnr.dll`、`nvngx_dlssg.dll` 和其他 NVIDIA 二进制、模型；
- NVIDIA SDK 源码头文件，按官方许可由构建者运行脚本准备；
- ReShade 安装器或运行时；
- 游戏可执行文件、游戏素材、用户存档、账号信息；
- 私人绝对路径、运行日志、崩溃转储；
- 构建目录、缓存、IDE 文件、临时备份源码；
- 1.0 的 Intel／AMD 运行库与已移除的旧主路径；
- PresentMon 二进制，采样工具由测量者自行从官方来源获取。

## 运行包内容

运行包提供 `nvngx.dll_mgpu_bridge.addon64`、默认 `mgpu.ini`（与 `configs/silver-palace.ini` 同 122 项活动键值）、`gpu1.ini`、`ReShade2.ini`、`panel_simple.txt`、深度 tap、中英文说明、`PARAMETERS_AND_ALGORITHMS.md`、游戏本地配置示例和许可。用户自行添加 NVIDIA 模块。完整文件级哈希在打包后生成。

## 发布附件

```text
MGPU-Prism-2.5-Runtime.zip
MGPU-Prism-2.5-Source.zip
SHA256SUMS.txt
```