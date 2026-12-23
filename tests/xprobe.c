/*
 * xprobe - test helper for tests/smoke.sh. It inspects what dt-bg left in the
 * X server independently of dt-bg's own code: it reads pixels back with
 * XGetImage and decodes them through the visual's masks, and it plays the
 * part of a compositing window manager to exercise the stacking watcher.
 *
 *   xprobe info                         root depth, class, masks, bits per pixel
 *   xprobe mkframe <path> <w> <h>       write a deterministic, non-black RGB8 frame
 *   xprobe find [<role>]                list dt-bg windows (optionally of one role)
 *   xprobe verify <win> <frame> [-rb] [-inv]
 *                                       check the window type, input shape, size and
 *                                       that every pixel matches the frame
 *   xprobe cover <win>                  map a window over <win>, then destroy it
 *   xprobe watch <win>                  stacking-watcher cases (see watch_cases)
 *
 * Exit status: 0 pass, 1 check failed, 2 usage or setup error.
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static Display *dpy;
static Window root;

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int open_display(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "xprobe: cannot open display\n");
        return 0;
    }
    root = DefaultRootWindow(dpy);
    return 1;
}

static Window parse_window(const char *s)
{
    return (Window)strtoul(s, NULL, 0);
}

static int mask_shift(unsigned long m)
{
    int s = 0;
    while (m && !(m & 1)) {
        m >>= 1;
        s++;
    }
    return s;
}

static void frame_pixel(int x, int y, int w, int h, unsigned char out[3])
{
    out[0] = (unsigned char)(w > 1 ? x * 255 / (w - 1) : 128);
    out[1] = (unsigned char)(h > 1 ? y * 255 / (h - 1) : 128);
    out[2] = (unsigned char)((x + y) * 7 + 40);
}

/* decimal 1..32767, or 0 */
static int parse_dim(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    return (*s != '\0' && *end == '\0' && v >= 1 && v <= 32767) ? (int)v : 0;
}

static int cmd_mkframe(const char *path, const char *ws, const char *hs)
{
    int w = parse_dim(ws), h = parse_dim(hs);
    if (w == 0 || h == 0) {
        fprintf(stderr, "xprobe: bad frame size %s x %s (each must be 1..32767)\n", ws, hs);
        return 2;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "xprobe: cannot write %s\n", path);
        return 2;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            unsigned char px[3];
            frame_pixel(x, y, w, h, px);
            fwrite(px, 1, 3, f);
        }
    return fclose(f) == 0 ? 0 : 2;
}

static int cmd_info(void)
{
    int scr = DefaultScreen(dpy);
    Visual *v = DefaultVisual(dpy, scr);
    int depth = DefaultDepth(dpy, scr), n, bpp = 0;
    XPixmapFormatValues *f = XListPixmapFormats(dpy, &n);
    for (int i = 0; f && i < n; i++)
        if (f[i].depth == depth)
            bpp = f[i].bits_per_pixel;
    XFree(f);
    printf("depth=%d class=%s bpp=%d red=0x%lx green=0x%lx blue=0x%lx\n", depth,
           v->class == TrueColor ? "TrueColor" : v->class == PseudoColor ? "PseudoColor" : "other",
           bpp, v->red_mask, v->green_mask, v->blue_mask);
    return 0;
}

static char *string_property(Window w, const char *name)
{
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, w, XInternAtom(dpy, name, False), 0, 256, False, AnyPropertyType,
                           &actual, &fmt, &n, &left, &data) != Success || !data)
        return NULL;
    return (char *)data;
}

static void find_in(Window w, const char *role)
{
    Window r, parent, *kids = NULL;
    unsigned int n = 0;
    char *name = NULL;
    if (XFetchName(dpy, w, &name) && name) {
        if (!strcmp(name, "dt-bg")) {
            char *rl = string_property(w, "_DT_BG_ROLE");
            if (!role || (rl && !strcmp(rl, role)))
                printf("0x%lx\n", w);
            if (rl)
                XFree(rl);
        }
        XFree(name);
    }
    if (XQueryTree(dpy, w, &r, &parent, &kids, &n)) {
        for (unsigned int i = 0; i < n; i++)
            find_in(kids[i], role);
        if (kids)
            XFree(kids);
    }
}

static int has_desktop_type(Window w)
{
    Atom actual, desk = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    int fmt, yes = 0;
    unsigned long n, left;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, w, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), 0, 8, False,
                           XA_ATOM, &actual, &fmt, &n, &left, &data) == Success && data) {
        for (unsigned long i = 0; i < n; i++)
            if (((Atom *)data)[i] == desk)
                yes = 1;
        XFree(data);
    }
    return yes;
}

