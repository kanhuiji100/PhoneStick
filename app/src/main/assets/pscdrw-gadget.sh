#!/system/bin/sh

# This function is added alongside the Android USB functions already configured.
# The ROM's USB property and every Android-owned configuration link are left alone.
state=/dev/phonestick-cdrw
instance=phonestick-cdrw
ffs=$state/ffs
umask 077

fail() { echo "$*" >&2; exit 2; }

is_mounted() {
    awk -v path="$ffs" -v name="$instance" '$1 == name && $2 == path && $3 == "functionfs" { found=1 } END { exit !found }' /proc/mounts
}

process_start() {
    # The numeric field following the process name is relative to its trailing ')'.
    awk '{ sub(/^.*\) /, ""); print $20; exit }' "/proc/$1/stat" 2>/dev/null
}

owned_pid() {
    read -r pid started < "$state/pid" 2>/dev/null || return 1
    case "$pid" in ''|*[!0-9]*) return 1 ;; esac
    [ "$pid" -gt 1 ] && [ -n "$started" ] || return 1
    executable=$(readlink "/proc/$pid/exe") || return 1
    case "$executable" in */pscdrw|*/pscdrw' (deleted)') ;; *) return 1 ;; esac
    [ "$(process_start "$pid")" = "$started" ]
}

read_state() {
    [ -f "$state/config" ] || return 1
    IFS= read -r config < "$state/config" || return 2
    IFS= read -r previous < "$state/udc" || return 2
    gadget=${config%/configs/*}
    [ "$gadget" != "$config" ] || return 2
    function=$gadget/functions/ffs.$instance
    link=$config/ffs.$instance
}

status() {
    read_state
    case "$?" in 1) return 1 ;; 2) echo 'Invalid CD-RW runtime state' >&2; return 2 ;; esac
    if [ "$(readlink -f "$link")" = "$function" ] && [ -s "$state/image" ] && [ -f "$state/ready" ] &&
        [ -n "$(cat "$gadget/UDC" 2>/dev/null)" ] && owned_pid; then
        cat "$state/image" || return 2
    else
        echo 'The CD-RW USB configuration was interrupted. Unmount it to restore the USB connection.' >&2
        return 2
    fi
}

cleanup() {
    read_state
    case "$?" in 1) return 0 ;; 2) echo 'Invalid CD-RW runtime state' >&2; return 2 ;; esac
    if [ -d "$gadget" ]; then
        current=$(cat "$gadget/UDC") || return 2
        if [ -L "$link" ]; then
            if [ "$(readlink -f "$link")" != "$function" ]; then
                echo 'The CD-RW configuration link has an unexpected target' >&2
                return 2
            fi
            if [ -n "$current" ]; then
                touch "$state/rebind" || return 2
                printf '\n' > "$gadget/UDC" || return 2
            fi
            rm -- "$link" || return 2
        fi
        # Only restore a binding that the current operation changed. A ROM USB
        # mode change may have removed the link while we were serving the disc.
        if [ -f "$state/rebind" ] && [ -n "$previous" ] &&
            [ -z "$(cat "$gadget/UDC")" ]; then
            printf '%s\n' "$previous" > "$gadget/UDC" || return 2
        fi
    fi
    if owned_pid; then
        kill -TERM "$pid"
        countdown=50
        while owned_pid && [ "$countdown" -gt 0 ]; do
            sleep 0.1
            countdown=$((countdown - 1))
        done
        if owned_pid; then
            echo 'Timed out flushing the CD-RW image' >&2
            return 2
        fi
    fi
    if is_mounted; then umount "$ffs" || return 2; fi
    if [ -d "$function" ]; then rmdir "$function" || return 2; fi
    rm -f -- "$state/config" "$state/udc" "$state/rebind" "$state/pid" "$state/ready" "$state/image"
}

start() {
    daemon=$1
    image=$2
    [ -x "$daemon" ] && [ -f "$image" ] || fail 'CD-RW executable or image is missing'
    case "$image" in *'
'*) fail 'The CD-RW image path contains a newline' ;; esac
    cleanup || fail 'Could not detach the previous CD-RW function'
    root=$(awk '$3 == "configfs" { print $2; exit }' /proc/mounts)/usb_gadget
    [ -d "$root" ] || fail 'USB gadget ConfigFS is unavailable'
    controller=
    previous=
    gadget=
    for candidate in "$root"/*/UDC; do
        [ -f "$candidate" ] || continue
        controller=$(cat "$candidate") || continue
        if [ -n "$controller" ]; then
            gadget=${candidate%/UDC}
            previous=$controller
            break
        fi
    done
    if [ -z "$gadget" ]; then
        gadget=$root/g1
        [ -f "$gadget/UDC" ] || fail 'No Android USB gadget configuration found'
        for udc in /sys/class/udc/*; do
            [ -e "$udc" ] || continue
            controller=${udc##*/}
            break
        done
    fi
    [ -n "$controller" ] || fail 'No USB device controller found'
    config=
    for candidate in "$gadget"/configs/*; do
        [ -d "$candidate" ] || continue
        [ -z "$config" ] || fail 'The Android USB gadget has multiple configurations'
        config=$candidate
    done
    [ -n "$config" ] || fail 'No active Android USB gadget configuration found'
    for entry in "$config"/*; do
        [ -L "$entry" ] || continue
        case "$(readlink "$entry")" in */mass_storage.*) fail 'Detach the current USB storage image first' ;; esac
    done

    function=$gadget/functions/ffs.$instance
    link=$config/ffs.$instance
    # Store enough state to undo a partially completed setup on the next invocation.
    printf '%s\n' "$previous" > "$state/udc" || fail 'Cannot save USB controller state'
    printf '%s\n' "$config" > "$state/config" || fail 'Cannot save USB configuration'
    if ! attach "$daemon" "$image"; then
        if [ -s "$state/log" ]; then cat "$state/log" >&2; fi
        cleanup || echo 'USB configuration restoration failed; retry unmounting' >&2
        fail 'Could not attach the CD-RW FunctionFS interface'
    fi
}

