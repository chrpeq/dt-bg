/*
 * dt-bg - paint a desktop background on X11 at any TrueColor root depth,
 * including 30-bit (10 bits per channel).
 *
 * Why it exists: at root depth 30, GDK/cairo-based desktops (nemo-desktop and
 * Cinnamon's own background renderer) draw the wallpaper solid black. Pixels
 * uploaded with XPutImage after packing them to the root visual's own channel
 * masks do not depend on that path: the X server stores the bytes it is given.
 *
 * Method: read a pre-decoded raw RGB8 frame, pack every pixel for the default
 * visual, upload the result once into a server-side pixmap and make that
 * pixmap the background of a _NET_WM_WINDOW_TYPE_DESKTOP window. The server
 * repaints every exposure from the pixmap; the client does no drawing work.
 *
 * Stacking: the window has an empty input shape, so desktop clicks reach the
 * desktop window beneath it (file manager icons, right-click menu). After such
 * a click a compositing window manager (Muffin was the one measured) may put
 * that desktop window above this one in its paint stack without any X-level
 * restack and without SubstructureNotify; the only signal is a change of the
 * root property _NET_CLIENT_LIST_STACKING. The default mode therefore stays
 * resident and re-raises the window whenever that property lists another
 * desktop-type window above it. With -exit the window is retained in the
 * server (RetainPermanent) and the process exits; nothing then defends the
 * stacking, so the first desktop click can hide it.
 *
 * -rb exchanges red and blue while packing, and only when the root depth is
 * 30. It exists for panels whose depth-30 scanout transposes those channels
 * (seen on a reverse-PRIME laptop panel): the double swap shows true colour on
 * the glass, while a screenshot of the window shows the swapped channels.
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Exit codes; documented in README.md and checked by tests/smoke.sh. */
enum exit_code {
    EXIT_OK = 0,
    EXIT_X_ERROR = 1,  /* the X server rejected a setup request */
    EXIT_USAGE = 2,    /* bad arguments */
    EXIT_FRAME = 3,    /* frame file missing, unreadable or of the wrong size */
    EXIT_DISPLAY = 4,  /* no X display could be opened */
    EXIT_VISUAL = 5,   /* root visual is not TrueColor, or SHAPE is missing */
    EXIT_NOMEM = 6
};

#define PROG "dt-bg"
#define ROLE_PROPERTY "_DT_BG_ROLE"

struct options {
    const char *frame_path;
    int width, height, x, y;
    int retain_and_exit, swap_rb, invert;
    const char *role;
};

struct channel {
    int shift;
    unsigned long max; /* largest channel value, e.g. 255 or 1023 */
};

static void usage(FILE *to)
{
    fprintf(to,
            "usage: " PROG " <frame.rgb8> <width> <height> [<x> <y>] [-exit] [-rb] [-inv] [-role <name>]\n"
            "  frame.rgb8   headerless 8-bit RGB, exactly width*height*3 bytes\n"
            "  x y          window origin on the root window (default 0 0)\n"
            "  -exit        retain the window in the server and exit (no stacking watcher)\n"
            "  -rb          exchange red and blue while packing; acts only at root depth 30\n"
            "  -inv         photographic negative (255 - v per channel)\n"
            "  -role <name> tag the window with " ROLE_PROPERTY " so a controller can find it\n");
}

static int parse_int(const char *s, long lo, long hi, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi)
        return 0;
    *out = (int)v;
    return 1;
}

static int is_number(const char *s)
{
    if (*s == '-' || *s == '+')
        s++;
    return *s >= '0' && *s <= '9';
}