static int decode(unsigned long pixel, unsigned long mask)
{
    unsigned long max = mask >> mask_shift(mask);
    unsigned long v = (pixel & mask) >> mask_shift(mask);
    return (int)((v * 255 + max / 2) / max);
}

static int cmd_verify(Window w, const char *frame, int expect_rb, int expect_inv)
{
    int failed = 0;
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, w, &wa)) {
        printf("FAIL window 0x%lx does not exist\n", w);
        return 1;
    }
    int desktop = has_desktop_type(w);
    if (!desktop) {
        printf("FAIL window type is not _NET_WM_WINDOW_TYPE_DESKTOP\n");
        failed = 1;
    }
    if (wa.map_state != IsViewable) {
        printf("FAIL window is not viewable\n");
        failed = 1;
    }
    int nrect = -1, order;
    XRectangle *rects = XShapeGetRectangles(dpy, w, ShapeInput, &nrect, &order);
    if (rects)
        XFree(rects);
    if (nrect != 0) {
        printf("FAIL input shape has %d rectangles; expected 0 (click-through)\n", nrect);
        failed = 1;
    }

    FILE *f = fopen(frame, "rb");
    if (!f) {
        printf("FAIL cannot open frame %s\n", frame);
        return 1;
    }
    size_t need = (size_t)wa.width * (size_t)wa.height * 3;
    unsigned char *rgb = malloc(need + 1);
    size_t got = rgb ? fread(rgb, 1, need + 1, f) : 0;
    fclose(f);
    if (got != need) {
        printf("FAIL frame is %zu bytes; window %dx%d needs %zu\n", got, wa.width, wa.height, need);
        free(rgb);
        return 1;
    }

    XImage *img = XGetImage(dpy, w, 0, 0, (unsigned)wa.width, (unsigned)wa.height, AllPlanes, ZPixmap);
    if (!img) {
        printf("FAIL XGetImage returned nothing\n");
        free(rgb);
        return 1;
    }
    unsigned long rm = wa.visual->red_mask, gm = wa.visual->green_mask, bm = wa.visual->blue_mask;
    unsigned long minmax = rm >> mask_shift(rm);
    if ((gm >> mask_shift(gm)) < minmax)
        minmax = gm >> mask_shift(gm);
    if ((bm >> mask_shift(bm)) < minmax)
        minmax = bm >> mask_shift(bm);
    /* 8 -> N -> 8 bits round-trips exactly for N >= 8; below that, allow one quantisation step */
    int tol = minmax >= 255 ? 0 : (int)(255 / (2 * minmax)) + 1;

    long mismatches = 0, nonblack = 0;
    int first_x = -1, first_y = -1;
    for (int y = 0; y < wa.height; y++)
        for (int x = 0; x < wa.width; x++) {
            const unsigned char *p = rgb + ((size_t)y * (size_t)wa.width + (size_t)x) * 3;
            int er = p[0], eg = p[1], eb = p[2];
            if (expect_inv) {
                er = 255 - er;
                eg = 255 - eg;
                eb = 255 - eb;
            }
            if (expect_rb) {
                int t = er;
                er = eb;
                eb = t;
            }
            unsigned long px = XGetPixel(img, x, y);
            int r = decode(px, rm), g = decode(px, gm), b = decode(px, bm);
            if (px != 0)
                nonblack++;
            if (abs(r - er) > tol || abs(g - eg) > tol || abs(b - eb) > tol) {
                if (mismatches++ == 0) {
                    first_x = x;
                    first_y = y;
                }
            }
        }
    XDestroyImage(img);
    free(rgb);
    long total = (long)wa.width * wa.height;
    if (mismatches) {
        printf("FAIL %ld of %ld pixels differ from the frame (first at %d,%d; tolerance %d)\n",
               mismatches, total, first_x, first_y, tol);
        failed = 1;
    }
    printf("%s verify 0x%lx: %dx%d+%d+%d depth %d, %ld/%ld pixels match (tolerance %d), %ld non-black, "
           "type DESKTOP=%s, input rectangles %d%s%s\n",
           failed ? "FAIL" : "PASS", w, wa.width, wa.height, wa.x, wa.y, wa.depth, total - mismatches,
           total, tol, nonblack, desktop ? "yes" : "no", nrect, expect_rb ? ", R/B swapped" : "",
           expect_inv ? ", inverted" : "");
    return failed;
}

static Window make_window(int x, int y, int w, int h, int desktop)
{
    Window win = XCreateSimpleWindow(dpy, root, x, y, (unsigned)w, (unsigned)h, 0, 0, 0);
    if (desktop) {
        Atom desk = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
        XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)&desk, 1);
    }
    XMapWindow(dpy, win);
    XSync(dpy, False);
    return win;
}

