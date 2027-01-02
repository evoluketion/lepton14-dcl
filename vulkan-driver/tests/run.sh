#!/bin/bash
# Tests the KGSL translation against a stand-in for the msm kernel driver, and the redirection of a library's calls.
# The second needs aarch64-linux-gnu-gcc, and qemu-aarch64 on other machines.
set -euo pipefail
cd "$(dirname "$0")/.."
out="$(mktemp -d)"
trap 'rm -rf "${out}"' EXIT
flags=(-D_GNU_SOURCE -D__user= -DSHIM_TEST -g -O1 -w -I. -Iinclude -Itests -pthread)
sources=(shim.c tests/fake_msm.c tests/shim_test.c)
# Separate builds, since the sanitizers can't be combined.
pids=()
for sanitizer in "" address,undefined thread; do
    (
        name="${out}/shim-${sanitizer:-plain}"
        if ! gcc "${flags[@]}" ${sanitizer:+"-fsanitize=${sanitizer}"} "${sources[@]}" -o "${name}" 2>"${name}.log"; then
            [[ -n "${sanitizer}" && -z "${CI:-}" ]] || { cat "${name}.log"; exit 1; }
            echo "skipped: gcc has no -fsanitize=${sanitizer} here"
            exit 0
        fi
        UBSAN_OPTIONS=halt_on_error=1 "${name}" >"${name}.log" 2>&1 || { cat "${name}.log"; exit 1; }
        echo "ok: KGSL translation${sanitizer:+ with -fsanitize=${sanitizer}}"
    ) &
    pids+=("$!")
done
for pid in "${pids[@]}"; do
    wait "${pid}"
done

cross=aarch64-linux-gnu-gcc runner=(qemu-aarch64 -L /usr/aarch64-linux-gnu)
if [[ "$(uname -m)" == aarch64 ]]; then
    cross=gcc runner=()
fi
if ! command -v "${cross}" >/dev/null; then
    [[ -z "${CI:-}" ]] || { echo "${cross} is missing"; exit 1; }
    echo "skipped: no ${cross} to test the redirection with"
    exit 0
fi
"${cross}" -O2 -shared -fPIC -Wl,-z,now tests/attach_library.c -o "${out}/library.so"
"${cross}" -O2 -w -D_GNU_SOURCE -I. tests/attach_test.c attach.c -o "${out}/attach" -ldl
slot="$(readelf -rW "${out}/library.so" | awk '/ioctl/ { print $1; exit }')"
"${runner[@]}" "${out}/attach" "${out}/library.so" "${slot}"
echo "ok: redirection"
