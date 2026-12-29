#define _POSIX_C_SOURCE 200809L
#include <cairo/cairo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#ifdef R0_HAVE_XSHM
#include <X11/extensions/XShm.h>
#endif

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

int main(void) {
    const int W = 1024, H = 720;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "XOpenDisplay failed\n"); return 1; }
    int scr = DefaultScreen(dpy);
    Visual *vis = DefaultVisual(dpy, scr);
    int depth = DefaultDepth(dpy, scr);
    Window win = XCreateSimpleWindow(
        dpy, RootWindow(dpy, scr), 0, 0, (unsigned)W, (unsigned)H, 0,
        BlackPixel(dpy, scr), WhitePixel(dpy, scr));
    XStoreName(dpy, win, "R0_cairo");
    XSelectInput(dpy, win, ExposureMask | StructureNotifyMask);
    XMapWindow(dpy, win);

    GC gc = XCreateGC(dpy, win, 0, NULL);
    unsigned char *pixels = NULL;
    XImage *img = NULL;
    int stride = W * 4;
#ifdef R0_HAVE_XSHM
    XShmSegmentInfo shm = {0};
    int use_shm = XShmQueryExtension(dpy);
    if (use_shm) {
        img = XShmCreateImage(dpy, vis, (unsigned)depth, ZPixmap, NULL,
                              &shm, (unsigned)W, (unsigned)H);
        if (img) {
            stride = img->bytes_per_line;
            shm.shmid = shmget(IPC_PRIVATE, (size_t)stride * (size_t)H,
                               IPC_CREAT | 0600);
            if (shm.shmid >= 0) {
                shm.shmaddr = (char *)shmat(shm.shmid, NULL, 0);
                if (shm.shmaddr != (void *)-1) {
                    shm.readOnly = False;
                    img->data = shm.shmaddr;
                    XShmAttach(dpy, &shm);
                    XSync(dpy, False);
                    shmctl(shm.shmid, IPC_RMID, NULL);
                    pixels = (unsigned char *)shm.shmaddr;
                } else {
                    shmctl(shm.shmid, IPC_RMID, NULL);
                }
            }
        }
        if (!pixels) {
            if (img) { img->data = NULL; XDestroyImage(img); img = NULL; }
            use_shm = 0;
        }
    }
#endif
    if (!pixels) {
        pixels = (unsigned char *)calloc(1, (size_t)stride * (size_t)H);
        if (!pixels) return 1;
        img = XCreateImage(dpy, vis, (unsigned)depth, ZPixmap, 0,
                           (char *)pixels, (unsigned)W, (unsigned)H, 32, stride);
        if (!img) { free(pixels); return 1; }
    }

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        pixels, CAIRO_FORMAT_RGB24, W, H, stride);
    cairo_t *cr = cairo_create(surf);
    cairo_set_source_rgb(cr, 0.98, 0.98, 0.97);
    cairo_paint(cr);
    cairo_surface_flush(surf);

    struct timespec ts = {0, 20000000};
    while (!g_stop) {
        if (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == Expose && ev.xexpose.count == 0) {
#ifdef R0_HAVE_XSHM
                if (use_shm)
                    XShmPutImage(dpy, win, gc, img, 0, 0, 0, 0,
                                 (unsigned)W, (unsigned)H, False);
                else
#endif
                    XPutImage(dpy, win, gc, img, 0, 0, 0, 0,
                              (unsigned)W, (unsigned)H);
                XFlush(dpy);
            }
        } else {
            nanosleep(&ts, NULL);
        }
    }

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
#ifdef R0_HAVE_XSHM
    if (use_shm) {
        XShmDetach(dpy, &shm);
        XSync(dpy, False);
        shmdt(shm.shmaddr);
        img->data = NULL;
    }
#endif
    XDestroyImage(img);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
