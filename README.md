# dt-bg

A desktop wallpaper painter for X11 that works when the root window is 30-bit (10 bits per channel), plus a small POSIX shell controller that runs one painter per monitor.

## The problem

When an X11 session runs at root depth 30, GDK/cairo cannot paint images on the 30-bit visual. On a Cinnamon desktop that means both wallpaper paths, nemo-desktop and Cinnamon's own background renderer, show solid black. dt-bg was built to run on the author's own Linux workstation after he switched it to 10-bit colour.

The measurement he recorded on 5 September 2026: a 400×400 patch of uncovered desktop sampled 100% black, where the stretched 3840×2160 8-bit sRGB PNG should have been 76.3% non-black. Setting `picture-uri` again, restarting nemo-desktop, and turning off nemo's desktop layer so that Cinnamon drew the background itself all left it 100% black. The image was an ordinary PNG; the fault is in the draw path.

`XPutImage` doesn't depend on that path. The X server stores whatever pixels a client uploads, so a client that packs pixels to the root visual's own channel masks gets a correct picture at depth 24 and at depth 30.

## What is different about it

Common wallpaper setters (feh, nitrogen, hsetroot, xwallpaper) set the root window's background, and desktop environments use their own renderers. dt-bg addresses two problems that those tools don't deal with on this kind of session:

1. **Depth 30.** It packs 8-bit RGB to whatever channel masks the default visual has (10-10-10 at depth 30, 8-8-8 at depth 24, 5-6-5 at depth 16). It reads the masks; it doesn't assume them.
2. **A desktop window that covers the wallpaper.** A file-manager desktop such as nemo-desktop maps its own opaque, full-screen desktop window, and at depth 30 that window is black. A root-window background is underneath it and invisible. dt-bg therefore paints into its own desktop-type window and keeps that window above nemo-desktop's window and below every application window. It also has to stay there when a compositor reorders things, which is described below.

It is a narrow tool for X11 sessions. It does nothing for Wayland.

## How it works

```
run.sh (controller, POSIX sh)                    dt-bg (painter, C + Xlib/XShape)
  read wallpaper path (DTBG_IMAGE or gsettings)    read raw RGB8 frame, check its exact size
  list outputs with xrandr                         pack pixels to the root visual's masks
  decode one raw frame per output size             XPutImage once into a server-side pixmap
    with ImageMagick (cached)                      pixmap = background of a desktop-type,
  start one painter per visible output  ───────►     click-through window; map and raise
  stop painters by role (_DT_BG_ROLE)              stay resident as a stacking watcher
  persist per-role gates in a state file
```

**Painter (`dt-bg.c`).** The painter reads a headerless RGB8 frame and refuses it unless it is exactly width × height × 3 bytes. It packs each pixel with `XPutPixel` into an image in the server's own pixel format, uploads the image once into a pixmap and sets the pixmap as the background of an `InputOutput` window. That window has `_NET_WM_WINDOW_TYPE_DESKTOP`, `_NET_WM_PID`, an optional `_DT_BG_ROLE` tag and an empty input shape. From then on the X server repaints every exposure from the pixmap, so the client draws nothing. The smoke test shows this: it stops the painter with `SIGSTOP`, covers and uncovers its window, and gets every pixel back.

Cost, recorded on 13 November 2026 in Xvfb at 3840×2160, root depth 30: the painter mapped its window and exited (`-exit`) in 82, 78 and 75 ms over three runs; the resident painter's resident set after upload was 2404 kB (58,308 kB peak while packing); it used 0 CPU ticks over 10 s idle; and all 8,294,400 of 8,294,400 pixels read back matched the frame.

**Click-through.** Because the input shape is empty, desktop clicks go through to nemo-desktop's window underneath, so its icons and right-click menu still work.

