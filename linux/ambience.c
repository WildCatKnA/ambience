/*
 * Ambience - native XScreenSaver hack for Linux.
 *
 * The picture is synthesised procedurally in real time (see common/ambigen.h):
 * glowing coloured blobs drifting over a black 26x14 block grid.  No video
 * data, decoder or external files are needed.  It draws straight into the X11
 * window supplied by XScreenSaver through the XSCREENSAVER_WINDOW environment
 * variable, or into a standalone fullscreen window when started manually.
 *
 * Supported options:
 *   -window <id>, --window-id <id>, --window=<id>  draw into an existing window
 *   -root, --root                                  draw onto the root window
 *   -standalone, --standalone                      create own fullscreen window
 *   -fill, --fill / -fit, --fit                    crop-to-fill / letterbox
 *   -help, --help, -h                              show help
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include "ambigen.h"

#define SAVER_NAME "ambience"
#define FPS 30.0

static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_xerror = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static int on_xerror(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    /* Target window disappeared: stop cleanly instead of aborting. */
    if (ev->error_code == BadWindow || ev->error_code == BadDrawable)
        g_xerror = 1;
    return 0;
}

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void sleep_until(double due)
{
    while (!g_quit && !g_xerror) {
        double now = now_sec();
        if (now >= due)
            break;
        double rem = due - now;
        struct timespec ts;
        ts.tv_sec = (time_t)rem;
        ts.tv_nsec = (long)((rem - (double)ts.tv_sec) * 1e9);
        if (ts.tv_nsec < 0)
            ts.tv_nsec = 0;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        nanosleep(&ts, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* X11 renderer                                                        */
/* ------------------------------------------------------------------ */

enum {
    PIXFMT_BGR0 = 0,   /* 32 bpp B,G,R,X matching 0xRRGGBB masks */
    PIXFMT_RGB565,     /* 16 bpp RGB565 */
};

typedef struct Renderer {
    Display *dpy;
    int screen;
    Window target;
    GC gc;

    int width;
    int height;

    XImage *img;
    int use_shm;
    XShmSegmentInfo shm;
    unsigned char *pixels;
    size_t pixels_size;
    int image_bpp;
    int pixfmt;
    unsigned char *col_cell;
    unsigned char *row_cell;

    int own_window;
    int standalone;
    Cursor blank_cursor;

    int pointer_start_valid;
    int pointer_start_x;
    int pointer_start_y;
} Renderer;

static void renderer_destroy_image(Renderer *r)
{
    if (r->img) {
        if (r->use_shm) {
            XShmDetach(r->dpy, &r->shm);
            XSync(r->dpy, False);
            if (r->shm.shmaddr && r->shm.shmaddr != (char *)-1)
                shmdt(r->shm.shmaddr);
            r->img->data = NULL;
            XDestroyImage(r->img);
        } else {
            XDestroyImage(r->img); /* frees data allocated with calloc() */
        }
        r->img = NULL;
    }
    r->pixels = NULL;
    r->pixels_size = 0;
    r->use_shm = 0;
    free(r->col_cell);
    free(r->row_cell);
    r->col_cell = NULL;
    r->row_cell = NULL;
}

static int x11_bpp_for_depth(Display *dpy, int depth)
{
    int count = 0;
    XPixmapFormatValues *fmts = XListPixmapFormats(dpy, &count);
    int bpp = 0;
    if (fmts) {
        for (int i = 0; i < count; i++) {
            if (fmts[i].depth == depth) {
                bpp = fmts[i].bits_per_pixel;
                break;
            }
        }
        XFree(fmts);
    }
    if (bpp == 0)
        bpp = (depth > 16) ? 32 : (depth > 8 ? 16 : 8);
    return bpp;
}

static int renderer_create_image(Renderer *r, int width, int height)
{
    renderer_destroy_image(r);
    if (width < 1)
        width = 1;
    if (height < 1)
        height = 1;

    XWindowAttributes attrs;
    if (!XGetWindowAttributes(r->dpy, r->target, &attrs))
        return -1;

    Visual *visual = attrs.visual;
    int depth = attrs.depth;
    int bpp = x11_bpp_for_depth(r->dpy, depth);
    int dst_fmt = -1;

    if (visual->class == TrueColor && depth >= 24 &&
        visual->red_mask == 0xff0000 && visual->green_mask == 0x00ff00 &&
        visual->blue_mask == 0x0000ff && bpp == 32) {
        dst_fmt = PIXFMT_BGR0;
    } else if (visual->class == TrueColor && depth == 16 &&
               visual->red_mask == 0xf800 && visual->green_mask == 0x07e0 &&
               visual->blue_mask == 0x001f && bpp == 16) {
        dst_fmt = PIXFMT_RGB565;
    } else {
        fprintf(stderr,
                SAVER_NAME ": unsupported X visual (depth %d, bpp %d, class %d, "
                "masks %lx/%lx/%lx)\n",
                depth, bpp, visual->class,
                (unsigned long)visual->red_mask,
                (unsigned long)visual->green_mask,
                (unsigned long)visual->blue_mask);
        return -1;
    }

    XImage *img = NULL;
    int use_shm = 0;
    memset(&r->shm, 0, sizeof(r->shm));

    if (XShmQueryExtension(r->dpy)) {
        /* XShmCreateImage keeps a pointer to the XShmSegmentInfo in
         * img->obdata, so it must live at a stable address (r->shm). */
        img = XShmCreateImage(r->dpy, visual, depth, ZPixmap, NULL, &r->shm,
                              (unsigned)width, (unsigned)height);
        if (img) {
            size_t sz = (size_t)img->bytes_per_line * (size_t)img->height;
            r->shm.shmid = shmget(IPC_PRIVATE, sz, IPC_CREAT | 0600);
            if (r->shm.shmid >= 0) {
                void *addr = shmat(r->shm.shmid, NULL, 0);
                if (addr != (void *)-1) {
                    r->shm.shmaddr = img->data = (char *)addr;
                    r->shm.readOnly = False;
                    if (XShmAttach(r->dpy, &r->shm)) {
                        XSync(r->dpy, False);
                        shmctl(r->shm.shmid, IPC_RMID, NULL);
                        use_shm = 1;
                    } else {
                        shmdt(addr);
                        shmctl(r->shm.shmid, IPC_RMID, NULL);
                    }
                } else {
                    shmctl(r->shm.shmid, IPC_RMID, NULL);
                }
            }
            if (!use_shm) {
                img->data = NULL;
                XDestroyImage(img);
                img = NULL;
                memset(&r->shm, 0, sizeof(r->shm));
            }
        } else {
            memset(&r->shm, 0, sizeof(r->shm));
        }
    }

    if (!use_shm) {
        img = XCreateImage(r->dpy, visual, depth, ZPixmap, 0, NULL,
                           (unsigned)width, (unsigned)height, 32, 0);
        if (!img)
            return -1;
        size_t sz = (size_t)img->bytes_per_line * (size_t)img->height;
        img->data = (char *)calloc(1, sz);
        if (!img->data) {
            XDestroyImage(img);
            return -1;
        }
        memset(&r->shm, 0, sizeof(r->shm));
    }

    r->img = img;
    r->use_shm = use_shm;
    r->pixels = (unsigned char *)img->data;
    r->pixels_size = (size_t)img->bytes_per_line * (size_t)img->height;
    r->image_bpp = bpp;
    r->pixfmt = dst_fmt;
    r->width = width;
    r->height = height;
    r->col_cell = (unsigned char *)malloc((size_t)width);
    r->row_cell = (unsigned char *)malloc((size_t)height);
    if (!r->col_cell || !r->row_cell) {
        free(r->col_cell);
        free(r->row_cell);
        r->col_cell = NULL;
        r->row_cell = NULL;
        renderer_destroy_image(r);
        return -1;
    }
    g_xerror = 0;
    return 0;
}

/* Compute source crop and destination rectangle. */
static void compute_geometry(int sw, int sh, int dw, int dh, int fill,
                             int *out_dx, int *out_dy, int *out_dw, int *out_dh,
                             int *out_sx, int *out_sy, int *out_sw, int *out_sh)
{
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;

    if (!fill) {
        double scale = fmin((double)dw / (double)sw, (double)dh / (double)sh);
        int w = (int)lround((double)sw * scale);
        int h = (int)lround((double)sh * scale);
        if (w > dw) w = dw;
        if (h > dh) h = dh;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        *out_dx = (dw - w) / 2;
        *out_dy = (dh - h) / 2;
        *out_dw = w;
        *out_dh = h;
        *out_sx = 0;
        *out_sy = 0;
        *out_sw = sw;
        *out_sh = sh;
    } else {
        /* Crop the source to the target aspect ratio, fill all pixels. */
        double target_ar = (double)dw / (double)dh;
        double src_ar = (double)sw / (double)sh;
        int cw, ch;
        if (target_ar > src_ar) {
            cw = sw;
            ch = (int)lround((double)sw / target_ar);
        } else {
            ch = sh;
            cw = (int)lround((double)sh * target_ar);
        }
        if (cw > sw) cw = sw;
        if (ch > sh) ch = sh;
        if (cw < 2) cw = sw < 2 ? sw : 2;
        if (ch < 2) ch = sh < 2 ? sh : 2;
        int sx = (sw - cw) / 2;
        int sy = (sh - ch) / 2;
        if (sx + cw > sw) sx = sw - cw;
        if (sy + ch > sh) sy = sh - ch;
        *out_dx = 0;
        *out_dy = 0;
        *out_dw = dw;
        *out_dh = dh;
        *out_sx = sx;
        *out_sy = sy;
        *out_sw = cw;
        *out_sh = ch;
    }
}

static int renderer_draw(Renderer *r, const uint8_t grid[AMBIGEN_H][AMBIGEN_W][3], int fill)
{
    /* Follow changes of the target window geometry. */
    XWindowAttributes attrs;
    if (!XGetWindowAttributes(r->dpy, r->target, &attrs)) {
        if (g_xerror)
            return -1;
        return 0;
    }
    if (attrs.width != r->width || attrs.height != r->height || !r->img) {
        if (renderer_create_image(r, attrs.width, attrs.height) < 0)
            return g_xerror ? -1 : 0;
    }
    if (!r->img || !r->pixels || !r->col_cell || !r->row_cell)
        return 0;

    int dx, dy, dw, dh, sx, sy, cw, ch;
    compute_geometry(AMBIGEN_ASPECT_W, AMBIGEN_ASPECT_H, r->width, r->height, fill,
                     &dx, &dy, &dw, &dh, &sx, &sy, &cw, &ch);
    if (dw < 1 || dh < 1 || cw < 1 || ch < 1)
        return 0;

    /* Letterbox/pillarbox bars (if any) stay black. */
    if (!fill && (dx != 0 || dy != 0 || dw != r->width || dh != r->height))
        memset(r->pixels, 0, r->pixels_size);

    /* Map destination columns/rows back to the 26x14 grid. */
    for (int j = 0; j < dw; j++) {
        int srcx = sx + (int)(((long long)(2 * j + 1) * cw) / (2LL * dw));
        int cell = (srcx * AMBIGEN_W) / AMBIGEN_ASPECT_W;
        if (cell < 0) cell = 0;
        if (cell >= AMBIGEN_W) cell = AMBIGEN_W - 1;
        r->col_cell[j] = (unsigned char)cell;
    }
    for (int i = 0; i < dh; i++) {
        int srcy = sy + (int)(((long long)(2 * i + 1) * ch) / (2LL * dh));
        int cell = (srcy * AMBIGEN_H) / AMBIGEN_ASPECT_H;
        if (cell < 0) cell = 0;
        if (cell >= AMBIGEN_H) cell = AMBIGEN_H - 1;
        r->row_cell[i] = (unsigned char)cell;
    }

    /* Pack the cell colours once for the target pixel format. */
    uint32_t packed[AMBIGEN_H][AMBIGEN_W];
    for (int y = 0; y < AMBIGEN_H; y++) {
        for (int x = 0; x < AMBIGEN_W; x++) {
            unsigned rr = grid[y][x][0];
            unsigned gg = grid[y][x][1];
            unsigned bb = grid[y][x][2];
            if (r->pixfmt == PIXFMT_RGB565) {
                packed[y][x] = ((rr >> 3) << 11) | ((gg >> 2) << 5) | (bb >> 3);
            } else {
                packed[y][x] = (rr << 16) | (gg << 8) | bb; /* 0x00RRGGBB */
            }
        }
    }

    int bpl = r->img->bytes_per_line;
    int bytes_pp = (r->image_bpp + 7) / 8;
    for (int i = 0; i < dh; i++) {
        const uint32_t *pal = packed[r->row_cell[i]];
        unsigned char *dst = r->pixels + (size_t)(dy + i) * (size_t)bpl +
                             (size_t)dx * (size_t)bytes_pp;
        if (r->image_bpp == 32) {
            for (int j = 0; j < dw; j++) {
                uint32_t v = pal[r->col_cell[j]];
                dst[0] = (unsigned char)(v & 0xff);
                dst[1] = (unsigned char)((v >> 8) & 0xff);
                dst[2] = (unsigned char)((v >> 16) & 0xff);
                dst[3] = 0;
                dst += 4;
            }
        } else {
            for (int j = 0; j < dw; j++) {
                unsigned v = pal[r->col_cell[j]];
                dst[0] = (unsigned char)(v & 0xff);
                dst[1] = (unsigned char)((v >> 8) & 0xff);
                dst += 2;
            }
        }
    }

    if (r->use_shm) {
        XShmPutImage(r->dpy, r->target, r->gc, r->img, 0, 0, 0, 0,
                     (unsigned)r->width, (unsigned)r->height, False);
    } else {
        XPutImage(r->dpy, r->target, r->gc, r->img, 0, 0, 0, 0,
                  (unsigned)r->width, (unsigned)r->height);
    }
    XFlush(r->dpy);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Standalone window                                                   */
/* ------------------------------------------------------------------ */

static int pump_standalone_events(Renderer *r)
{
    int quit = 0;
    while (XPending(r->dpy)) {
        XEvent ev;
        XNextEvent(r->dpy, &ev);
        if (ev.type == KeyPress || ev.type == ButtonPress) {
            quit = 1;
            break;
        }
        if (ev.type == MotionNotify) {
            int dx = ev.xmotion.x_root - r->pointer_start_x;
            int dy = ev.xmotion.y_root - r->pointer_start_y;
            if (dx * dx + dy * dy > 64)
                quit = 1;
        } else if (ev.type == DestroyNotify && ev.xdestroywindow.window == r->target) {
            quit = 1;
        }
    }
    return quit;
}

/* ------------------------------------------------------------------ */
/* Command line                                                        */
/* ------------------------------------------------------------------ */

static int parse_window_id(const char *s, Window *out)
{
    if (!s)
        return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
        s++;
    if (*s == '\0')
        return 0;
    /* Accept decimal or 0x-prefixed hex, like XScreenSaver passes. */
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || end == s)
        return 0;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
        end++;
    if (*end != '\0')
        return 0;
    *out = (Window)v;
    return v != 0;
}

static void print_usage(void)
{
    printf("Usage: " SAVER_NAME " [options]\n"
           "  -window <id>, --window-id <id>  draw into an existing X11 window\n"
           "  -root, --root                   draw on the root window\n"
           "  -standalone, --standalone       create own fullscreen window\n"
           "  -fill, --fill                   crop edges to fill the window\n"
           "  -fit, --fit                     letterbox the whole picture (default)\n"
           "  -help, --help, -h               show this help\n"
           "\n"
           "XScreenSaver passes the target window in $XSCREENSAVER_WINDOW.\n"
           "Running without arguments creates a standalone fullscreen window.\n");
}

int main(int argc, char **argv)
{
    Renderer r;
    memset(&r, 0, sizeof(r));

    int help = 0;
    int root_flag = 0;
    int standalone_flag = 0;
    int env_or_arg_target = 0;
    Window arg_window = 0;
    const char *arg_window_str = NULL;
    int fill = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-help") == 0 || strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            help = 1;
        } else if (strcmp(a, "-root") == 0 || strcmp(a, "--root") == 0) {
            root_flag = 1;
        } else if (strcmp(a, "-standalone") == 0 || strcmp(a, "--standalone") == 0) {
            standalone_flag = 1;
        } else if (strcmp(a, "-fill") == 0 || strcmp(a, "--fill") == 0) {
            fill = 1;
        } else if (strcmp(a, "-fit") == 0 || strcmp(a, "--fit") == 0) {
            fill = 0;
        } else if (strcmp(a, "-window") == 0 || strcmp(a, "--window") == 0 ||
                   strcmp(a, "-window-id") == 0 || strcmp(a, "--window-id") == 0 ||
                   strcmp(a, "-wid") == 0 || strcmp(a, "--wid") == 0) {
            if (i + 1 < argc)
                arg_window_str = argv[++i];
        } else if (strncmp(a, "--window=", 9) == 0) {
            arg_window_str = a + 9;
        } else if (strncmp(a, "-window=", 8) == 0) {
            arg_window_str = a + 8;
        } else if (strncmp(a, "--window-id=", 12) == 0) {
            arg_window_str = a + 12;
        } else if (strncmp(a, "-window-id=", 11) == 0) {
            arg_window_str = a + 11;
        } else if (strncmp(a, "--wid=", 6) == 0) {
            arg_window_str = a + 6;
        } else {
            /* Ignore unknown options for forward compatibility with XScreenSaver. */
        }
    }
    if (help) {
        print_usage();
        return 0;
    }

    const char *env_win = getenv("XSCREENSAVER_WINDOW");
    Window env_window = 0;
    if (env_win && env_win[0]) {
        if (!parse_window_id(env_win, &env_window)) {
            fprintf(stderr, SAVER_NAME ": invalid XSCREENSAVER_WINDOW value: %s\n", env_win);
            return 1;
        }
        env_or_arg_target = 1;
    }
    if (!env_or_arg_target && arg_window_str) {
        if (!parse_window_id(arg_window_str, &arg_window)) {
            fprintf(stderr, SAVER_NAME ": invalid window id: %s\n", arg_window_str);
            return 1;
        }
        env_or_arg_target = 1;
    }

    r.dpy = XOpenDisplay(NULL);
    if (!r.dpy) {
        fprintf(stderr, SAVER_NAME ": cannot open X display (is DISPLAY set?)\n");
        return 1;
    }
    r.screen = DefaultScreen(r.dpy);
    XSetErrorHandler(on_xerror);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (env_or_arg_target) {
        r.target = env_window ? env_window : arg_window;
    } else if (root_flag && !standalone_flag) {
        r.target = DefaultRootWindow(r.dpy);
    } else {
        /* Standalone fullscreen window. */
        r.standalone = 1;
        r.own_window = 1;
        r.screen = DefaultScreen(r.dpy);
        int sw = DisplayWidth(r.dpy, r.screen);
        int sh = DisplayHeight(r.dpy, r.screen);
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof(attrs));
        attrs.override_redirect = True;
        attrs.background_pixel = BlackPixel(r.dpy, r.screen);
        attrs.border_pixel = 0;
        attrs.colormap = DefaultColormap(r.dpy, r.screen);
        attrs.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                           ButtonPressMask | PointerMotionMask;
        Window win = XCreateWindow(r.dpy, DefaultRootWindow(r.dpy), 0, 0,
                                   (unsigned)sw, (unsigned)sh, 0, CopyFromParent,
                                   InputOutput, CopyFromParent,
                                   CWOverrideRedirect | CWBackPixel | CWBorderPixel |
                                   CWColormap | CWEventMask, &attrs);
        if (!win) {
            fprintf(stderr, SAVER_NAME ": cannot create window\n");
            XCloseDisplay(r.dpy);
            return 1;
        }
        XStoreName(r.dpy, win, "Ambience");

        /* 1x1 transparent cursor, used to hide the pointer while grabbed. */
        r.blank_cursor = None;
        Pixmap blank_pm = XCreatePixmap(r.dpy, win, 1, 1, 1);
        if (blank_pm) {
            XColor dummy;
            memset(&dummy, 0, sizeof(dummy));
            r.blank_cursor = XCreatePixmapCursor(r.dpy, blank_pm, blank_pm,
                                                 &dummy, &dummy, 0, 0);
            XFreePixmap(r.dpy, blank_pm);
        }
        if (r.blank_cursor != None)
            XDefineCursor(r.dpy, win, r.blank_cursor);

        XMapRaised(r.dpy, win);
        XGrabKeyboard(r.dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
        XGrabPointer(r.dpy, win, True,
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync, win, r.blank_cursor, CurrentTime);
        XSetInputFocus(r.dpy, win, RevertToPointerRoot, CurrentTime);
        r.target = win;

        /* Remember initial pointer position for movement detection. */
        Window root_ret, child_ret;
        int rx = 0, ry = 0, wx = 0, wy = 0;
        unsigned int mask = 0;
        if (XQueryPointer(r.dpy, win, &root_ret, &child_ret, &rx, &ry, &wx, &wy, &mask)) {
            r.pointer_start_valid = 1;
            r.pointer_start_x = rx;
            r.pointer_start_y = ry;
        }
        XFlush(r.dpy);
    }

    XWindowAttributes tattrs;
    if (!XGetWindowAttributes(r.dpy, r.target, &tattrs)) {
        fprintf(stderr, SAVER_NAME ": cannot access target window 0x%lx\n",
                (unsigned long)r.target);
        if (r.own_window)
            XDestroyWindow(r.dpy, r.target);
        XCloseDisplay(r.dpy);
        return 1;
    }
    r.gc = XCreateGC(r.dpy, r.target, 0, NULL);
    if (!r.gc) {
        fprintf(stderr, SAVER_NAME ": cannot create graphics context\n");
        if (r.own_window)
            XDestroyWindow(r.dpy, r.target);
        XCloseDisplay(r.dpy);
        return 1;
    }

    if (renderer_create_image(&r, tattrs.width, tattrs.height) < 0) {
        fprintf(stderr, SAVER_NAME ": cannot create image buffer\n");
        XFreeGC(r.dpy, r.gc);
        if (r.own_window)
            XDestroyWindow(r.dpy, r.target);
        XCloseDisplay(r.dpy);
        return 1;
    }

    int exit_code = 0;
    uint8_t grid[AMBIGEN_H][AMBIGEN_W][3];
    double start = now_sec();
    unsigned long long frame_no = 0;

    while (!g_quit && !g_xerror) {
        if (r.standalone) {
            if (pump_standalone_events(&r))
                break;
        }

        double due = start + (double)frame_no / FPS;
        double now = now_sec();
        if (due > now) {
            sleep_until(due);
            if (g_quit || g_xerror)
                break;
            now = now_sec();
        }
        if (now - due > 0.25) {
            /* Fell behind after a system stall: skip stale frames. */
            unsigned long long skip = (unsigned long long)((now - start) * FPS);
            if (skip > frame_no) {
                frame_no = skip;
                continue;
            }
        }

        ambigen_frame((double)frame_no / FPS, grid);
        if (renderer_draw(&r, grid, fill) < 0)
            break;
        frame_no++;
    }

    if (r.standalone) {
        XUngrabPointer(r.dpy, CurrentTime);
        XUngrabKeyboard(r.dpy, CurrentTime);
        if (r.blank_cursor != None)
            XFreeCursor(r.dpy, r.blank_cursor);
        XDestroyWindow(r.dpy, r.target);
    }

    renderer_destroy_image(&r);
    if (r.gc)
        XFreeGC(r.dpy, r.gc);
    if (r.dpy)
        XCloseDisplay(r.dpy);
    return exit_code;
}
