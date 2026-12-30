#!/usr/bin/env bash
# Tests the bridge's Wayland half on a JVM, against a strict compositor of our own and, where installed,
# headless sway (wlroots, which gamescope is built on) and weston.
# Needs a JDK, a C compiler, libwayland-dev and wayland-protocols; grim checks what sway shows.
set -euo pipefail
cd "$(dirname "$0")"
tmp="$(mktemp -d)"
trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$tmp"' EXIT
export XDG_RUNTIME_DIR="$tmp"

protocols="$(pkg-config --variable=pkgdatadir wayland-protocols)"
dmabuf="$protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml"
[[ -e "$dmabuf" ]] || dmabuf="$protocols/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml"
for pair in "xdg-shell $protocols/stable/xdg-shell/xdg-shell.xml" "dmabuf $dmabuf"; do
    read -r name xml <<<"$pair"
    wayland-scanner server-header "$xml" "$tmp/$name.h"
    wayland-scanner private-code "$xml" "$tmp/$name.c"
done
# shellcheck disable=SC2046
cc -g -I"$tmp" compositor.c "$tmp/xdg-shell.c" "$tmp/dmabuf.c" -o "$tmp/compositor" $(pkg-config --cflags --libs wayland-server)
java_home="$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")"
cc -shared -fPIC -I"$java_home/include" -I"$java_home/include/linux" socket.c -o "$tmp/libsocket.so"
javac -nowarn -d "$tmp/classes" dcl/secondscreen/*.java ../src/dcl/secondscreen/{Frame,Transport,Wire,Panel,TouchStream}.java

client() {
    java --add-opens java.base/java.io=ALL-UNNAMED -Dsocket.library="$tmp/libsocket.so" -cp "$tmp/classes" \
        dcl.secondscreen.PanelTest "$@" 2>&1 | sed '/^Picked up /d'
}
wait_for() {
    for _ in {1..100}; do
        [[ ! -S "$1" ]] || return 0
        sleep 0.05
    done
    echo "no compositor at $1" >&2
    return 1
}
expect() {
    if [[ "$2" != "$3" ]]; then
        printf 'FAILED: %s\n' "$1" >&2; printf "%s\n" "--- got" "$2" "--- client" "$client" >&2
        diff <(printf '%s\n' "$2") <(printf '%s\n' "$3") >&2 || true
        exit 1
    fi
    echo "ok: $1"
}
# Runs the compositor with a script, then the client. Leaves what each said in $server and $client.
run() {
    local script=$1
    shift
    rm -f "$tmp/test" "$tmp/test.lock"
    # shellcheck disable=SC2086
    "$tmp/compositor" test $script >"$tmp/server" 2>&1 &
    local pid=$!
    wait_for "$tmp/test"
    client="$(client "$tmp/test" "$@")"
    if ! kill "$pid" 2>/dev/null; then
        grep -q quit <<<"$script" || { echo "the compositor stopped:"; cat "$tmp/server"; exit 1; }
    fi
    wait "$pid" 2>/dev/null || true
    server="$(<"$tmp/server")"
}
window='text Waydroid
text Android second screen
fullscreen
initial commit'
ready() { echo "panel $1 from $2, touch true, dmabuf $3, copies in format 0x$4"; }

run "nothing nothing" copy 5 show wait 6 wait
expect "a frame from before the window is shown once it is up" "$server" "$window
$window
frame 0 shm 64x48 format 1 first 030205 last 070809
frame 1 shm 64x48 format 1 first 030206 last 070809"
expect "copied frames are given back at once" "$client" "$(ready 64x48 'its window size' false 1)
held 0
held 0, open frames 0"

SHM=xbgr run "nothing" copy show 5 wait
expect "copies keep Android's byte order where they can" "$(tail -n 1 <<<"$server")" \
    'frame 0 shm 64x48 format 34324258 first 050203 last 090807'

run "nothing nothing nothing release nothing" copy show 1 wait 2 3 wait 4 5 wait
expect "with every copy in use, only the newest frame waits" "$(grep -c '^frame' <<<"$server") $client" \
    "3 $(ready 64x48 'its window size' false 1)
held 1
held 0, open frames 0"

run "nothing release release release release" copy show 1 wait 2 wait 3 wait 4 wait 5 wait
expect "gamescope never sees a copy's buffer twice" "$(grep -c STALE <<<"$server") $(tail -n 1 <<<"$server")" \
    "0 frame 4 shm 64x48 format 1 first 030205 last 070809"

DMABUF=ok run "nothing release release release" share show 11 wait 12 wait 11 wait
expect "Android's buffers are shared, each imported once" "$(sed 1,8d <<<"$server")" \
"dmabuf 64x48 stride 320 format 34324258 modifier 0:0 first 0b
frame 0 dmabuf
dmabuf 64x48 stride 320 format 34324258 modifier 0:0 first 0c
frame 1 dmabuf
frame 2 dmabuf"
expect "shared frames are held until the compositor releases them" "$(tail -n 2 <<<"$client")" "held 1
held 0, open frames 0"

DMABUF=implicit run "nothing" share show 11 wait
expect "a compositor that only takes implicit modifiers gets one" "$(tail -n 2 <<<"$server")" \
"dmabuf 64x48 stride 320 format 34324258 modifier ffffff:ffffffff first 0b
frame 0 dmabuf"

DMABUF=fail run "nothing nothing" share show 11 wait 12 wait
expect "a refused buffer falls back to copies" "$(tail -n 3 <<<"$server")" \
"dmabuf 64x48 stride 320 format 34324258 modifier 0:0 first 0b
frame 0 shm 64x48 format 1 first 03020b last 070809
frame 1 shm 64x48 format 1 first 03020c last 070809"

DMABUF=ok run "nothing nothing" share show 11 wait hide wait 12 show wait
expect "the window goes while there is nothing to show, and comes back" "$(grep -E '^(frame|window|initial)' <<<"$server")" \
"initial commit
initial commit
frame 0 dmabuf
window gone
initial commit
frame 1 dmabuf"
expect "hiding returns the shown frame" "$(tail -n 2 <<<"$client")" "held 1
held 0, open frames 0"

DMABUF=ok run "$(printf 'nothing %.0s' {1..40})" share show $(seq 1 40) wait
expect "many frames at once don't upset it" "$(tail -n 1 <<<"$client")" "held 0, open frames 0"

SIZE=0x0 OUTPUT=48x64 TRANSFORM=1 run "nothing" copy show 5 wait
expect "without a window size the output's is used, turned as it is" "$(head -n 1 <<<"$client")" \
    "$(ready 64x48 'its output mode' false 1)"

run "down:4:10:20 down:9:63:47 move:4:11:21 move:9:70:-5 up:4 down:2:1:2 up:9 up:2 nothing" copy show 5 wait
expect "two fingers become one Android gesture, inside the screen" "$(grep 'touch [0-9]' <<<"$client")" \
"touch 0 index 0 0@10.0,20.0
touch 5 index 1 0@10.0,20.0 1@63.0,47.0
touch 2 index 0 0@11.0,21.0 1@63.0,47.0
touch 2 index 0 0@11.0,21.0 1@63.0,0.0
touch 6 index 0 0@11.0,21.0 1@63.0,0.0
touch 5 index 1 1@63.0,0.0 0@1.0,2.0
touch 6 index 0 1@63.0,0.0 0@1.0,2.0
touch 1 index 0 0@1.0,2.0"
run "down:4:10:20 cancel move:4:1:1 up:4 nothing" copy show 5 wait
expect "a cancelled touch ends" "$(grep 'touch [0-9]' <<<"$client")" "touch 0 index 0 0@10.0,20.0
touch 3 index 0 0@10.0,20.0"
run "down:4:10:20 nothing" copy show 5 wait hide
expect "hiding ends a touch" "$(grep -c 'touch 3' <<<"$client")" 1
run "down:4:10:20 notouch" copy show 5 wait
expect "losing the touchscreen ends a touch" "$(grep -c 'touch 3' <<<"$client")" 1

run "ping nothing" copy show 5 wait 6 wait
expect "it answers pings" "$(grep pong <<<"$server")" "pong 77"
run "quit" copy show 5 wait wait
expect "a compositor that goes away is reported" "$(tail -n 2 <<<"$client" | sed 's/^failed: .*/failed/')" "failed
held 0, open frames 0"