**The stacking watcher.** A desktop click raises nemo-desktop's window above dt-bg. The author's live tests on Muffin (Cinnamon's compositing window manager) showed that Muffin reorders its *paint* stack and the root property `_NET_CLIENT_LIST_STACKING`, but the real X windows are not restacked and no `SubstructureNotify` event is sent. Two earlier designs went dark on the first real click:

1. The zero-process design. With `-exit`, the window is set to `RetainPermanent` and the client exits.
2. A watcher that judged coverage by X tree order and substructure events.

The current watcher wakes on `PropertyNotify` for `_NET_CLIENT_LIST_STACKING`. It still listens to substructure events as a second trigger. On each wake-up it reads that list (bottom to top) and re-raises its window only if a *desktop-type* window appears above it. Because of that coverage test the loop converges: it never fights the window manager and never rises above application windows. On the author's desktop the wallpaper came back within 1.5 s of a real click (his own measurement, September 2026; see Known limitations).

**Controller (`run.sh`).** The controller sorts connected outputs into two roles. `int` is outputs whose name matches `DTBG_INT_OUTPUTS` (default `eDP*`, a laptop's internal panel), and `ext` is every other output. Each role has three gates, all saved in a state file:

1. Visibility.
2. R/B swap, which passes `-rb` to the painter.
3. Inversion, which passes `-inv`.

Some design decisions:

1. **Painters are tracked by window, not by process name.** The controller finds painters through their window name, `_DT_BG_ROLE` and `_NET_WM_PID`. It only signals a process whose command name is the configured painter's (`dt-bg`, or whatever `DTBG_PAINTER` points at), since `_NET_WM_PID` is set by the client. Changing one role never restarts the other, and a painter is still found after its monitor moves or is unplugged. A role-tagged window whose painter has exited (painted with `-exit`) is held by the server alone; the controller destroys it with `xkill` when it stops that role, and never waits on it.
2. **Frames are prepared before anything is stopped.** A missing or undecodable wallpaper is reported, and the wallpaper already on screen stays up instead of going black.
3. **The state file is parsed, not sourced.** Only known `KEY=on|off` lines are accepted, so nobody can run commands by editing it.
4. **The frame cache key includes a checksum of the source path.** Two images with the same file name in different folders never share a frame.

**`-rb` (R/B swap).** Some hybrid-graphics laptops use reverse PRIME for the internal panel, and at depth 30 their scanout swaps red and blue. On such a panel `-rb` packs the pixels pre-swapped, so the panel shows true colour. A screenshot of that window then shows the channels swapped. The flag does nothing unless the root depth is 30. It is off by default: turn it on for that one panel with `dtbg int swap on`, and the setting is saved.

## Requirements and tested versions

1. Build: a C11 compiler, `make`, `pkg-config`, and the libX11 and libXext headers (Debian/Ubuntu: `build-essential pkg-config libx11-dev libxext-dev`).
2. Run: an X11 session; `xrandr`, `xwininfo`, `xprop`, `xkill` (Debian: `x11-xserver-utils`, `x11-utils`); ImageMagick (`magick` or `convert`); `setsid` (util-linux). `gsettings` is needed only when `DTBG_IMAGE` is unset, to read the desktop's `picture-uri`.
3. Tests: `Xvfb` (Debian: `xvfb`), plus `shellcheck` for `make lint`.

The versions it was built and tested with, recorded on 13 and 14 November 2026: Debian 13 on Linux 6.12, gcc 14.2.0, GNU Make 4.4.1, libX11 1.8.12, libXext 1.3.4, Xvfb (xorg-server) 21.1.16, ImageMagick 7.1.1-43, x11-utils 7.7, x11-xserver-utils 7.7 and ShellCheck 0.10.0. The source is plain C11 and POSIX `sh`; the one extension the scripts use is `sleep` with fractional seconds (GNU and BSD). Other recent Linux distributions are expected to work, but only these versions were run.

## Install and run

From a clean shell in the source tree:

```sh
make                                 # builds ./dt-bg with -Wall -Wextra -Wpedantic -Wshadow -Wconversion
make check                           # Xvfb smoke test on private display :97 (see Tests); adds -Werror
make install PREFIX=/usr/local       # installs dt-bg and the controller as dtbg
dtbg on                              # show the wallpaper on every output
dtbg status                          # saved settings and the painters on $DISPLAY
```

If the libX11 or libXext development headers are missing, the compile step of `make` fails; install the packages under Requirements and run it again. A plain `make` does not make warnings fatal, so a newer compiler's new warning never blocks a build; `make WERROR=1` (and `make check`) adds `-Werror`. The scripts are run through `sh`, so they work without an executable bit (for example after a download that drops file modes).

To restore the wallpaper at login, copy `examples/dt-bg.desktop` to `~/.config/autostart/`. It waits 8 s before running `dtbg apply`, so that the desktop window (nemo-desktop) is mapped first.

To run the painter by hand, convert an image to a raw frame first:

```sh
magick wallpaper.png -resize '1920x1080!' -depth 8 rgb:frame.rgb8
./dt-bg frame.rgb8 1920 1080 0 0     # resident watcher; Ctrl-C ends it
```

## Usage

**Painter:**

```
dt-bg <frame.rgb8> <width> <height> [<x> <y>] [-exit] [-rb] [-inv] [-role <name>]
```

#### Painter flags

| Flag | Meaning |
|---|---|
| `x y` | Window origin on the root window (default `0 0`) |
| `-exit` | Retain the window in the server (`RetainPermanent`) and exit. Nothing defends the stacking afterwards |
| `-rb` | Exchange red and blue while packing. Acts only at root depth 30 |
| `-inv` | Photographic negative (255 − v per channel). Combines with `-rb` |
| `-role <name>` | Set `_DT_BG_ROLE` on the window so a controller can find it |

#### Painter exit codes

| Code | Meaning |
|---|---|
| 0 | `-exit` finished (the resident mode runs until it is signalled) |
| 1 | The X server rejected the window setup |
| 2 | Usage error (bad geometry, unknown option) |
| 3 | Frame missing, not a regular file, unreadable, or not exactly width × height × 3 bytes. Nothing is painted |
| 4 | No X display: `DISPLAY` unset or unreachable |
| 5 | Root visual is not TrueColor, or the server lacks SHAPE |
| 6 | Out of memory |

**Controller:**

```
dtbg [all|ext|int] [swap|inv] [on|off|toggle]
dtbg status | --status       saved settings and the painters on $DISPLAY
dtbg apply  | --apply        re-apply the saved settings (the autostart path)
```

A bare `dtbg` toggles visibility for all roles: if any role is shown, everything is hidden; otherwise everything is shown. Examples: `dtbg int off`, `dtbg ext inv on`, `dtbg int swap toggle`. When you change the wallpaper, run `dtbg on` (or `dtbg apply`) to pick it up. dt-bg does not follow wallpaper changes by itself.

The controller exits with 0 on success, 1 if a painter could not be prepared or started (the reason goes to stderr), 2 on a usage error, and 4 if there is no X display. In the source tree it is `run.sh`; `make install` installs it as `dtbg`.

## Configuration

All configuration is through environment variables, read by the controller at each run. Nothing points at a fixed path.

#### Controller environment

| Variable | Default | Purpose |
|---|---|---|
| `DTBG_IMAGE` | read from `gsettings get $DTBG_SCHEMA picture-uri` (a `file://` URI, percent-decoded) | Wallpaper file |
| `DTBG_SCHEMA` | `org.cinnamon.desktop.background` | gsettings schema holding `picture-uri` (for example `org.gnome.desktop.background`) |
| `DTBG_PAINTER` | `dt-bg` beside the controller, else `dt-bg` on `PATH` | Painter binary |
| `DTBG_STATE` | `${XDG_STATE_HOME:-~/.local/state}/dt-bg/state` | State file (`EXT`, `INT`, `EXT_SWAP`, `INT_SWAP`, `EXT_INV`, `INT_INV`, each `on`/`off`) |
| `DTBG_LOG` | `painter.log` beside the state file | Painter and ImageMagick stderr |
| `DTBG_CACHE` | `${XDG_CACHE_HOME:-~/.cache}/dt-bg` | Decoded frames, `<path-cksum>-<name>-<W>x<H>.rgb8` |
| `DTBG_INT_OUTPUTS` | `eDP*` | Shell pattern for output names in the `int` role |

When there is no state file, both roles are visible and swap and inversion are off. The painter itself takes no environment variables; everything it needs is on its command line.

#### Test environment (`tests/smoke.sh`)

| Variable | Default | Purpose |
|---|---|---|
| `DTBG_TEST_DISPLAY` | `:97` | Private display to start Xvfb on; the test refuses to run if it is in use or equals `DISPLAY` |
| `DTBG_TEST_DEPTHS` | `30 24 16 8` | Root depths to test; 8 is PseudoColor and must be refused |
| `DTBG_TEST_DIR` | a new `mktemp -d` directory under `TMPDIR` | Work directory for frames, state, cache and logs; kept afterwards |

## Example

The smoke test is also the shipped example: it builds a 160×120 test frame, paints it, and reads it back under Xvfb, so it runs on a machine with no desktop session at all. The command, exactly as recorded:

```sh
make
DTBG_TEST_DISPLAY=:97 make check
```

The equivalent without make is `sh tests/smoke.sh` after `make dt-bg tests/xprobe`. Its output lists one `ok` or `FAIL` line per check under a heading for each depth, prints the Xvfb visual (`depth=30 class=TrueColor bpp=32 red=0x3ff00000 green=0xffc00 blue=0x3ff` and so on), and ends with `dt-bg smoke test: N passed, M failed (work directory kept: …)`. The work directory holds `painter.log`, the state file the controller wrote, the decoded frame cache and the Xvfb logs, so a failure can be examined afterwards.

## Tests

`make check` runs `tests/smoke.sh`, which starts a private Xvfb server for each root depth on `DTBG_TEST_DISPLAY` (default `:97`). It refuses to run if that display is in use or is the current `DISPLAY`, and it never touches your session. `tests/xprobe.c` checks the results independently of the painter's code. It reads pixels back with `XGetImage` and decodes them through the visual's masks. It also stands in for a compositing window manager to test the watcher:

1. A desktop window listed above the painter in `_NET_CLIENT_LIST_STACKING` must be answered with a re-raise.
2. A desktop window that is above the painter in X tree order only must not cause a raise.
3. A normal application window above the painter must never cause a raise.

The checks cover:

1. At depths 30, 24 and 16, every frame pixel matches. At 24 and 30 the match is exact; at 16 it is within one quantisation step.
2. The window has the desktop type and is click-through (its input shape has 0 rectangles).
3. The server repaints from the pixmap while the painter is stopped.
4. `-rb` swaps red and blue at depth 30 and does nothing at 24 and 16. A negative control shows the checker detects the swap.
5. `-inv` inverts the colours.
6. `-exit` leaves the window in the server.
7. A depth-8 PseudoColor root is refused with exit 5 and no window.

The failure cases are:

1. No `DISPLAY`: both the painter and the controller exit 4 with a message.
2. A missing, directory or wrong-size frame is reported with exit 3, and no window appears.
3. An unreadable or undecodable wallpaper is reported by the controller, and the current wallpaper stays up.
4. Usage errors.
5. A state file containing `$(…)` is not executed.

Controller cases cover:

1. `--status` before and after changes.
2. Per-role on and off.
3. Stopping a painter whose output changed role.
4. `int swap on`.
5. Recovery with `--apply` after a painter was killed.
6. The all-toggle.
7. A role-tagged window left by `-exit`: stopping the role removes it and does not wait on it.
8. A painter under another file name (`DTBG_PAINTER`) is started and stopped.
9. The default painter lookup finds `dt-bg` beside the controller when it is run as `sh run.sh`.
10. The wallpaper path read from `gsettings` (a stand-in on `PATH`) is percent-decoded.
11. Blank and `#` comment lines in the state file are skipped without a warning.

Xvfb (xorg-server 21.1.16) supports root depths 8, 15, 16, 24 and 30. It refuses 32 ("Couldn't add screen 0"). Depth 15 is not in the default test depths.

Recorded result, 14 November 2026, from a fresh copy of this tree on the versions listed under Requirements: `make` exit 0 with 0 warning lines under `-Wall -Wextra -Wpedantic`; `DTBG_TEST_DISPLAY=:97 make check` exit 0, **73 passed, 0 failed**; `make lint` (ShellCheck 0.10.0) exit 0 with no findings; `make install DESTDIR=… PREFIX=/usr/local` exit 0, installing `bin/dt-bg` and `bin/dtbg` as mode 0755.

## Known limitations

1. **X11 only.** It does nothing under Wayland.
2. **Only the default screen.** Each painter uses the default screen of the display.
3. **The compositor behaviour is modelled in tests, and the desktop measurements are the author's.** Xvfb has no compositor, so the test stands in for Muffin's paint-stack reordering. The 100%-black measurement under The problem and the 1.5 s real-click recovery were taken on the author's Cinnamon desktop in September 2026 and were not re-measured for this release.
4. **No wallpaper following.** dt-bg does not notice when you change the wallpaper; run `dtbg on` afterwards.
5. **The frame cache is never pruned.** A 3840×2160 frame is about 25 MB. Clear `DTBG_CACHE` by hand.
6. **No restart of killed painters.** A painter killed outside the controller leaves its outputs without wallpaper until the next `dtbg` command or login.
7. **The autostart delay is a guess.** The 8 s in `examples/dt-bg.desktop` gives the desktop window time to map first; it doesn't detect when that has happened.
8. **TrueColor roots only, and two depths untested.** The painter refuses PseudoColor and other non-TrueColor roots. Depth 32 could not be tested because Xvfb refuses it; depth 15 is supported by Xvfb but is not run by default.
9. **The test keeps its work directory.** `tests/smoke.sh` deletes nothing; its final line names the directory, and you remove it yourself.
10. **No continuous integration.** The tests have only been run on the author's machine; there is no CI workflow in this repository yet.

## Maintenance status

dt-bg is maintained as the author uses it on his own workstation (November 2026). Issues are read. No release cadence or support commitment is promised.

## Authorship and AI role

Craig Harris specified and directed this tool and accepted it on his own workstation. The AI coding agent Claude Fable 5 did the following under his direction:

1. Diagnosed the depth-30 failure and the stacking behaviour on the live desktop.
2. Designed and implemented the painter, the stacking watcher and the controller.
3. Corrected the design after real desktop clicks hid the wallpaper.

Codex GPT-5 later diagnosed a colour-inversion recurrence. Claude Opus 5.5 and Codex GPT-6 maintained the documentation. Claude Opus 5.5 prepared this public edition under his direction: the Makefile, the configuration through environment variables, state parsing, role-tagged windows, the Xvfb test suite and the first version of this README. Claude Fable 5.1 revised this README, applied the fixes from an independent code-quality review (with the tests that prove them) and re-ran the tests for release. All of it was gated by the tests described above and his review.

## Licence and notices

MIT, see [LICENSE](LICENSE).

No third-party code is bundled. The painter links libX11 and libXext (MIT/X11 licence) dynamically at build time, and the controller and tests call ImageMagick, xrandr, xwininfo, xprop, Xvfb and setsid as separate programs; nothing from them is redistributed here.

## Companion page

The companion page for dt-bg is `https://rpeq.com.au/ai-system/dt-bg`. It carries the downloadable archive of this release and the write-up behind it.
