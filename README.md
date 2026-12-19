# VoodooHDA-Legion

[中文](README.zh-CN.md)

Modified **VoodooHDA 3.7.6** fork for Lenovo Legion Pro 5 (`16IAX10`) running macOS 26.7.3 (`x86_64`), targeting NVIDIA RTX 5070 DisplayPort audio (HDMI untested, `10de:22eb`) and Realtek ALC287 built-in speaker tuning.

Upstream repository: [CloverHackyColor/VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA). Source and build script only; no prebuilt `.kext` binaries are included.

## Changes over upstream

- Set `IOAudioStreamTerminalType = 1538` (`DisplayPort`) and parsed monitor names from HDA ELD so macOS Sound shows the DisplayPort monitor icon and name (`LG ULTRAGEAR`).
- Added 64-bit software volume/mute scaling (`AppleAudioClip.cpp`) so CoreAudio volume and mute sliders work on NVIDIA DP endpoints without hardware pin-amp support.
- Added [LegionHybrid 0.4.2+](https://github.com/KSLengYu/LYLegionHybrid) `NHDA@0,1` RTD3 suspend/resume notification handling (`0xe0004c40` / `0xe0004c41`).
- Added a 256-tap linear-phase FIR filter (`tranc/LegionHarmanFIR.h`, coefficients extracted from Lenovo's Windows Nahimic/HARMAN profile `17AA8033_InternalSpeakers.nsx`; vendor-derived tuning data, not original BSD-licensed code) on built-in speaker playback (`48000 Hz`).

## Tested setup

- Cold-boot and `nhdamsg off/on` RTD3 suspend/resume playback passed on RTX 5070 DP (`LG ULTRAGEAR`, `nid=5`, `48000 Hz`, `IOAudioStreamTerminalType = 1538`, software volume/mute).
- Physical DP unplug/replug in `D0` passed: replugging triggers `unsol tag=HDMI`, re-reads ELD (`nid=5 presence=1 ELD_VALID=1`), keeps `LG ULTRAGEAR` as the default `48000 Hz` output, and resumes playback.
- Physical DP unplug/replug across full `0 W D3cold -> D0` passed: after `60 s` idle RTD3 power-off (`VoodooHDA RTD3: suspended NVIDIA HDA (0x22eb10de)`, `NHDA` PMCSR `D3`), replugging woke the GPU in `519 ms` (`0xe0004c41 -> 0x0`, `VoodooHDADevice::resume`), re-read the 95-byte ELD (`nid=5 presence=1 ELD_VALID=1`), kept `LG ULTRAGEAR` at `48000 Hz` DisplayPort output, and resumed normal playback.
- Hybrid ACPI S3 sleep/wake passed (2026-12-18 with `LegionHybrid` + `xeintelfbsleep=1`): unplugged `0 W D3cold` S3 -> plug DP cable while asleep -> wake (`525 ms` `D3cold -> D0`), re-read 95-byte ELD, and verified `48000 Hz` playback.

## Build

Requires CommandLineTools or Xcode macOS SDK (`MacOSX15.4.sdk` or active `xcrun --sdk macosx --show-sdk-path`):

```bash
bash build-mac.sh
```

Output is written to **out/VoodooHDA.kext**.

## Install

Install **out/VoodooHDA.kext** to `/Library/Extensions/VoodooHDA.kext` (`root:wheel`), rebuild `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` with `kmutil create`, approve in System Settings if prompted, and reboot.

## Credits and license

- Upstream [CloverHackyColor/VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA) (Slice and contributors).
- FreeBSD `hdac` authors (`Stephane E. Potvin`, `Ariff Abdullah`, `Alexander Motin`) and Apple `SamplePCIAudioDevice` / `AudioReflectorDriver` portions; see [tranc/License.h](tranc/License.h).
- NullMoth Systems ([nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver)) for the NVIDIA DP audio PCI stack on macOS.
- Licensed under the BSD 2-Clause License ([LICENSE](LICENSE)), except upstream notices in [tranc/License.h](tranc/License.h) and vendor-extracted tuning coefficients in `tranc/LegionHarmanFIR.h`.
