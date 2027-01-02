#!/bin/bash
# Armada's changes to Valve's Lepton launcher, as wrappers around its functions and commands.

source "$(dirname -- "${BASH_SOURCE[0]}")/liblepton.valve.sh"

function armada_log()
{
    echo "armada: $*" >&2
}

function armada_wrap()
{
    if ! declare -F "$1" >/dev/null; then
        armada_log "Lepton $(cat "${LEPTON_DIR}/../version.txt" 2>/dev/null) has no $1; skipping: $2"
        return 1
    fi
    eval "valve_$(declare -f "$1")"
}

# A --ulimit value capped at the user's hard limit. Rootless podman can't raise it, and crun then
# refuses to start the container: Lepton 3.3.11 asks for nice=20:20 where Armada allows 0.
# /proc/self/limits gives the limits in podman's units, where bash's ulimit counts some in KiB.
function armada_ulimit()
{
    local NAME="${1%%=*}" VALUE="${1#*=}" ROW MAX PART CAPPED=()
    case "${NAME}" in
        as) ROW="Max address space" ;;
        core) ROW="Max core file size" ;;
        cpu) ROW="Max cpu time" ;;
        data) ROW="Max data size" ;;
        fsize) ROW="Max file size" ;;
        locks) ROW="Max file locks" ;;
        memlock) ROW="Max locked memory" ;;
        msgqueue) ROW="Max msgqueue size" ;;
        nice) ROW="Max nice priority" ;;
        nofile) ROW="Max open files" ;;
        nproc) ROW="Max processes" ;;
        rss) ROW="Max resident set" ;;
        rtprio) ROW="Max realtime priority" ;;
        rttime) ROW="Max realtime timeout" ;;
        sigpending) ROW="Max pending signals" ;;
        stack) ROW="Max stack size" ;;
        *) printf '%s' "$1"; return ;;
    esac
    MAX="$(sed -n "s/^${ROW}  *[^ ][^ ]*  *\([^ ][^ ]*\).*/\1/p" /proc/self/limits)"
    if [[ ! "${MAX}" =~ ^[0-9]+$ ]]; then
        printf '%s' "$1"
        return
    fi
    for PART in "${VALUE%%:*}" "${VALUE#*:}"; do
        if [[ "${PART}" == -1 ]] || { [[ "${PART}" =~ ^[0-9]+$ ]] && (( PART > MAX )); }; then
            PART="${MAX}"
        elif [[ ! "${PART}" =~ ^[0-9]+$ ]]; then
            printf '%s' "$1"
            return
        fi
        CAPPED+=("${PART}")
    done
    local RESULT="${NAME}=${CAPPED[0]}"
    [[ "${VALUE}" != *:* ]] || RESULT+=":${CAPPED[1]}"
    [[ "${RESULT}" == "$1" ]] || armada_log "the user's hard ${NAME} limit is ${MAX}; asking for ${RESULT} instead of $1"
    printf '%s' "${RESULT}"
}

# The path a --mount value mounts at.
function armada_mount_destination()
{
    local FIELD FIELDS
    IFS=, read -ra FIELDS <<< "$1"
    for FIELD in "${FIELDS[@]}"; do
        case "${FIELD}" in
            destination=*|dst=*|target=*)
                printf '%s' "${FIELD#*=}"
                return
                ;;
        esac
    done
}

# Takes one podman run option's value: sets REPLY to the value to pass on, or fails to leave it out.
# Uses podman's NAME and DESTS.
function armada_option()
{
    REPLY="$2"
    case "$1" in
        --name)
            NAME="$2"
            ;;
        --ulimit)
            REPLY="$(armada_ulimit "$2")"
            ;;
        --mount)
            # Podman refuses two mounts at one path. When Lepton takes over a mount Armada adds,
            # as 3.3.11 did with the Tethering ipconfig.txt, the first one stays.
            local DEST="$(armada_mount_destination "$2")"
            if [[ -n "${DEST}" && -n "${DESTS[${DEST}]:-}" ]]; then
                armada_log "${DEST} is already mounted; leaving out the second mount there"
                return 1
            fi
            [[ -z "${DEST}" ]] || DESTS["${DEST}"]=1
            ;;
    esac
}