/* Returns -1 to continue, or an exit code. */
static int parse_args(int argc, char **argv, struct options *o)
{
    const char *pos[5];
    int npos = 0;

    memset(o, 0, sizeof *o);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return EXIT_OK;
        } else if (!strcmp(a, "-exit")) {
            o->retain_and_exit = 1;
        } else if (!strcmp(a, "-rb")) {
            o->swap_rb = 1;
        } else if (!strcmp(a, "-inv")) {
            o->invert = 1;
        } else if (!strcmp(a, "-role")) {
            if (++i >= argc || argv[i][0] == '\0') {
                fprintf(stderr, PROG ": -role needs a name\n");
                return EXIT_USAGE;
            }
            o->role = argv[i];
        } else if (a[0] == '-' && !is_number(a)) {
            fprintf(stderr, PROG ": unknown option %s\n", a);
            usage(stderr);
            return EXIT_USAGE;
        } else if (npos < 5) {
            pos[npos++] = a;
        } else {
            fprintf(stderr, PROG ": unexpected argument %s\n", a);
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (npos != 3 && npos != 5) {
        usage(stderr);
        return EXIT_USAGE;
    }
    o->frame_path = pos[0];
    if (!parse_int(pos[1], 1, 32767, &o->width) || !parse_int(pos[2], 1, 32767, &o->height)) {
        fprintf(stderr, PROG ": bad geometry %s x %s (each must be 1..32767)\n", pos[1], pos[2]);
        return EXIT_USAGE;
    }
    if (npos == 5 && (!parse_int(pos[3], -32768, 32767, &o->x) || !parse_int(pos[4], -32768, 32767, &o->y))) {
        fprintf(stderr, PROG ": bad origin %s %s\n", pos[3], pos[4]);
        return EXIT_USAGE;
    }
    return -1;
}

/* Reads the whole frame before any X work, so a bad path is reported and
 * nothing is painted rather than a black or garbage window appearing. */
static int read_frame(const struct options *o, unsigned char **out)
{
    size_t need = (size_t)o->width * (size_t)o->height * 3;
    struct stat st;
    FILE *f = fopen(o->frame_path, "rb");

    if (!f) {
        fprintf(stderr, PROG ": cannot open frame %s: %s\n", o->frame_path, strerror(errno));
        return EXIT_FRAME;
    }
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, PROG ": frame %s is not a regular file\n", o->frame_path);
        fclose(f);
        return EXIT_FRAME;
    }
    if ((uintmax_t)st.st_size != (uintmax_t)need) {
        fprintf(stderr, PROG ": frame %s is %jd bytes; %dx%d RGB8 needs %zu\n",
                o->frame_path, (intmax_t)st.st_size, o->width, o->height, need);
        fclose(f);
        return EXIT_FRAME;
    }
    unsigned char *buf = malloc(need);
    if (!buf) {
        fprintf(stderr, PROG ": out of memory for a %zu-byte frame\n", need);
        fclose(f);
        return EXIT_NOMEM;
    }
    if (fread(buf, 1, need, f) != need) {
        fprintf(stderr, PROG ": cannot read frame %s: %s\n", o->frame_path,
                ferror(f) ? strerror(errno) : "short read");
        free(buf);
        fclose(f);
        return EXIT_FRAME;
    }
    fclose(f);
    *out = buf;
    return EXIT_OK;
}

static struct channel channel_of(unsigned long mask)
{
    struct channel c = { 0, 0 };
    while (mask && !(mask & 1)) {
        mask >>= 1;
        c.shift++;
    }
    c.max = mask;
    return c;
}

/* Packs RGB8 into an XImage for the root visual. XPutPixel honours the
 * server's bits-per-pixel and byte order, so 15, 16, 24 and 30-bit TrueColor
 * roots all take the same path. */
static int pack_frame(Display *dpy, Visual *vis, int depth, const struct options *o,
                      const unsigned char *rgb, XImage **out)
{
    struct channel r = channel_of(vis->red_mask);
    struct channel g = channel_of(vis->green_mask);
    struct channel b = channel_of(vis->blue_mask);
    if (o->swap_rb && depth == 30) {
        struct channel t = r;
        r = b;
        b = t;
    }

    XImage *img = XCreateImage(dpy, vis, (unsigned)depth, ZPixmap, 0, NULL,
                               (unsigned)o->width, (unsigned)o->height, 32, 0);
    if (!img) {
        fprintf(stderr, PROG ": cannot create a %dx%d image at depth %d\n", o->width, o->height, depth);
        return EXIT_NOMEM;
    }
    img->data = malloc((size_t)img->bytes_per_line * (size_t)o->height);
    if (!img->data) {
        fprintf(stderr, PROG ": out of memory packing a %dx%d frame\n", o->width, o->height);
        XDestroyImage(img);
        return EXIT_NOMEM;
    }
    const unsigned char *p = rgb;
    for (int y = 0; y < o->height; y++) {
        for (int x = 0; x < o->width; x++, p += 3) {
            unsigned long rv = p[0], gv = p[1], bv = p[2];
            if (o->invert) {
                rv = 255 - rv;
                gv = 255 - gv;
                bv = 255 - bv;
            }
            unsigned long pixel = ((rv * r.max + 127) / 255) << r.shift
                                | ((gv * g.max + 127) / 255) << g.shift
                                | ((bv * b.max + 127) / 255) << b.shift;
            XPutPixel(img, x, y, pixel);
        }
    }
    *out = img;
    return EXIT_OK;
}

