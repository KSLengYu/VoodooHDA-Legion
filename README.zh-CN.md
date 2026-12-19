# VoodooHDA-Legion

[English](README.md)

面向联想拯救者 Legion Pro 5（`16IAX10`）macOS 26.7.3（`x86_64`）的 **VoodooHDA 3.7.6** 修改版，用于补全 RTX 5070 DisplayPort 音频（HDMI 未测，`10de:22eb`）与内置扬声器调音。

上游仓库：[CloverHackyColor/VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA)。仅包含源码与构建脚本，不附带预编译 `.kext`。

## 相对上游的改动

- 设置 `IOAudioStreamTerminalType = 1538` 并解析 HDA ELD 显示器名称，使系统声音输出显示为外接显示器名字与 `DisplayPort` 图标。
- 在 **AppleAudioClip.cpp** 增加 64 位软音量与静音缩放，解决 NVIDIA DP 端点无硬件音量调节导致系统音量条与静音不可用的问题。
- 对接 [LegionHybrid 0.4.2+](https://github.com/KSLengYu/LYLegionHybrid) 的 `NHDA@0,1` RTD3 挂起与恢复消息（`0xe0004c40` / `0xe0004c41`）。
- 在 **tranc/LegionHarmanFIR.h** 加入 256 阶 FIR 滤波器（系数提取自联想官方 Windows Nahimic/HARMAN 配置 `17AA8033_InternalSpeakers.nsx`，属厂商调音数据，不包含在 BSD 2-Clause 授权范围内，作用在 `48000 Hz` 内置扬声器输出路径）。

## 实机测试结果

- RTX 5070 DP 音频（`LG ULTRAGEAR`、`nid=5`、`48000 Hz`、`IOAudioStreamTerminalType = 1538`、软音量与静音）冷启动及 `nhdamsg off/on` 挂起恢复播放通过。
- `D0` 下物理拔插 DP 线通过：插回自动收到 `unsol tag=HDMI` 重读 ELD（`nid=5 presence=1 ELD_VALID=1`），`LG ULTRAGEAR` 保持 `48000 Hz` 默认输出且声音播放正常。
- 完整 `0 W D3cold -> D0` 物理拔插 DP 线通过：静置 `60 s` 进入 RTD3 断电（`VoodooHDA RTD3: suspended NVIDIA HDA (0x22eb10de)`、`NHDA` PMCSR 置入 `D3`），插回 `519 ms` 冷唤醒（`0xe0004c41 -> 0x0`、`VoodooHDADevice::resume`），重读 95 字节 ELD（`nid=5 presence=1 ELD_VALID=1`），`LG ULTRAGEAR` 保持 `48000 Hz` DisplayPort 默认输出且正常出声。
- 混合模式 ACPI S3 睡眠唤醒通过（2026-12-18，搭配 `LegionHybrid` + `xeintelfbsleep=1`）：拔外屏进 `0 W D3cold` S3 -> 睡眠期间插入 DP 线 -> 唤醒（`525 ms` `D3cold -> D0`），重读 95 字节 ELD 且 `48000 Hz` 播放正常。

## 编译

需要 CommandLineTools 或 Xcode macOS SDK（默认 `MacOSX15.4.sdk` 或 `xcrun --sdk macosx --show-sdk-path`）：

```bash
bash build-mac.sh
```

编译产物位于 **out/VoodooHDA.kext**。

## 安装

将 **out/VoodooHDA.kext** 拷入 `/Library/Extensions/VoodooHDA.kext`（`root:wheel`），使用 `kmutil create` 重建 `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` 并重启生效。

## 署名与许可证

- 上游项目：[CloverHackyColor/VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA)（Slice 及贡献者）。
- FreeBSD `hdac` 作者（`Stephane E. Potvin`、`Ariff Abdullah`、`Alexander Motin`）及 Apple `SamplePCIAudioDevice` / `AudioReflectorDriver` 相关代码声明见 [tranc/License.h](tranc/License.h)。
- NullMoth Systems（[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver)）：macOS NVIDIA 显卡与 DP 音频 PCI 栈。
- 源码按 BSD 2-Clause 协议发布（见 [LICENSE](LICENSE)）；上游组件声明见 [tranc/License.h](tranc/License.h)，`tranc/LegionHarmanFIR.h` 内的厂商调音系数不适用 BSD 2-Clause。
