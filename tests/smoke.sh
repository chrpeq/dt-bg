#!/bin/sh
# Smoke test for dt-bg and its controller, run against private Xvfb servers.
#
# It never uses the caller's display: DISPLAY is replaced by a private Xvfb
# display (DTBG_TEST_DISPLAY, default :97) for every X command, and the run
# refuses to start if that display is already in use or equals the caller's.
#
# Environment:
#   DTBG_TEST_DISPLAY  private display to start Xvfb on [:97]
#   DTBG_TEST_DEPTHS   root depths to test [30 24 16 8]; 8 is PseudoColor and
#                      must be refused by the painter
#   DTBG_TEST_DIR      work directory [new mktemp directory]; kept afterwards
#
# Requires Xvfb, xrandr, xwininfo, xprop, ImageMagick and the binaries built
# by `make` (dt-bg, tests/xprobe).
#
# shellcheck disable=SC2016 # sh -c scripts expand their own positional parameters

set -u

HERE=$(cd "$(dirname -- "$0")" && pwd)
TOP=${HERE%/tests}
PAINTER=$TOP/dt-bg
PROBE=$HERE/xprobe
CTL=$TOP/run.sh
TEST_DISPLAY=${DTBG_TEST_DISPLAY:-:97}
DEPTHS=${DTBG_TEST_DEPTHS:-30 24 16 8}
WORK=${DTBG_TEST_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/dt-bg-test.XXXXXX")}
SCREEN=320x240

PASS=0 FAIL=0 XPID=""

ok()  { PASS=$((PASS + 1)); echo "ok   $*"; }
bad() { FAIL=$((FAIL + 1)); echo "FAIL $*"; }

# check NAME COMMAND...: pass when COMMAND exits 0
check() {
    name=$1; shift
    if out=$("$@" 2>&1); then ok "$name"; else bad "$name"; fi
    [ -n "$out" ] && printf '%s\n' "$out" | sed 's/^/       /'
    return 0
}

# expect NAME CODE PATTERN COMMAND...: pass when COMMAND exits CODE and its
# stderr matches PATTERN (extended regular expression)
expect() {
    name=$1 want=$2 pattern=$3; shift 3
    "$@" >"$WORK/out" 2>"$WORK/err"
    got=$?
    if [ "$got" -eq "$want" ] && grep -Eq "$pattern" "$WORK/err"; then
        ok "$name (exit $got)"
    else
        bad "$name (exit $got, wanted $want and stderr matching /$pattern/)"
    fi
    sed 's/^/       /' "$WORK/err"
}

for tool in Xvfb xrandr xwininfo xprop xkill setsid; do
    command -v "$tool" >/dev/null 2>&1 || { echo "smoke: $tool is required" >&2; exit 2; }
done
command -v magick >/dev/null 2>&1 || command -v convert >/dev/null 2>&1 ||
    { echo "smoke: ImageMagick (magick or convert) is required" >&2; exit 2; }
for bin in "$PAINTER" "$PROBE"; do
    [ -x "$bin" ] || { echo "smoke: $bin is missing; run make first" >&2; exit 2; }
done
case "$TEST_DISPLAY" in
    :[0-9]*) ;;
    *) echo "smoke: DTBG_TEST_DISPLAY must look like :97" >&2; exit 2 ;;
esac
if [ "$TEST_DISPLAY" = "${DISPLAY:-}" ]; then
    echo "smoke: DTBG_TEST_DISPLAY equals the current DISPLAY; refusing to test on it" >&2
    exit 2
fi
if [ -e "/tmp/.X${TEST_DISPLAY#:}-lock" ]; then
    echo "smoke: display $TEST_DISPLAY is in use; set DTBG_TEST_DISPLAY to a free one" >&2
    exit 2
fi
mkdir -p "$WORK" || exit 2

export DISPLAY="$TEST_DISPLAY"
export DTBG_STATE="$WORK/state/state"
export DTBG_CACHE="$WORK/cache"
export DTBG_PAINTER="$PAINTER"
unset DTBG_IMAGE DTBG_INT_OUTPUTS DTBG_LOG

stop_xvfb() {
    if [ -n "$XPID" ]; then
        kill "$XPID" 2>/dev/null
        wait "$XPID" 2>/dev/null
        XPID=""
    fi
}
trap stop_xvfb EXIT
trap 'exit 130' INT TERM