static int setup_failed;
static char setup_error[200];

/* Keeps the first error with the request that caused it, so "BadAlloc" names
 * which of the setup requests the server refused. */
static int record_xerror(Display *d, XErrorEvent *e)
{
    if (!setup_failed) {
        char text[128];
        XGetErrorText(d, e->error_code, text, sizeof text);
        snprintf(setup_error, sizeof setup_error, "%s (request %u.%u, resource 0x%lx)", text,
                 (unsigned)e->request_code, (unsigned)e->minor_code, e->resourceid);
        setup_failed = 1;
    }
    return 0;
}

/* Windows can vanish between an event and the property query that follows. */
static int ignore_xerror(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0;
}

static Atom atom_wtype, atom_wdesk, atom_stacking;

static int is_desktop_window(Display *dpy, Window w)
{
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    int yes = 0;

    if (XGetWindowProperty(dpy, w, atom_wtype, 0, 8, False, XA_ATOM,
                           &actual, &fmt, &n, &left, &data) == Success && data) {
        Atom *types = (Atom *)data;
        for (unsigned long i = 0; i < n; i++)
            if (types[i] == atom_wdesk) {
                yes = 1;
                break;
            }
        XFree(data);
    }
    return yes;
}

/* Coverage is judged from _NET_CLIENT_LIST_STACKING, not XQueryTree, because a
 * compositor can reorder its paint stack and this property without restacking
 * the X windows. The list is bottom-to-top, so "covered" means a desktop-type
 * window appears after this one. Normal application windows above it are
 * expected and never trigger a raise. */
static int covered_by_desktop_window(Display *dpy, Window root, Window self)
{
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    int above = 0, seen_self = 0;

    if (XGetWindowProperty(dpy, root, atom_stacking, 0, 4096, False, XA_WINDOW,
                           &actual, &fmt, &n, &left, &data) != Success || !data)
        return 0;
    Window *list = (Window *)data;
    for (unsigned long i = 0; i < n; i++) {
        if (list[i] == self) {
            seen_self = 1;
            continue;
        }
        if (seen_self && is_desktop_window(dpy, list[i])) {
            above = 1;
            break;
        }
    }
    XFree(data);
    return above;
}

static int is_wake_event(const XEvent *ev)
{
    if (ev->type == PropertyNotify)
        return ev->xproperty.atom == atom_stacking;
    return ev->type == ConfigureNotify || ev->type == MapNotify || ev->type == CirculateNotify;
}

/* Wakes on stacking-property changes (the signal a compositor publishes) and
 * on root substructure events (X-level restacks), drains bursts such as a
 * window drag into one check, and raises only when covered. Once on top the
 * check is false, so the loop converges instead of fighting the window
 * manager. Never returns; the controller ends it with a signal. */
static _Noreturn void watch_stacking(Display *dpy, Window root, Window self)
{
    XSetErrorHandler(ignore_xerror);
    XSelectInput(dpy, root, PropertyChangeMask | SubstructureNotifyMask);
    if (covered_by_desktop_window(dpy, root, self)) {
        XRaiseWindow(dpy, self);
        XFlush(dpy);
    }
    for (;;) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (!is_wake_event(&ev))
            continue;
        while (XPending(dpy)) {
            XEvent next;
            XPeekEvent(dpy, &next);
            if (!is_wake_event(&next))
                break;
            XNextEvent(dpy, &next);
        }
        if (covered_by_desktop_window(dpy, root, self)) {
            XRaiseWindow(dpy, self);
            XFlush(dpy);
        }
    }
}

