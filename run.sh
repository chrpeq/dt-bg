#!/bin/sh
# dtbg - controller for the dt-bg painter: per-output wallpaper visibility and
# colour gates, persisted across logins.
#
# Connected outputs are grouped into two roles: "int" (outputs whose xrandr
# name matches DTBG_INT_OUTPUTS, by default eDP*, the internal laptop panel)
# and "ext" (every other connected output). Each role has three gates:
# visibility, R/B swap (passed to the painter as -rb, which acts only at root
# depth 30) and inversion (-inv). One painter process runs per visible output.
#
# usage: run.sh [all|ext|int] [swap|inv] [on|off|toggle]
#        run.sh status | --status    persisted state and the painters on $DISPLAY
#        run.sh apply  | --apply     re-apply the persisted state (login autostart)
#        run.sh help   | --help
#
# A bare `run.sh` toggles visibility for all roles: if any role is shown, all
# are hidden; otherwise all are shown.
#
# Environment (defaults in brackets):
#   DTBG_IMAGE        wallpaper file [read from gsettings DTBG_SCHEMA picture-uri]
#   DTBG_SCHEMA       gsettings schema holding picture-uri [org.cinnamon.desktop.background]
#   DTBG_PAINTER      painter binary [dt-bg beside this script, else dt-bg on PATH]
#   DTBG_STATE        state file [${XDG_STATE_HOME:-~/.local/state}/dt-bg/state]
#   DTBG_LOG          painter stderr log [painter.log beside the state file]
#   DTBG_CACHE        decoded frame cache [${XDG_CACHE_HOME:-~/.cache}/dt-bg]
#   DTBG_INT_OUTPUTS  shell pattern for "int" output names [eDP*]
#
# Exit status: 0 success, 1 a painter could not be prepared or started,
# 2 usage error, 4 no X display.

set -u