# Whether the container is missing or was created but never started.
function armada_never_started()
{
    local STATE
    STATE="$(command podman container inspect -f '{{ .State.Status }}' "$1" 2>/dev/null)" || return 0
    [[ "${STATE}" == created || "${STATE}" == configured || "${STATE}" == initialized ]]
}

# Valve's launcher runs podman in the background and only waits for the container to be created
# and to boot, so a container podman refused left Steam on its logo. Without the container, the
# boot wait ends and the launcher tears down and exits, as for a container that stops while booting.
function armada_end_launch()
{
    armada_log "ending the launch"
    [[ -z "$1" ]] || command podman rm -fi "$1" >/dev/null 2>&1 || true
    [[ -z "${WAIT_CONTAINER_CREATION_PID:-}" ]] || kill "${WAIT_CONTAINER_CREATION_PID}" 2>/dev/null || true
}

# Automatic forwarding publishes every container port on all host addresses, and adb accepts anyone.
function podman()
{
    if [[ "${1:-}" != run ]]; then
        command podman "$@"
        return
    fi
    local IN=("$@") ARGS=() NAME= ARG PORT NETWORKS=0 RET=0 I REPLY
    local -A DESTS=()
    for (( I = 0; I < ${#IN[@]}; I++ )); do
        ARG="${IN[I]}"
        case "${ARG}" in
            --name|--ulimit|--mount)
                if (( I + 1 < ${#IN[@]} )); then
                    I=$((I + 1))
                    armada_option "${ARG}" "${IN[I]}" && ARGS+=("${ARG}" "${REPLY}")
                    continue
                fi
                ;;
            --name=*|--ulimit=*|--mount=*)
                armada_option "${ARG%%=*}" "${ARG#*=}" && ARGS+=("${ARG%%=*}=${REPLY}")
                continue
                ;;
            --network=none)
                NETWORKS=$((NETWORKS + 1))
                ;;
            --network=pasta:*)
                NETWORKS=$((NETWORKS + 1))
                PORT="$(adb_port)"
                if [[ ! "${PORT}" =~ ^[0-9]+$ ]]; then
                    armada_log "no adb port; refusing to start the container"
                    armada_end_launch "${NAME}"
                    return 1
                fi
                ARG="$(sed -E 's/,(-[tuTU]|--(tcp|udp)-ports),[^,]+//g' <<< "${ARG}"),-t,127.0.0.1/${PORT}"
                ;;
            --network|--network=*|--net|--net=*|-p|-p=*|--publish|--publish=*|-P|--publish-all|--publish-all=*)
                armada_log "unexpected podman argument ${ARG}; refusing to start the container"
                armada_end_launch "${NAME}"
                return 1
                ;;
        esac
        ARGS+=("${ARG}")
    done
    if [[ "${NETWORKS}" != 1 ]]; then
        armada_log "expected one --network argument, found ${NETWORKS}; refusing to start the container"
        armada_end_launch "${NAME}"
        return 1
    fi
    command podman "${ARGS[@]}" || RET=$?
    # 125 to 127 are podman's and the runtime's own failures, not the container's exit status.
    if (( RET >= 125 && RET <= 127 )) && armada_never_started "${NAME}"; then
        armada_log "podman could not start the container (exit status ${RET})"
        armada_end_launch "${NAME}"
    fi
    return "${RET}"
}

# SDL ignores Steam's virtual gamepad unless Steam's hint for it reaches the game.
if [[ -n "${SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD:-}" ]]; then
    LEPTON_ENV_SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD="${SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD}"
fi

ARMADA_WALLPAPER=/vendor/etc/armada_wallpaper

# The image for Android's home screen, which shows while an app loads: Lepton's logo unless Decky Compat
# Loader wrote another choice. Nothing is printed when Android's own stays, or the image is missing.
function armada_wallpaper()
{
    local DATA="${XDG_DATA_HOME:-${HOME}/.local/share}" CHOICE="" IMAGE
    local DIR="$(dirname -- "${BASH_SOURCE[0]}")/wallpapers"
    is_app || return 0
    read -r CHOICE 2>/dev/null <"${DATA}/lepton14-dcl/wallpaper" || true
    case "${CHOICE}" in
        armada) IMAGE="${DIR}/armada.webp" ;;
        # Valve's image, from the user's own Steam.
        steamos) IMAGE="${HOME}/.local/share/Steam/steamui/images/startup_steamos.png" ;;
        android) return 0 ;;
        *) IMAGE="${DIR}/lepton.webp" ;;
    esac
    if [[ -r "${IMAGE}" ]]; then
        printf '%s' "${IMAGE}"
    else
        armada_log "no wallpaper at ${IMAGE}; keeping Android's"
    fi
}