static Window create_window(Display *dpy, Window root, Visual *vis, int depth, const struct options *o)
{
    XSetWindowAttributes attrs;
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    Window win = XCreateWindow(dpy, root, o->x, o->y, (unsigned)o->width, (unsigned)o->height, 0,
                               depth, InputOutput, vis, CWBackPixel | CWBorderPixel, &attrs);

    XChangeProperty(dpy, win, atom_wtype, XA_ATOM, 32, PropModeReplace, (unsigned char *)&atom_wdesk, 1);
    XStoreName(dpy, win, PROG);
    XClassHint ch = { (char *)PROG, (char *)"Dt-bg" };
    XSetClassHint(dpy, win, &ch);

    /* lets a controller map a window to the process that owns it */
    long pid = (long)getpid();
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&pid, 1);
    if (o->role)
        XChangeProperty(dpy, win, XInternAtom(dpy, ROLE_PROPERTY, False), XA_STRING, 8,
                        PropModeReplace, (const unsigned char *)o->role, (int)strlen(o->role));

    XSizeHints sh;
    memset(&sh, 0, sizeof sh);
    sh.flags = USPosition | USSize | PPosition | PSize;
    sh.x = o->x;
    sh.y = o->y;
    sh.width = o->width;
    sh.height = o->height;
    XSetWMNormalHints(dpy, win, &sh);

    /* empty input shape: clicks pass through to the desktop window beneath */
    XShapeCombineRectangles(dpy, win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
    return win;
}

int main(int argc, char **argv)
{
    struct options o;
    int rc = parse_args(argc, argv, &o);
    if (rc >= 0)
        return rc;

    unsigned char *rgb = NULL;
    if ((rc = read_frame(&o, &rgb)) != EXIT_OK)
        return rc;

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        const char *name = XDisplayName(NULL); /* $DISPLAY, or "" when unset */
        if (name && *name)
            fprintf(stderr, PROG ": cannot open X display \"%s\"\n", name);
        else
            fprintf(stderr, PROG ": cannot open X display: DISPLAY is not set\n");
        free(rgb);
        return EXIT_DISPLAY;
    }
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    int depth = DefaultDepth(dpy, scr);
    Visual *vis = DefaultVisual(dpy, scr);

    if (vis->class != TrueColor) {
        fprintf(stderr, PROG ": root visual at depth %d is not TrueColor; "
                        PROG " packs TrueColor pixels only\n", depth);
        free(rgb);
        XCloseDisplay(dpy);
        return EXIT_VISUAL;
    }
    int shape_event, shape_error;
    if (!XShapeQueryExtension(dpy, &shape_event, &shape_error)) {
        fprintf(stderr, PROG ": the X server lacks the SHAPE extension needed for a click-through window\n");
        free(rgb);
        XCloseDisplay(dpy);
        return EXIT_VISUAL;
    }

    XImage *img = NULL;
    rc = pack_frame(dpy, vis, depth, &o, rgb, &img);
    free(rgb);
    if (rc != EXIT_OK) {
        XCloseDisplay(dpy);
        return rc;
    }

    atom_wtype = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    atom_wdesk = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    atom_stacking = XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False);

    XSetErrorHandler(record_xerror);
    Window win = create_window(dpy, root, vis, depth, &o);
    Pixmap pm = XCreatePixmap(dpy, win, (unsigned)o.width, (unsigned)o.height, (unsigned)depth);
    GC gc = XCreateGC(dpy, pm, 0, NULL);
    XPutImage(dpy, pm, gc, img, 0, 0, 0, 0, (unsigned)o.width, (unsigned)o.height);
    XDestroyImage(img); /* frees the packed pixels; the server holds its copy */
    XFreeGC(dpy, gc);
    XSetWindowBackgroundPixmap(dpy, win, pm);
    XFreePixmap(dpy, pm); /* the server keeps it alive while it backs the window */
    XMapWindow(dpy, win);
    /* top of the desktop layer; window managers keep desktop-type windows
     * below every normal window, so applications stay above it */
    XRaiseWindow(dpy, win);
    XClearWindow(dpy, win);
    XSync(dpy, False);
    if (setup_failed) {
        fprintf(stderr, PROG ": X server rejected the window setup: %s\n", setup_error);
        XCloseDisplay(dpy);
        return EXIT_X_ERROR;
    }

    if (o.retain_and_exit) {
        XSetCloseDownMode(dpy, RetainPermanent);
        XCloseDisplay(dpy); /* the window and its pixmap stay in the server */
        return EXIT_OK;
    }
    watch_stacking(dpy, root, win);
}