ME=dtbg
STATE=${DTBG_STATE:-${XDG_STATE_HOME:-$HOME/.local/state}/dt-bg/state}
LOG=${DTBG_LOG:-${STATE%/*}/painter.log}
CACHE=${DTBG_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/dt-bg}
INT_OUTPUTS=${DTBG_INT_OUTPUTS:-eDP*}
SCHEMA=${DTBG_SCHEMA:-org.cinnamon.desktop.background}

err() { printf '%s: %s\n' "$ME" "$*" >&2; }

usage() {
    cat <<'EOF'
usage: dtbg [all|ext|int] [swap|inv] [on|off|toggle]
       dtbg status | --status      persisted state and the painters on $DISPLAY
       dtbg apply  | --apply       re-apply the persisted state
       dtbg help   | --help
EOF
}

# The directory this script lives in, resolved once; $0 may have no slash
# (`sh run.sh`, or `dtbg` found through PATH).
HERE=$(cd "$(dirname -- "$0")" && pwd)

find_painter() {
    if [ -n "${DTBG_PAINTER:-}" ]; then
        printf '%s\n' "$DTBG_PAINTER"
    elif [ -x "$HERE/dt-bg" ]; then
        printf '%s\n' "$HERE/dt-bg"
    else
        command -v dt-bg || printf 'dt-bg\n'
    fi
}
PAINTER_NAME=$(find_painter)

# ---- state: defaults, overridden by the state file ----
# The state file is parsed, never sourced: only known keys with on/off values
# are accepted, so a writable state file cannot run commands.
EXT=on INT=on EXT_SWAP=off INT_SWAP=off EXT_INV=off INT_INV=off

load_state() {
    [ -f "$STATE" ] || return 0
    n=0
    while IFS= read -r line || [ -n "$line" ]; do
        n=$((n + 1))
        case "$line" in ''|'#'*) continue ;; esac
        key=${line%%=*} val=${line#*=}
        case "$val" in on|off) ;; *) key=invalid ;; esac
        case "$key" in
            EXT) EXT=$val ;;
            INT) INT=$val ;;
            EXT_SWAP) EXT_SWAP=$val ;;
            INT_SWAP) INT_SWAP=$val ;;
            EXT_INV) EXT_INV=$val ;;
            INT_INV) INT_INV=$val ;;
            *) err "ignoring line $n of $STATE (expected KEY=on|off)" ;;
        esac
    done <"$STATE"
}

save_state() {
    mkdir -p "${STATE%/*}" || return 1
    printf 'EXT=%s\nINT=%s\nEXT_SWAP=%s\nINT_SWAP=%s\nEXT_INV=%s\nINT_INV=%s\n' \
        "$EXT" "$INT" "$EXT_SWAP" "$INT_SWAP" "$EXT_INV" "$INT_INV" >"$STATE.new" &&
        mv -f "$STATE.new" "$STATE"
}

flip() { if [ "$1" = on ]; then echo off; else echo on; fi; }

role_of_name() {
    # shellcheck disable=SC2254 # the pattern is meant to glob
    case "$1" in $INT_OUTPUTS) echo int ;; *) echo ext ;; esac
}

need_display() {
    if [ -z "${DISPLAY:-}" ]; then
        err "no X display: DISPLAY is not set"
        exit 4
    fi
    if ! xrandr >/dev/null 2>&1; then
        err "cannot query outputs on X display $DISPLAY (xrandr failed)"
        exit 4
    fi
}

# connected, active outputs: one "NAME WxH+X+Y" per line
outputs() {
    xrandr | sed -n -E 's/^([^ ]+) connected (primary )?([0-9]+x[0-9]+\+-?[0-9]+\+-?[0-9]+).*/\1 \3/p'
}

# painter windows on this display: one "WINDOW PID ROLE GEOMETRY" per line.
# Windows are found by name and identified by the _DT_BG_ROLE and _NET_WM_PID
# properties the painter sets, so a painter is found even after its output
# moved or was disconnected.
painters() {
    xwininfo -root -tree 2>/dev/null | awk '$2 == "\"dt-bg\":" { print $1, $(NF-1) }' |
    while read -r win geo; do
        pid=$(xprop -id "$win" _NET_WM_PID 2>/dev/null | sed -n 's/.* = //p')
        role=$(xprop -id "$win" _DT_BG_ROLE 2>/dev/null | sed -n 's/.* = "\(.*\)"$/\1/p')
        printf '%s %s %s %s\n' "$win" "${pid:--}" "${role:--}" "$geo"
    done
}

# True when PID is a running process whose command name is the configured
# painter's: _NET_WM_PID is set by the client and is not trusted on its own.
# ps reports comm truncated (15 characters on Linux), so compare both forms.
is_painter_pid() {
    case "$1" in ''|-|*[!0-9]*) return 1 ;; esac
    comm=$(ps -o comm= -p "$1" 2>/dev/null) || return 1
    want=${PAINTER_NAME##*/}
    [ "$comm" = "$want" ] || [ "$comm" = "$(printf '%.15s' "$want")" ]
}

# painter windows of ROLE whose owning process is still alive
live_painters() {
    painters | while read -r win pid role geo; do
        [ "$role" = "$1" ] || continue
        is_painter_pid "$pid" && printf '%s %s %s %s\n' "$win" "$pid" "$role" "$geo"
    done
}

# Stops the painters of one role: a live painter is signalled and its window
# goes with it; a window whose process is gone (painted with -exit) is held by
# the server alone, so it is destroyed with xkill. The wait only counts live
# painters, so a stale window never stalls the controller.
kill_role() {
    painters | while read -r win pid role geo; do
        [ "$role" = "$1" ] || continue
        if is_painter_pid "$pid"; then kill "$pid" 2>/dev/null
        else xkill -id "$win" >/dev/null 2>&1; fi
    done
    i=0
    while [ "$i" -lt 50 ] && [ -n "$(live_painters "$1")" ]; do
        sleep 0.1
        i=$((i + 1))
    done
}

wallpaper_source() {
    if [ -n "${DTBG_IMAGE:-}" ]; then
        printf '%s\n' "$DTBG_IMAGE"
        return 0
    fi
    if ! command -v gsettings >/dev/null 2>&1; then
        err "DTBG_IMAGE is not set and gsettings is not available"
        return 1
    fi
    if ! uri=$(gsettings get "$SCHEMA" picture-uri 2>/dev/null); then
        err "cannot read $SCHEMA picture-uri; set DTBG_IMAGE"
        return 1
    fi
    uri=${uri#\'} uri=${uri%\'}
    case "$uri" in
        file://*) ;;
        *) err "picture-uri is not a local file URI: $uri"; return 1 ;;
    esac
    percent_decode "${uri#file://}"
}

# Decodes %XX escapes byte by byte: each hex pair becomes a \0ddd octal escape
# for printf %b, which POSIX printf does provide. Everything else passes through.
percent_decode() {
    s=$1 out=""
    while [ -n "$s" ]; do
        case "$s" in
            %[0-9A-Fa-f][0-9A-Fa-f]*)
                hex=${s#%} hex=${hex%"${hex#??}"}
                out=$out$(printf '%b' "\\0$(printf '%03o' "0x$hex")")
                s=${s#???} ;;
            *)
                out=$out${s%"${s#?}"}
                s=${s#?} ;;
        esac
    done
    printf '%s\n' "$out"
}

magick_cmd() {
    if command -v magick >/dev/null 2>&1; then echo magick; else echo convert; fi
}

# Decodes the wallpaper once per output size. The cache key includes a
# checksum of the source path, so two images with the same file name in
# different folders never share a frame; a frame older than its source is
# rebuilt. Prints the frame path.
frame_for() {
    src=$1 w=$2 h=$3
    key=$(printf '%s' "$src" | cksum | cut -d' ' -f1)
    frame="$CACHE/$key-${src##*/}-${w}x${h}.rgb8"
    if [ ! -f "$frame" ] || [ -n "$(find "$src" -prune -newer "$frame")" ]; then
        mkdir -p "$CACHE" || return 1
        if ! "$(magick_cmd)" "$src" -resize "${w}x${h}!" -depth 8 "rgb:$frame.new" 2>>"$LOG"; then
            err "cannot decode $src (ImageMagick failed; see $LOG)"
            return 1
        fi
        mv -f "$frame.new" "$frame" || return 1
    fi
    printf '%s\n' "$frame"
}

# Prepares every frame for a role before its running painters are stopped, so
# a missing or undecodable wallpaper is reported and the current wallpaper
# stays up instead of the desktop going black.
apply_role() {
    role=$1
    if [ "$role" = int ]; then vis=$INT swap=$INT_SWAP inv=$INT_INV
    else vis=$EXT swap=$EXT_SWAP inv=$EXT_INV; fi

    if [ "$vis" = off ]; then
        kill_role "$role"
        return 0
    fi

    src=$(wallpaper_source) || return 1
    if [ ! -f "$src" ] || [ ! -r "$src" ]; then
        err "wallpaper $src is not a readable file; $role painters left unchanged"
        return 1
    fi
    plan=$(outputs | while read -r name geo; do
        [ "$(role_of_name "$name")" = "$role" ] || continue
        w=${geo%%x*} rest=${geo#*x}
        h=${rest%%+*} rest=${rest#*+}
        x=${rest%%+*} y=${rest#*+}
        frame=$(frame_for "$src" "$w" "$h") || exit 1
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$name" "$w" "$h" "$x" "$y" "$frame"
    done) || { err "$role painters left unchanged"; return 1; }

    kill_role "$role"
    [ -n "$plan" ] || return 0

    flags="-role $role"
    [ "$swap" = on ] && flags="$flags -rb"
    [ "$inv" = on ] && flags="$flags -inv"
    mkdir -p "${LOG%/*}" || return 1
    started=0
    tab=$(printf '\t')
    while IFS=$tab read -r name w h x y frame; do
        # detached into its own session so closing a terminal does not end it
        # shellcheck disable=SC2086 # flags is a word list
        setsid "$PAINTER_NAME" "$frame" "$w" "$h" "$x" "$y" $flags >>"$LOG" 2>&1 </dev/null &
        started=$((started + 1))
    done <<EOF
$plan
EOF
    i=0
    while [ "$i" -lt 50 ]; do
        n=$(live_painters "$role" | wc -l)
        [ "$n" -ge "$started" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
    err "$role: $n of $started painters started; last log lines from $LOG:"
    tail -n 3 "$LOG" >&2
    return 1
}

show_status() {
    if [ -f "$STATE" ]; then echo "state file: $STATE"
    else echo "state file: $STATE (absent; defaults shown)"; fi
    echo "ext:                  $EXT  swap=$EXT_SWAP  inv=$EXT_INV"
    echo "int ($INT_OUTPUTS): $INT  swap=$INT_SWAP  inv=$INT_INV"
    if [ -z "${DISPLAY:-}" ]; then
        echo "painters: unknown (DISPLAY is not set)"
        return 0
    fi
    echo "painters on $DISPLAY:"
    list=$(painters)
    if [ -z "$list" ]; then
        echo "  none"
    else
        printf '%s\n' "$list" | while read -r win pid role geo; do
            if [ "$pid" = - ]; then note="  (no _NET_WM_PID: not a dt-bg painter)"
            elif ps -p "$pid" >/dev/null 2>&1; then note=""
            else note="  (no such process: retained with -exit)"; fi
            echo "  window $win  pid $pid  role $role  $geo$note"
        done
    fi
}

# ---- argument grammar ----
load_state

TARGET=all GATE=vis ACTION=""
case "${1:-}" in
    status|--status) show_status; exit 0 ;;
    apply|--apply)
        need_display
        rc=0
        apply_role ext || rc=1
        apply_role int || rc=1
        exit "$rc" ;;
    help|--help|-h) usage; exit 0 ;;
    ext|int|all) TARGET=$1; shift ;;
esac
case "${1:-}" in swap|inv) GATE=$1; shift ;; esac
case "${1:-}" in on|off|toggle) ACTION=$1; shift ;; esac
if [ $# -gt 0 ]; then
    err "unexpected argument: $1"
    usage >&2
    exit 2
fi
[ -n "$ACTION" ] || ACTION=toggle
need_display

ROLES=$TARGET
[ "$TARGET" = all ] && ROLES="ext int"

# all-toggle visibility: any role shown -> all hidden; else all shown
if [ "$GATE" = vis ] && [ "$ACTION" = toggle ] && [ "$TARGET" = all ]; then
    if [ "$EXT" = on ] || [ "$INT" = on ]; then ACTION=off; else ACTION=on; fi
fi

# next CURRENT: the gate's new value under $ACTION
next() { if [ "$ACTION" = toggle ]; then flip "$1"; else echo "$ACTION"; fi; }

for R in $ROLES; do
    case "$GATE.$R" in
        vis.int) INT=$(next "$INT") ;;            vis.ext) EXT=$(next "$EXT") ;;
        swap.int) INT_SWAP=$(next "$INT_SWAP") ;; swap.ext) EXT_SWAP=$(next "$EXT_SWAP") ;;
        inv.int) INT_INV=$(next "$INT_INV") ;;    inv.ext) EXT_INV=$(next "$EXT_INV") ;;
    esac
done
save_state || { err "cannot write $STATE"; exit 1; }

rc=0
for R in $ROLES; do
    apply_role "$R" || rc=1
done
exit "$rc"
