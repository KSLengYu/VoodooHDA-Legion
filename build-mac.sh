#!/bin/bash
# Copyright (c) 2026 KSLengYu
# SPDX-License-Identifier: BSD-2-Clause
set -euo pipefail
R="$(cd "$(dirname "$0")" && pwd)"
TR="$R/tranc"
SDK="${SDKROOT:-/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk}"
if [ ! -d "$SDK" ]; then
  SDK="$(xcrun --sdk macosx --show-sdk-path)"
fi
K="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TR/Info-Legion.plist")"
OUT="$R/out/VoodooHDA.kext/Contents"
OBJ="$R/out/obj"
rm -rf "$R/out"
mkdir -p "$OUT/MacOS" "$OBJ"

COMMON="-arch x86_64 -mmacosx-version-min=10.13 -mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DMULTICHANNEL -DDP_AUDIO -DLINK_IOGRAPHICSFAMILY -isystem $(clang -print-resource-dir)/include -I$TR -I$K -O2 -msse4 -Wall -Wno-unused-parameter -Wno-unused-function -Wno-deprecated-declarations -Wno-sign-compare -Wno-conversion -Wno-sign-conversion"
CXXFLAGS="$COMMON -fapple-kext -nostdinc++ -fno-exceptions -fno-rtti -fno-use-cxa-atexit -Wno-inconsistent-missing-override -Wno-overloaded-virtual"
CFLAGS="$COMMON -std=gnu11"

CPPS=(
  VoodooHDADevice.cpp
  VoodooHDAEngine.cpp
  VoodooHDAUserClient.cpp
  VoodooHDAFramebufferNotifier.cpp
  NotificationExtra.cpp
  Parser.cpp
  TigerAdditionals.cpp
  AppleAudioClip.cpp
  PCMBlitterLib.cpp
  PCMBlitterLibX86.cpp
  AppleALCPinConfigs.cpp
)

OBJS=()
for f in "${CPPS[@]}"; do
  clang++ $CXXFLAGS -c "$TR/$f" -o "$OBJ/${f%.cpp}.o"
  OBJS+=("$OBJ/${f%.cpp}.o")
done

clang $CFLAGS -c "$TR/Tables.c" -o "$OBJ/Tables.o"
OBJS+=("$OBJ/Tables.o")

clang $CFLAGS -DKEXT_VERSION="\"$VERSION\"" -c "$TR/kmod_info.c" -o "$OBJ/kmod_info.o"
OBJS+=("$OBJ/kmod_info.o")

clang++ -arch x86_64 -mmacosx-version-min=10.13 -fapple-kext -nostdlib -Xlinker -kext -Xlinker -no_source_version \
  "${OBJS[@]}" -L"$SDK/usr/lib" -lkmodc++ -lkmod -lcc_kext -o "$OUT/MacOS/VoodooHDA"

cp "$TR/Info-Legion.plist" "$OUT/Info.plist"
codesign -s - -f "$R/out/VoodooHDA.kext" >/dev/null 2>&1 || true

BIN="$OUT/MacOS/VoodooHDA"
otool -hv "$BIN"
nm "$BIN" | grep -q ' _kmod_info' && echo "kmod_info: present"
if nm -u "$BIN" | grep -qE '^_{2,3}(cxa_|Unwind|gxx_)'; then
  echo "FAIL: forbidden C++ runtime symbol"
  exit 1
fi
echo "built VoodooHDA $VERSION: $BIN ($(stat -f %z "$BIN") bytes)"
echo "sha256: $(shasum -a 256 "$BIN" | cut -c1-64)"