start_xvfb() {
    Xvfb "$TEST_DISPLAY" -screen 0 "${SCREEN}x$1" -nolisten tcp -noreset >"$WORK/xvfb-$1.log" 2>&1 &
    XPID=$!
    i=0
    while [ "$i" -lt 50 ]; do
        "$PROBE" info >/dev/null 2>&1 && return 0
        sleep 0.1
        i=$((i + 1))
    done
    echo "smoke: Xvfb did not start at depth $1:" >&2
    cat "$WORK/xvfb-$1.log" >&2
    stop_xvfb
    return 1
}

# waits for a painter window of ROLE and prints its id
wait_window() {
    i=0
    while [ "$i" -lt 50 ]; do
        w=$("$PROBE" find "$1" | head -n 1)
        [ -n "$w" ] && { echo "$w"; return 0; }
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

# the controller runs through sh, so it works without an executable bit
ctl() { sh "$CTL" "$@"; }

# status_has PATTERN...: prints `run.sh --status` and passes when every
# extended regular expression matches one of its lines
status_has() {
    status=$(ctl --status) || return 1
    printf '%s\n' "$status"
    for pattern in "$@"; do
        printf '%s\n' "$status" | grep -Eq -- "$pattern" || { echo "no line matches /$pattern/"; return 1; }
    done
}

# waits up to 5 s until no painter window of ROLE remains
no_window() {
    i=0
    while [ -n "$("$PROBE" find "$1")" ]; do
        [ "$i" -ge 50 ] && return 1
        sleep 0.1
        i=$((i + 1))
    done
}

window_count() { "$PROBE" find | wc -l; }
same_count() { [ "$(window_count)" -eq "$1" ]; }

FRAME=$WORK/frame-160x120.rgb8
"$PROBE" mkframe "$FRAME" 160 120 || exit 2

painter_cases() {
    depth=$1
    "$PAINTER" "$FRAME" 160 120 40 30 -role t >>"$WORK/painter.log" 2>&1 &
    pid=$!
    if win=$(wait_window t); then
        ok "d$depth: painter maps a dt-bg window ($win)"
        check "d$depth: desktop-type, click-through window shows every frame pixel" \
            "$PROBE" verify "$win" "$FRAME"
        kill -STOP "$pid"
        "$PROBE" cover "$win" >/dev/null
        check "d$depth: server repaints from the pixmap while the painter is stopped" \
            "$PROBE" verify "$win" "$FRAME"
        kill -CONT "$pid"
        check "d$depth: stacking watcher" "$PROBE" watch "$win"
    else
        bad "d$depth: painter maps a dt-bg window"
    fi
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    check "d$depth: window disappears with the painter" no_window t

    if [ "$depth" -eq 30 ]; then rb_flag=-rb; rb_note="exchanged at depth 30"
    else rb_flag=""; rb_note="inert at depth $depth"; fi
    "$PAINTER" "$FRAME" 160 120 -rb -inv -role t >>"$WORK/painter.log" 2>&1 &
    pid=$!
    if win=$(wait_window t); then
        # shellcheck disable=SC2086 # rb_flag is empty or one word
        check "d$depth: -inv inverts, -rb $rb_note" "$PROBE" verify "$win" "$FRAME" $rb_flag -inv
        if [ "$depth" -eq 30 ]; then
            if "$PROBE" verify "$win" "$FRAME" -inv >/dev/null; then
                bad "d$depth: verifier detects the R/B exchange (negative control)"
            else
                ok "d$depth: verifier detects the R/B exchange (negative control)"
            fi
        fi
    else
        bad "d$depth: painter with -rb -inv maps a window"
    fi
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null

    "$PAINTER" "$FRAME" 160 120 150 110 -exit -role keep >>"$WORK/painter.log" 2>&1
    rc=$?
    if [ "$rc" -eq 0 ] && win=$(wait_window keep); then
        ok "d$depth: -exit returns 0 and leaves the window in the server"
        check "d$depth: retained window keeps its pixels" "$PROBE" verify "$win" "$FRAME"
    else
        bad "d$depth: -exit returns 0 and leaves the window in the server (exit $rc)"
    fi
}

failure_cases() {
    before=$(window_count)
    expect "no DISPLAY: painter exits 4 with a message" 4 'DISPLAY is not set' \
        env -u DISPLAY "$PAINTER" "$FRAME" 160 120
    expect "no DISPLAY: controller exits 4 with a message" 4 'DISPLAY is not set' \
        env -u DISPLAY sh "$CTL" ext on
    expect "missing frame is reported" 3 "cannot open frame $WORK/missing.rgb8: No such file" \
        "$PAINTER" "$WORK/missing.rgb8" 160 120
    check "missing frame: no window painted" same_count "$before"
    expect "directory as frame is reported" 3 'is not a regular file' "$PAINTER" "$WORK" 160 120
    head -c 1000 "$FRAME" >"$WORK/short.rgb8"
    expect "wrong-size frame is reported" 3 'is 1000 bytes; 160x120 RGB8 needs 57600' \
        "$PAINTER" "$WORK/short.rgb8" 160 120
    check "bad frames: no window painted" same_count "$before"
    expect "bad geometry is a usage error" 2 'bad geometry' "$PAINTER" "$FRAME" 0 120
    expect "unknown option is a usage error" 2 'unknown option -bogus' "$PAINTER" "$FRAME" 160 120 -bogus
}

controller_cases() {
    wall=$WORK/wall.ppm frame=""
    { printf 'P6\n160 120\n255\n'; cat "$FRAME"; } >"$wall"
    export DTBG_IMAGE="$wall"

    check "status with no state file shows defaults" \
        status_has 'absent; defaults shown' '^ext: +on +swap=off' '^int .*: on +swap=off' \
        "^painters on $TEST_DISPLAY:\$"
    check "ext on starts an ext painter" ctl ext on
    if win=$(wait_window ext); then
        for frame in "$DTBG_CACHE"/*-wall.ppm-320x240.rgb8; do break; done
        check "ext painter shows the decoded wallpaper" "$PROBE" verify "$win" "$frame"
    else
        bad "ext painter window exists"
    fi
    check "status reports persisted state and the live ext painter" \
        status_has '^state file: [^ ]+$' '^ext: +on' "window $win  pid [0-9]+  role ext  320x240\\+0\\+0" \
        'role keep  160x120\+150\+110  \(no such process'
    check "state file holds EXT=on" grep -qx 'EXT=on' "$DTBG_STATE"

    # output now classified as int: the ext painter must still be found and stopped
    export DTBG_INT_OUTPUTS=screen
    check "ext off stops an ext painter whose output changed role" ctl ext off
    check "no ext painter remains" no_window ext
    check "int swap on starts an int painter with -rb" ctl int swap on
    if win=$(wait_window int); then
        check "int painter shows R/B exchanged at depth 30" "$PROBE" verify "$win" "$frame" -rb
    else
        bad "int painter window exists"
    fi
    check "status reports int swap=on and the live int painter" \
        status_has '^int \(screen\): on +swap=on' '^ext: +off' 'role int  320x240'
    check "state file holds INT_SWAP=on" grep -qx 'INT_SWAP=on' "$DTBG_STATE"

    pid=$(ctl --status | sed -n 's/.*pid \([0-9]*\)  role int.*/\1/p')
    kill "$pid" 2>/dev/null
    check "painter killed outside the controller is gone" no_window int
    check "apply restores the persisted int painter" ctl --apply
    check "int painter is back after apply" wait_window int

    DTBG_IMAGE=$WORK/no-such-wallpaper.png
    expect "unreadable wallpaper is reported" 1 "no-such-wallpaper.png is not a readable file" ctl --apply
    win=$(wait_window int)
    check "unreadable wallpaper: previous painter kept, not painted black" "$PROBE" verify "$win" "$frame" -rb
    printf 'not an image\n' >"$WORK/garbage.png"
    DTBG_IMAGE=$WORK/garbage.png
    expect "undecodable wallpaper is reported" 1 "cannot decode .*garbage.png" ctl --apply
    check "undecodable wallpaper: previous painter kept" "$PROBE" verify "$win" "$frame" -rb
    DTBG_IMAGE=$wall

    check "bare toggle hides every role" ctl
    check "no ext or int painter after the all-toggle" \
        sh -c '[ -z "$("$1" find ext)$("$1" find int)" ]' sh "$PROBE"
    check "state after all-toggle is EXT=off INT=off" sh -c \
        'grep -qx EXT=off "$1" && grep -qx INT=off "$1"' sh "$DTBG_STATE"
    expect "unknown argument is a usage error" 2 'unexpected argument: bogus' ctl int bogus

    # a role-tagged window whose painter exited (-exit) must not stall the
    # controller for its 5 s wait, and must be removed with the role
    "$PAINTER" "$FRAME" 160 120 -exit -role ext >>"$WORK/painter.log" 2>&1
    t0=$(date +%s)
    check "ext off with a retained ext window succeeds" ctl ext off
    check "ext off with a retained ext window took under 3 s" \
        sh -c '[ $(( $(date +%s) - $1 )) -lt 3 ]' sh "$t0"
    check "retained ext window is destroyed with its role" no_window ext

    # the painter path is configurable, so the stop check must follow the
    # configured name rather than a hardcoded dt-bg
    unset DTBG_INT_OUTPUTS # the Xvfb output is in the ext role again
    cp "$PAINTER" "$WORK/dt-bg-alt"
    check "renamed painter (DTBG_PAINTER) starts" env DTBG_PAINTER="$WORK/dt-bg-alt" sh "$CTL" ext on
    pid=$(ctl --status | sed -n 's/.*pid \([0-9]*\)  role ext.*/\1/p')
    check "renamed painter runs under its own name" sh -c '[ "$(ps -o comm= -p "$1")" = dt-bg-alt ]' sh "$pid"
    check "renamed painter is stopped by ext off" env DTBG_PAINTER="$WORK/dt-bg-alt" sh "$CTL" ext off
    check "no ext painter remains after stopping the renamed painter" no_window ext

    # default painter lookup: dt-bg beside the controller, with $0 having no
    # slash (sh run.sh from the source tree)
    check "painter beside the controller is found when \$0 has no slash" \
        env -u DTBG_PAINTER sh -c 'cd "$1" && sh run.sh ext on' sh "$TOP"
    pid=$(ctl --status | sed -n 's/.*pid \([0-9]*\)  role ext.*/\1/p')
    check "that painter is the one beside the controller" \
        sh -c 'case "$(ps -o args= -p "$1")" in "$2 "*) ;; *) exit 1 ;; esac' sh "$pid" "$PAINTER"
    check "ext off after the default lookup" ctl ext off

    # wallpaper from gsettings: a stand-in gsettings answers with a file URI
    # whose path needs percent-decoding
    mkdir -p "$WORK/bin" "$WORK/with space"
    cp "$wall" "$WORK/with space/wall.ppm"
    cat >"$WORK/bin/gsettings" <<EOF
#!/bin/sh
printf "'file://%s/with%%20space/wall.ppm'\n" "$WORK"
EOF
    chmod 0755 "$WORK/bin/gsettings"
    check "wallpaper read from gsettings picture-uri with a %20 in the path" \
        env -u DTBG_IMAGE PATH="$WORK/bin:$PATH" sh "$CTL" ext on
    if win=$(wait_window ext); then
        check "gsettings wallpaper is painted" "$PROBE" verify "$win" "$frame"
    else
        bad "gsettings wallpaper painter window exists"
    fi
    check "ext off after the gsettings case" ctl ext off

    printf 'EXT=on\nINT=$(touch %s/injected)\n' "$WORK" >"$DTBG_STATE"
    ctl --status >/dev/null 2>"$WORK/err"
    if [ ! -e "$WORK/injected" ] && grep -q 'ignoring line 2' "$WORK/err"; then
        ok "state file is parsed, not executed"
    else
        bad "state file is parsed, not executed"
    fi
    printf '# comment\n\nEXT=off\n\n' >"$DTBG_STATE"
    ctl --status >"$WORK/out" 2>"$WORK/err"
    if ! grep -q ignoring "$WORK/err" && grep -Eq '^ext: +off' "$WORK/out"; then
        ok "blank and comment lines in the state file are skipped silently"
    else
        bad "blank and comment lines in the state file are skipped silently"
        sed 's/^/       /' "$WORK/err"
    fi
    unset DTBG_INT_OUTPUTS DTBG_IMAGE
}

echo "dt-bg smoke test: display $TEST_DISPLAY, depths $DEPTHS, work $WORK"
for depth in $DEPTHS; do
    echo "== Xvfb depth $depth"
    start_xvfb "$depth" || { bad "Xvfb starts at depth $depth"; continue; }
    echo "     $("$PROBE" info)"
    if [ "$depth" -eq 8 ]; then
        expect "d8: PseudoColor root is refused" 5 'not TrueColor' "$PAINTER" "$FRAME" 160 120
        check "d8: no window painted" same_count 0
    else
        painter_cases "$depth"
    fi
    if [ "$depth" -eq 30 ]; then
        failure_cases
        controller_cases
    fi
    stop_xvfb
done

echo "dt-bg smoke test: $PASS passed, $FAIL failed (work directory kept: $WORK)"
[ "$FAIL" -eq 0 ]