function armada_ext_display()
{
    [[ -n "${ARMADA_EXT_WAYLAND_DISPLAY:-}" && -S "${XDG_RUNTIME_DIR}/${ARMADA_EXT_WAYLAND_DISPLAY}" ]] && is_app &&
        ! armada_second_screen_off
}

# Decky Compat Loader lists the APKs that shouldn't get the second screen, one path per line.
function armada_second_screen_off()
{
    local LIST="${XDG_DATA_HOME:-${HOME}/.local/share}/lepton14-dcl/second-screen-off" APK LINE
    [[ -r "${LIST}" ]] || return 1
    APK="$(readlink -f "${ARMADA_APK:-$(get_apk_path)}")"
    while IFS= read -r LINE || [[ -n "${LINE}" ]]; do
        [[ -z "${LINE}" || "$(readlink -f "${LINE}")" != "${APK}" ]] || return 0
    done <"${LIST}"
    return 1
}

# Lepton 14's display HAL has no external display like Armada's for Android 11, so a program in the
# container makes Android a virtual one and shows it on the bottom screen's compositor. Its source is
# in second-screen/. "copy" in DCL_SECOND_SCREEN stops it sharing Android's buffers with the compositor.
# The system app has Android call that screen built-in, as some apps leave virtual ones alone.
function armada_second_screen_mounts()
{
    local SERVICE="$(prefix)/armada_second_screen.rc"
    local LOG="${XDG_DATA_HOME:-${HOME}/.local/share}/lepton14-dcl/second-screen.log"
    mkdir -p "${LOG%/*}"
    : >"${LOG}"
    printf '%s\n' \
        'service dcl_second_screen /system/bin/app_process64 -Djava.class.path=/vendor/etc/second-screen.jar /system/bin --nice-name=dcl_second_screen dcl.secondscreen.Main /waydroid/xdg/wayland-1 320 /waydroid/xdg/second-screen.log '"${DCL_SECOND_SCREEN:-share}" \
        '    user system' \
        '    group system graphics' \
        '    disabled' \
        '    oneshot' \
        'on property:sys.boot_completed=1' \
        '    start dcl_second_screen' \
        >"${SERVICE}"
    chmod 0644 "${SERVICE}" # init skips files others can write to
    podman_mount_entry "${XDG_RUNTIME_DIR}/${ARMADA_EXT_WAYLAND_DISPLAY}" /waydroid/xdg/wayland-1 rw,U
    podman_mount_entry "${LOG}" /waydroid/xdg/second-screen.log rw
    podman_mount_entry "$(dirname -- "${BASH_SOURCE[0]}")/second-screen.jar" /vendor/etc/second-screen.jar ro
    podman_mount_entry "$(dirname -- "${BASH_SOURCE[0]}")/second-screen-system.apk" /system/app/DclSecondScreen/DclSecondScreen.apk ro
    # init runs these files' actions by name, and the wait in lepton_app_launch.rc would hold this one up.
    podman_mount_entry "${SERVICE}" /vendor/etc/init/armada_second_screen.rc ro
}