attach() {
    mkdir -p "$ffs" && mkdir "$function" || return 1
    mount -t functionfs "$instance" "$ffs" || return 1
    printf '%s\n' "$2" > "$state/image" || return 1
    nohup "$1" serve "$2" "$ffs" "$state/ready" </dev/null >"$state/log" 2>&1 9>&- &
    pid=$!
    started=$(process_start "$pid")
    [ -n "$started" ] && printf '%s %s\n' "$pid" "$started" > "$state/pid" || return 1
    countdown=50
    while [ ! -f "$state/ready" ] && kill -0 "$pid" 2>/dev/null && [ "$countdown" -gt 0 ]; do
        sleep 0.1
        countdown=$((countdown - 1))
    done
    [ -f "$state/ready" ] && owned_pid || return 1
    # Some vendor implementations reject absolute symlink targets in ConfigFS.
    # Linking pre-unbind works where the vendor gates configuration mutations.
    relative=${link#"$gadget/"}
    if (cd "$gadget" && ln -s "functions/ffs.$instance" "$relative") 2>/dev/null; then
        linked=1
    else
        linked=0
    fi
    if [ -n "$previous" ]; then
        touch "$state/rebind" || return 1
        printf '\n' > "$gadget/UDC" || return 1
    fi
    if [ "$linked" -eq 0 ]; then
        (cd "$gadget" && ln -s "functions/ffs.$instance" "$relative") || return 1
    fi
    printf '%s\n' "$controller" > "$gadget/UDC" || return 1
    [ "$(cat "$gadget/UDC")" = "$controller" ] && owned_pid || return 1
    rm -f -- "$state/rebind"
}

[ "$(id -u)" = 0 ] || fail 'Root access is required for USB CD-RW'
# Magisk may launch root shells in the app's mount namespace. The FunctionFS
# mount must be reachable from later invocations, including after app restart.
if [ "$1" != status ] && [ "$(readlink /proc/self/ns/mnt)" != "$(readlink /proc/1/ns/mnt)" ]; then
    command -v nsenter >/dev/null 2>&1 || fail 'USB CD-RW requires access to the global mount namespace'
    exec nsenter -t 1 -m /system/bin/sh "$0" "$@"
fi
case "$1" in
    status)
        [ -e "$state/lock" ] || exit 1
        exec 9<"$state/lock" || fail 'Cannot open the CD-RW configuration lock'
        flock -s 9 9>&9 || fail 'Cannot lock the CD-RW configuration'
        status
        exit "$?"
        ;;
    start|stop)
        mkdir -p "$state" || fail 'Cannot open the CD-RW runtime directory'
        exec 9>"$state/lock" || fail 'Cannot open the CD-RW configuration lock'
        flock -x 9 9>&9 || fail 'Cannot lock the CD-RW configuration'
        if [ "$1" = start ]; then
            [ "$#" = 3 ] || fail 'Expected the executable and CD-RW image paths'
            start "$2" "$3"
        else
            cleanup || fail 'Could not detach the CD-RW interface'
        fi
        ;;
    *) fail 'Usage: pscdrw-gadget.sh start <pscdrw> <image.cdr> | stop | status' ;;
esac