if command -v sway >/dev/null; then
    printf 'output HEADLESS-1 resolution 1240x1080\ndefault_border none\n' >"$tmp/sway.conf"
    WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman SWAYSOCK="$tmp/ipc" \
        sway -c "$tmp/sway.conf" >"$tmp/sway.log" 2>&1 &
    sway_pid=$!
    for _ in {1..100}; do
        sway_socket="$(find "$tmp" -maxdepth 1 -name 'wayland-*' -type s | head -n 1)"
        [[ -z "$sway_socket" ]] || break
        sleep 0.1
    done
    client "$sway_socket" copy show 200 wait 201 wait 202 wait hide wait 50 show wait 51 wait hold3000 >"$tmp/client" &
    client_pid=$!
    sleep 2.5
    if command -v grim >/dev/null; then
        WAYLAND_DISPLAY="${sway_socket##*/}" grim -t ppm "$tmp/screen.ppm"
        expect "sway shows the last frame over its whole output" \
            "$(python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read(); print(d[:17].split(), d[-1240*1080*3:][:3].hex(), d[-3:].hex())' "$tmp/screen.ppm")" \
            "[b'P6', b'1240', b'1080', b'255'] 330203 090807"
    fi
    wait "$client_pid"
    expect "sway takes every request" "$(tail -n 2 "$tmp/client")" "held 0
held 0, open frames 0"
    kill "$sway_pid"
fi
if command -v weston >/dev/null; then
    weston --backend=headless --width=1240 --height=1080 --socket=weston-test --idle-time=0 >"$tmp/weston.log" 2>&1 &
    wait_for "$tmp/weston-test"
    client="$(client "$tmp/weston-test" copy show 200 wait 201 wait hide wait 50 show wait)"
    expect "weston takes every request" "$(head -n 1 <<<"$client" | cut -d" " -f1,2) $(tail -n 1 <<<"$client")" \
        "panel 1240x1080 held 0, open frames 0"
fi
echo "second-screen tests passed"