static int cmd_cover(Window w)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, w, &wa))
        return 1;
    Window c = make_window(wa.x, wa.y, wa.width, wa.height, 0);
    XRaiseWindow(dpy, c);
    XSync(dpy, False);
    sleep_ms(200);
    XDestroyWindow(dpy, c);
    XSync(dpy, False);
    sleep_ms(200);
    printf("PASS cover 0x%lx: mapped and destroyed a window over it\n", w);
    return 0;
}

/* index in the root's children (bottom-to-top), or -1 */
static int tree_index(Window w)
{
    Window r, parent, *kids = NULL;
    unsigned int n = 0;
    int idx = -1;
    if (XQueryTree(dpy, root, &r, &parent, &kids, &n)) {
        for (unsigned int i = 0; i < n; i++)
            if (kids[i] == w)
                idx = (int)i;
        if (kids)
            XFree(kids);
    }
    return idx;
}

static void set_stacking(Window bottom, Window top)
{
    Window list[2] = { bottom, top };
    XChangeProperty(dpy, root, XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False), XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)list, 2);
    XSync(dpy, False);
}

/* waits up to timeout_ms for a above b; returns elapsed ms or -1 */
static long wait_above(Window a, Window b, long timeout_ms)
{
    long t0 = now_ms();
    do {
        if (tree_index(a) > tree_index(b))
            return now_ms() - t0;
        sleep_ms(20);
    } while (now_ms() - t0 < timeout_ms);
    return -1;
}

/* Plays a compositing window manager that never restacks on its own:
 *  1. a desktop-type window D is raised above the painter P and the stacking
 *     property says [P, D] (P covered): P must re-raise itself;
 *  2. D is raised above P in the X tree but the property says [D, P]: P must
 *     not raise, proving the property, not tree order, is the coverage truth;
 *  3. a normal window N is above P in both: P must not raise, so application
 *     windows are never fought. */
static int cmd_watch(Window p)
{
    int failed = 0;
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, p, &wa)) {
        printf("FAIL painter 0x%lx does not exist\n", p);
        return 1;
    }
    Window d = make_window(wa.x, wa.y, wa.width, wa.height, 1);

    set_stacking(p, d);
    XRaiseWindow(dpy, d);
    XSync(dpy, False);
    long ms = wait_above(p, d, 3000);
    if (ms >= 0)
        printf("PASS watch case 1: desktop window above in _NET_CLIENT_LIST_STACKING -> "
               "painter re-raised in %ld ms\n", ms);
    else {
        printf("FAIL watch case 1: painter did not re-raise within 3000 ms\n");
        failed = 1;
    }

    set_stacking(d, p);
    XRaiseWindow(dpy, d);
    XSync(dpy, False);
    sleep_ms(1000);
    if (tree_index(d) > tree_index(p))
        printf("PASS watch case 2: desktop window above in X tree only -> "
               "painter stayed below for 1000 ms\n");
    else {
        printf("FAIL watch case 2: painter raised although the stacking property shows it on top\n");
        failed = 1;
    }

    Window n = make_window(wa.x, wa.y, wa.width, wa.height, 0);
    set_stacking(p, n);
    XRaiseWindow(dpy, n);
    XSync(dpy, False);
    sleep_ms(1000);
    if (tree_index(n) > tree_index(p))
        printf("PASS watch case 3: normal window above -> painter stayed below for 1000 ms\n");
    else {
        printf("FAIL watch case 3: painter raised above a normal application window\n");
        failed = 1;
    }

    XDeleteProperty(dpy, root, XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False));
    XDestroyWindow(dpy, n);
    XDestroyWindow(dpy, d);
    XSync(dpy, False);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc >= 5 && !strcmp(argv[1], "mkframe"))
        return cmd_mkframe(argv[2], argv[3], argv[4]);
    if (argc < 2 || !open_display())
        return 2;
    if (!strcmp(argv[1], "info"))
        return cmd_info();
    if (!strcmp(argv[1], "find")) {
        find_in(root, argc >= 3 ? argv[2] : NULL);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "verify")) {
        int rb = 0, inv = 0;
        for (int i = 4; i < argc; i++) {
            if (!strcmp(argv[i], "-rb"))
                rb = 1;
            else if (!strcmp(argv[i], "-inv"))
                inv = 1;
        }
        return cmd_verify(parse_window(argv[2]), argv[3], rb, inv);
    }
    if (argc >= 3 && !strcmp(argv[1], "cover"))
        return cmd_cover(parse_window(argv[2]));
    if (argc >= 3 && !strcmp(argv[1], "watch"))
        return cmd_watch(parse_window(argv[2]));
    fprintf(stderr, "usage: xprobe info | mkframe <path> <w> <h> | find [<role>] | "
                    "verify <win> <frame> [-rb] [-inv] | cover <win> | watch <win>\n");
    return 2;
}