if armada_wrap setup_podman_mounts "gamepads and the second display"; then
    function setup_podman_mounts()
    {
        valve_setup_podman_mounts "$@"

        # Android 13 moved Ethernet's settings into the Tethering module. Without Lepton's there,
        # Android 14 takes 172.17.0.2 and pasta's adb forward to the container's real address dies.
        # Lepton 3.3.11 mounts it there itself; podman() then leaves this one out.
        local IPCONFIG=/data/misc/apexdata/com.android.tethering/misc/ethernet/ipconfig.txt
        local TARGET="$(data_mount_path)/${IPCONFIG#/data/}"
        if [[ -f "$(prefix)/ipconfig.txt" ]]; then
            mkdir -p "${TARGET%/*}"
            touch "${TARGET}"
            podman_mount_entry "$(prefix)/ipconfig.txt" "${IPCONFIG}" rw
        fi

        # Android 14 turns its screen off after a minute without input it counts, which pauses the app.
        printf '%s\n' \
            'on property:sys.boot_completed=1' \
            '    exec -- /system/bin/settings put system screen_off_timeout 2147483647' \
            >"$(prefix)/armada_stay_awake.rc"
        podman_mount_entry "$(prefix)/armada_stay_awake.rc" /vendor/etc/init/armada_stay_awake.rc ro

        # Android opens a picked folder's files through its media service, which refuses those that others can't
        # read. With storage set to /, the service finds no volume for a host path, and Android's file provider,
        # which has already checked that the app was given the folder, opens the file itself. Not while Android is
        # first set up, as its built-in sounds wouldn't be found either.
        if ! is_sysbake; then
            local STORAGE="$(prefix)/armada_storage.rc"
            printf '%s\n' 'on init' '    export ANDROID_STORAGE /' >"${STORAGE}"
            chmod 0644 "${STORAGE}" # init skips files others can write to
            podman_mount_entry "${STORAGE}" /vendor/etc/init/armada_storage.rc ro
        fi

        # The home folder itself is a temporary one in the container. An app gets an error if it makes something
        # there, instead of losing it when it closes.
        if ! is_sysbake; then
            printf '%s\n' 'on post-fs-data' "    chmod 0555 \"${HOME}\"" >"$(prefix)/armada_home.rc"
            chmod 0644 "$(prefix)/armada_home.rc"
            podman_mount_entry "$(prefix)/armada_home.rc" /vendor/etc/init/armada_home.rc ro
        fi

        # Android 14's atrace HAL aborts without tracefs, and init restarts it every 5 seconds,
        # each time leaving a core dump on the host. Without access to tracefs, leave it out.
        if [[ ! -r "${ARMADA_TRACEFS:-/sys/kernel/tracing}/events" ]]; then
            : >"$(prefix)/armada_no_atrace.rc"
            podman_mount_entry "$(prefix)/armada_no_atrace.rc" /vendor/etc/init/android.hardware.atrace@1.0-service.rc ro
        fi

        local WALLPAPER="$(armada_wallpaper)"
        if [[ -n "${WALLPAPER}" ]]; then
            podman_mount_entry "${WALLPAPER}" "${ARMADA_WALLPAPER}" ro
        fi

        # Steam Input presents every controller as a virtual pad, vendor 28de.
        local SYS_EV EV
        for SYS_EV in /sys/devices/virtual/input/input*/event*; do
            [[ "$(cat "${SYS_EV}/device/id/vendor" 2>/dev/null)" == "28de" ]] || continue
            EV="/dev/input/${SYS_EV##*/}"
            if [[ -r "${EV}" ]]; then
                podman_mount_entry "${EV}" "${EV}" rw
            fi
        done

        if armada_ext_display; then
            armada_second_screen_mounts
        fi
    }
fi

ARMADA_VULKAN_HAL=/vendor/lib64/hw/vulkan.freedreno.so

