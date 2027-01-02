#!/bin/bash
# Builds lepton14_dcl/vulkan-dispatcher.so. Takes the folder of Android NDK r28c; another release may build other bytes.
set -euo pipefail
ndk="$(readlink -f "${1:?usage: build.sh <folder of Android NDK r28c>}")"
cd "$(dirname "$0")"
"${ndk}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang" -O2 -Wall -Wextra -Werror \
    -fvisibility=hidden -shared -s -Wl,-soname,vulkan.freedreno.so -Wl,-z,max-page-size=16384 \
    -I. -Iinclude -o ../lepton14_dcl/vulkan-dispatcher.so dispatcher.c shim.c attach.c -llog -ldl
chmod 0644 ../lepton14_dcl/vulkan-dispatcher.so