# Decky Compat Loader lists the Vulkan driver picked for an APK, as the driver's folder in drivers/ and the APK's path.
# Only drivers in tested-drivers.json are used.
function armada_vulkan_driver()
{
    local DATA="${XDG_DATA_HOME:-${HOME}/.local/share}/lepton14-dcl" APK LINE ID
    local TESTED="$(dirname -- "${BASH_SOURCE[0]}")/tested-drivers.json"
    [[ -r "${DATA}/vulkan-drivers" ]] || return 0
    APK="$(readlink -f "${ARMADA_APK:-$(get_apk_path)}")"
    while IFS= read -r LINE || [[ -n "${LINE}" ]]; do
        ID="${LINE%% *}"
        [[ "${LINE}" == *" /"* && "$(readlink -f "${LINE#* }")" == "${APK}" ]] || continue
        if [[ ! "${ID}" =~ ^[a-z0-9]+$ ]] || ! grep -qF "\"id\": \"${ID}\"" "${TESTED}"; then
            armada_log "the Vulkan driver ${ID} isn't one this version supports; using the system's"
        elif [[ -r "${DATA}/drivers/${ID}/driver.so" ]]; then
            printf '%s' "${DATA}/drivers/${ID}/driver.so"
        else
            armada_log "the Vulkan driver ${ID} is gone; using the system's"
        fi
        return 0
    done <"${DATA}/vulkan-drivers"
}

# Gives the app its own Vulkan driver. Android's loader gets vulkan-dispatcher.so, which opens the picked driver in
# the app's processes and the system's everywhere else, or where the picked one finds no GPU. Its source is in
# vulkan-driver/. An app that brings drivers of its own gets the picked one in place of those too.
function armada_vulkan_mounts()
{
    local DRIVER="$(armada_vulkan_driver)" DISPATCHER="$(dirname -- "${BASH_SOURCE[0]}")/vulkan-dispatcher.so" I OWN NAME
    ARMADA_VULKAN_APP=
    [[ -n "${DRIVER}" ]] || return 0
    for I in "${!PODMAN_CMDLINE[@]}"; do
        [[ "${PODMAN_CMDLINE[I]}" == *"destination=${ARMADA_VULKAN_HAL}"* &&
            "$(armada_mount_destination "${PODMAN_CMDLINE[I]}")" == "${ARMADA_VULKAN_HAL}" ]] || continue
        PODMAN_CMDLINE[I]="${PODMAN_CMDLINE[I]/destination=${ARMADA_VULKAN_HAL}/destination=${ARMADA_VULKAN_HAL%/*}/vulkan.dcl_stock.so}"
        podman_mount_entry "${DISPATCHER}" "${ARMADA_VULKAN_HAL}" ro
        podman_mount_entry "${DRIVER}" "${ARMADA_VULKAN_HAL%/*}/vulkan.dcl_custom.so" ro
        ARMADA_VULKAN_APP="$(get_app_id)"
        for OWN in "$(data_mount_path)/data/${ARMADA_VULKAN_APP}/files/gpu_drivers"/*/; do
            NAME="$(sed -n 's/.*"libraryName"[[:space:]]*:[[:space:]]*"\([^"/]*\)".*/\1/p' "${OWN}meta.json" 2>/dev/null)" || true
            OWN+="${NAME:-libvulkan_freedreno.so}"
            # podman can't take these in a path.
            [[ -f "${OWN}" && "${OWN}" != *[,\"$'\n']* ]] || continue
            podman_mount_entry "${DISPATCHER}" "/data/${OWN#"$(data_mount_path)/"}" ro
        done
        return 0
    done
    armada_log "Lepton mounts no Vulkan driver at ${ARMADA_VULKAN_HAL}; skipping: the app's own"
}

if armada_wrap setup_props "phone density, other apps' windows and frame pacing"; then
    function setup_props()
    {
        valve_setup_props "$@"

        local PROPS_FILE="$(props_file)"
        [[ -z "${ARMADA_VULKAN_APP:-}" ]] || echo "ro.dcl.vulkan.app=${ARMADA_VULKAN_APP}" >> "${PROPS_FILE}"
        # Without a density the display HAL falls back to 180 dpi and Android's own UI is half size.
        echo "ro.sf.lcd_density=320" >> "${PROPS_FILE}"
        # Showing only the app's windows, Lepton 14 stops updating the screen when another app's window
        # covers them, such as the file picker. These show all of Android, as in Valve's dev containers.
        if is_app; then
            printf '%s\n' lepton.show_full_ui=true waydroid.background_start=false >> "${PROPS_FILE}"
            # The display HAL realigns its vsync to each presentation feedback, and frames land a refresh
            # early or late. Without the feedback its 120 Hz clock runs steadily and frames go out evenly.
            echo "persist.waydroid.no_presentation=true" >> "${PROPS_FILE}"
        fi
        if [[ -n "$(armada_wallpaper 2>/dev/null)" ]]; then
            echo "ro.config.wallpaper=${ARMADA_WALLPAPER}" >> "${PROPS_FILE}"
        fi
    }
fi

# Shares the folders in the home folder, but not the hidden ones, which hold keys and logins, or Decky's plugins.
# A link is followed only to somewhere that is shared too.
function armada_share_home()
{
    local ENTRY TARGET HOME_DIR="$(readlink -f "${HOME}")"
    for ENTRY in "${HOME}"/*/; do
        ENTRY="${ENTRY%/}"
        TARGET="$(readlink -f "${ENTRY}")" || continue
        case "${TARGET}/" in
            "${HOME_DIR}"/.*|"${HOME_DIR}"/homebrew/*|"${HOME_DIR}/") continue ;;
            "${HOME_DIR}"/*|"/run/media/${USER}"/*) ;;
            *) continue ;;
        esac
        if [[ "${ENTRY}${TARGET}" == *[,\"$'\n']* ]]; then
            armada_log "podman can't share a folder with this name: ${ENTRY}"
            continue
        fi
        podman_mount_entry "${TARGET}" "${ENTRY}" rw
    done
}

if armada_wrap setup_mounts "home folder and SD cards"; then
    function setup_mounts()
    {
        local STAGED
        # The APK as Steam names it, before a staged copy takes its place.
        ARMADA_APK="$(get_apk_path)" || true
        if is_app && STAGED="$(armada_stage_apk "$(get_apk_path)")"; then
            armada_log "running $(get_apk_path) from ${STAGED}"
            APP_PATH="${STAGED}"
        fi

        # Android leaves /data/media without write access for its owner, and Valve's setup_mounts
        # replaces the media/0 link in it on every launch: without this, every launch after the
        # first boot fails. Android sets the folder's permissions again when it boots.
        local MEDIA
        if declare -F data_mount_path >/dev/null; then
            MEDIA="$(data_mount_path)/media"
            if [[ -d "${MEDIA}" && ! -L "${MEDIA}" && -O "${MEDIA}" && ! -w "${MEDIA}" ]]; then
                chmod u+w "${MEDIA}"
            fi
        fi

        valve_setup_mounts "$@"

        if is_sysbake; then
            return 0
        fi
        if is_app; then
            armada_vulkan_mounts
        fi

        # Apps that turn a picked folder back into a file path only accept shared storage.
        local SHARED="$(readlink -f "$(data_mount_path)/media/0")"
        if [[ ! -d "${SHARED}" || "${SHARED}" == / ]]; then
            armada_log "no shared storage at $(data_mount_path)/media/0; skipping: home folder and SD cards"
            return 0
        fi
        rm -rf "${SHARED}/Home"
        ln -s "${HOME}" "${SHARED}/Home"
        if [[ -d "/run/media/${USER}" ]]; then
            rm -rf "${SHARED}/SD cards"
            ln -s "/run/media/${USER}" "${SHARED}/SD cards"
        fi
        armada_share_home
        podman_mount_entry_optional "/run/media/${USER}" "/run/media/${USER}" rw
    }
fi

# A relaunch can reuse the last run's prefix, and Valve appends to its launch script, so the app
# would start twice; Lepton then takes the first copy's death for the app exiting.
if armada_wrap generate_app_launch_rc "a fresh app launch script"; then
    function generate_app_launch_rc()
    {
        rm -f "$(prefix "${1:-}")/lepton_app_launch.rc"
        valve_generate_app_launch_rc "$@"
    }
fi

# Lepton's own grants at install leave All files access off, and turning it on in Android's Settings was
# not saved for the next launch. So it is set before every start, for apps that request it.
# Some apps only look for a second screen as they start, so they wait for it to be there, or to fail.
if armada_wrap run_app_commands "All files access and waiting for the second screen"; then
    function run_app_commands()
    {
        local APP="${1:-$(get_app_id)}"
        local OP=MANAGE_EXTERNAL_STORAGE
        printf '%s\n' "if dumpsys package ${APP} | grep -q android.permission.${OP}; then appops set --uid ${APP} ${OP} allow; fi"
        if armada_ext_display; then
            printf '%s\n' "timeout 10 sh -c 'until getprop dcl.second_screen | grep -q . || getprop init.svc.dcl_second_screen | grep -q stopped; do sleep 0.1; done'"
        fi
        valve_run_app_commands "$@"
    }
fi

# Valve clears the baked app after a run under 30 seconds, which drops its folder grants.
if armada_wrap clear_baked_app_data "keeping the baked app after an early exit"; then
    function clear_baked_app_data()
    {
        if [[ "${1:-}" == "early exit" ]]; then
            println "Keeping baked app data after an early exit"
            return 0
        fi
        valve_clear_baked_app_data "$@"
    }
fi

# Lepton 3 also clears the baked app when it removes the launch prefix, which is every exit.
if armada_wrap prepare_baked_data_for_removal "keeping the baked app between launches"; then
    function prepare_baked_data_for_removal()
    {
        if [[ "${FUNCNAME[1]:-}" != remove_prefix ]]; then
            valve_prepare_baked_data_for_removal "$@"
            return
        fi
        local DIR
        for DIR in "$(app_workdir)" "$(data_workdir)"; do
            if [[ -d "${DIR}" ]]; then
                chmod -R 700 "${DIR}"
                rm -rf "${DIR}"
            fi
        done
    }
fi

# Split APKs: base.apk plus the splits listed in .armada-apks beside it.
function get_app_apks()
{
    local APK_PATH="${1:-$(get_apk_path)}"
    local APK_DIR="$(dirname "${APK_PATH}")"
    if [[ "$(basename "${APK_PATH}")" != base.apk || ! -f "${APK_DIR}/.armada-apks" ]]; then
        printf '%s\n' "${APK_PATH}"
        return
    fi
    local NAMES=() FILES=() NAME
    mapfile -t NAMES < "${APK_DIR}/.armada-apks"
    [[ "${NAMES[0]:-}" == base.apk ]] || return 1
    for NAME in "${NAMES[@]}"; do
        [[ "${NAME}" =~ ^[A-Za-z0-9_.-]+\.apk$ && -f "${APK_DIR}/${NAME}" ]] || return 1
        FILES+=("${APK_DIR}/${NAME}")
    done
    printf '%s\n' "${FILES[@]}"
}

# Valve overlays the APK's whole folder onto /data/steam_app. A folder with mounts below it, like
# $HOME, can't be an overlay layer (armada-os/armada#691), and anything else beside the APK shows
# up inside the app. An APK that shares its folder gets one of its own, hardlinked where it can be.
# The folder is per launch context, so two shortcuts to the same app can run side by side.
function armada_stage_apk()
{
    local APK="$1" CONTEXT="${LEPTON_CONTEXT:-}" ENTRY NAME FILES=() STAGE
    local -A OWN=([steam_appid.txt]=1 [UECommandLine.txt]=1 [obb]=1 [.armada-apks]=1)
    [[ "${CONTEXT}" =~ ^[A-Za-z0-9_.-]+$ ]] || return 1
    mapfile -t FILES < <(get_app_apks "${APK}")
    [[ "${#FILES[@]}" -gt 0 ]] || return 1
    for ENTRY in "${FILES[@]}"; do
        OWN["${ENTRY##*/}"]=1
    done

    local SHARED=0
    while IFS= read -r -d '' ENTRY; do
        NAME="${ENTRY##*/}"
        if [[ -z "${OWN[${NAME}]:-}" ]]; then
            SHARED=1
            break
        fi
    done < <(find "${APK%/*}" -mindepth 1 -maxdepth 1 -print0)
    [[ "${SHARED}" == 1 ]] || return 1

    STAGE="${XDG_DATA_HOME:-${HOME}/.local/share}/lepton14-dcl/apks/${CONTEXT}"
    rm -rf "${STAGE}"
    mkdir -p "${STAGE}"
    for NAME in "${!OWN[@]}"; do
        ENTRY="${APK%/*}/${NAME}"
        [[ -e "${ENTRY}" ]] || continue
        cp -al "${ENTRY}" "${STAGE}/" 2>/dev/null || cp -a --reflink=auto "${ENTRY}" "${STAGE}/" || return 1
    done
    printf '%s\n' "${STAGE}/${APK##*/}"
}

if armada_wrap get_apk_path "split APKs"; then
    function get_apk_path()
    {
        if [[ -z "${APP_PATH}" && -f "${APP_DIR}/base.apk" ]]; then
            APP_PATH="${APP_DIR}/base.apk"
        fi
        valve_get_apk_path "$@"
    }
fi

# Every split carries the app's id, so Valve's search for the APK to mount as base.apk could settle
# on one of them. From armada-os/armada#1163.
if armada_wrap extract_app_id "split APKs"; then
    function extract_app_id()
    {
        local APK_PATH="${1:-$(get_apk_path)}"
        if [[ "$(basename "${APK_PATH}")" == base.apk || ! -f "$(dirname "${APK_PATH}")/.armada-apks" ]]; then
            valve_extract_app_id "$@"
        fi
    }
fi

# Valve's extractor misses a launcher entry that is an activity-alias, and Lepton then calls the APK
# malformed and exits.
if armada_wrap extract_app_activity "apps launched by an activity-alias"; then
    function extract_app_activity()
    {
        local ACTIVITY
        ACTIVITY="$(valve_extract_app_activity "$@")" || true
        if [[ -z "${ACTIVITY}" ]]; then
            ACTIVITY="$(python3 -I "${LEPTON_DIR}/launcher-alias.py" "${1:-$(get_apk_path)}")" ||
                armada_log "could not look for a launcher alias in ${1:-$(get_apk_path)}"
        fi
        printf '%s' "${ACTIVITY}"
    }

    # A launch reads everything from the APK at once instead.
    if armada_wrap load_apk_info "apps launched by an activity-alias"; then
        function load_apk_info()
        {
            valve_load_apk_info "$@"
            [[ -n "${APP_ACTIVITY}" ]] || APP_ACTIVITY="$(extract_app_activity "${APK_INFO_PATH}")"
        }
    fi
fi

if armada_wrap extract_app_hash "split APK change tracking"; then
    function extract_app_hash()
    {
        local APKS=()
        mapfile -t APKS < <(get_app_apks "${1:-$(get_apk_path)}")
        [[ "${#APKS[@]}" -gt 0 ]] || return 1
        if [[ "${#APKS[@]}" == 1 ]]; then
            valve_extract_app_hash "$@"
        else
            sha256sum "${APKS[@]}" | sha256sum | awk '{print $1}'
        fi
    }
fi

# Valve installs only base.apk; the package manager takes a split set's other APKs after it, from
# the folder Valve mounts at /data/steam_app. From armada-os/armada#1163.
if armada_wrap podman_attach "split APK installation"; then
    function podman_attach()
    {
        if [[ " $* " != *" pm install "*" /data/steam_app/base.apk " ]]; then
            valve_podman_attach "$@"
            return
        fi
        local APKS=()
        mapfile -t APKS < <(get_app_apks)
        if [[ "${#APKS[@]}" == 0 ]]; then
            armada_log "bad APK list beside $(get_apk_path)"
            return 1
        fi
        APKS=("${APKS[@]:1}")
        valve_podman_attach "$@" "${APKS[@]/#*\//\/data\/steam_app\/}"
    }
fi
