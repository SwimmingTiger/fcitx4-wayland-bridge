/*
 * Stand-in for Sogou's CPIS candidate window used by the isolated mirror
 * test.  It creates an offscreen override-redirect X11 window with the same
 * WM_CLASS as the real candidate window.  SIGUSR1 changes its width and
 * colors; SIGUSR2 toggles whether it is mapped.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CANDIDATE_HEIGHT 88
#define CANDIDATE_WIDTH_1 320
#define CANDIDATE_WIDTH_2 360

static volatile sig_atomic_t change_frame;
static volatile sig_atomic_t toggle_window;
static volatile sig_atomic_t quit_requested;

static void handle_change(int signal_number)
{
    (void)signal_number;
    change_frame = 1;
}

static void handle_toggle(int signal_number)
{
    (void)signal_number;
    toggle_window = 1;
}

static void handle_quit(int signal_number)
{
    (void)signal_number;
    quit_requested = 1;
}

static unsigned long alloc_rgb(Display *display,
                               Colormap colormap,
                               unsigned long rgb)
{
    XColor color;

    memset(&color, 0, sizeof(color));
    color.red = (unsigned short)(((rgb >> 16) & 0xff) * 257);
    color.green = (unsigned short)(((rgb >> 8) & 0xff) * 257);
    color.blue = (unsigned short)((rgb & 0xff) * 257);
    color.flags = DoRed | DoGreen | DoBlue;
    if (!XAllocColor(display, colormap, &color)) {
        fprintf(stderr, "fake-candidate: XAllocColor failed\n");
        exit(1);
    }
    return color.pixel;
}

static void fill_quadrant(Display *display,
                          Window window,
                          GC gc,
                          int x,
                          int y,
                          int width,
                          int height,
                          unsigned long pixel)
{
    XSetForeground(display, gc, pixel);
    XFillRectangle(display,
                   window,
                   gc,
                   x,
                   y,
                   (unsigned int)width,
                   (unsigned int)height);
}

static void draw_frame(Display *display,
                       Window window,
                       GC gc,
                       Colormap colormap,
                       int width,
                       int height,
                       int frame)
{
    static const unsigned long frame1[4] = {
        0xff0000ul, 0x00ff00ul, 0x0000fful, 0xfffffful
    };
    static const unsigned long frame2[4] = {
        0xffff00ul, 0xff00fful, 0x00fffful, 0x808080ul
    };
    const unsigned long *rgb = frame == 2 ? frame2 : frame1;
    int half_width = width / 2;
    int half_height = height / 2;
    int right_width = width - half_width;
    int bottom_height = height - half_height;

    fill_quadrant(display, window, gc, 0, 0,
                  half_width, half_height, alloc_rgb(display, colormap, rgb[0]));
    fill_quadrant(display, window, gc, half_width, 0,
                  right_width, half_height, alloc_rgb(display, colormap, rgb[1]));
    fill_quadrant(display, window, gc, 0, half_height,
                  half_width, bottom_height, alloc_rgb(display, colormap, rgb[2]));
    fill_quadrant(display, window, gc, half_width, half_height,
                  right_width, bottom_height, alloc_rgb(display, colormap, rgb[3]));
    XFlush(display);
}

int main(void)
{
    Display *display;
    int screen;
    Window root;
    Window window;
    Colormap colormap;
    GC gc;
    XSetWindowAttributes attributes;
    XClassHint class_hint;
    int width = CANDIDATE_WIDTH_1;
    const int height = CANDIDATE_HEIGHT;
    int frame = 1;
    int hidden = 0;
    int needs_redraw = 0;
    struct pollfd poll_fd;

    display = XOpenDisplay(NULL);
    if (!display) {
        fprintf(stderr,
                "fake-candidate: could not open X display (DISPLAY=%s)\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return 1;
    }
    screen = DefaultScreen(display);
    root = RootWindow(display, screen);
    colormap = DefaultColormap(display, screen);

    memset(&attributes, 0, sizeof(attributes));
    attributes.override_redirect = True;
    attributes.background_pixel = BlackPixel(display, screen);
    attributes.event_mask = StructureNotifyMask | ExposureMask;
    window = XCreateWindow(display,
                           root,
                           0,
                           -height,
                           (unsigned int)width,
                           (unsigned int)height,
                           0,
                           CopyFromParent,
                           InputOutput,
                           CopyFromParent,
                           CWOverrideRedirect | CWBackPixel | CWEventMask,
                           &attributes);
    if (!window) {
        fprintf(stderr, "fake-candidate: XCreateWindow failed\n");
        XCloseDisplay(display);
        return 1;
    }

    class_hint.res_name = (char *)"cpis-panel-service";
    class_hint.res_class = (char *)"cpis-panel-service";
    XSetClassHint(display, window, &class_hint);
    XStoreName(display, window, "cpis-panel-service");
    gc = XCreateGC(display, window, 0, NULL);
    XMapRaised(display, window);
    XSync(display, False);
    /* Wait for the map/expose cycle.  The X server paints the background
     * asynchronously; drawing before the first Expose can be erased. */
    for (;;) {
        XEvent event;

        XNextEvent(display, &event);
        if (event.type == Expose && event.xexpose.count == 0)
            break;
    }
    draw_frame(display, window, gc, colormap, width, height, frame);
    XSync(display, False);

    signal(SIGUSR1, handle_change);
    signal(SIGUSR2, handle_toggle);
    signal(SIGTERM, handle_quit);
    signal(SIGINT, handle_quit);

    printf("CANDIDATE_READY width=%d height=%d\n", width, height);
    fflush(stdout);

    poll_fd.fd = ConnectionNumber(display);
    poll_fd.events = POLLIN;
    while (!quit_requested) {
        while (XPending(display)) {
            XEvent event;

            XNextEvent(display, &event);
            if (event.type == Expose)
                needs_redraw = 1;
        }
        if (needs_redraw) {
            needs_redraw = 0;
            if (!hidden) {
                draw_frame(display,
                           window,
                           gc,
                           colormap,
                           width,
                           height,
                           frame);
                XSync(display, False);
            }
        }

        if (change_frame) {
            change_frame = 0;
            width = CANDIDATE_WIDTH_2;
            frame = 2;
            XResizeWindow(display,
                          window,
                          (unsigned int)width,
                          (unsigned int)height);
            XSync(display, False);
            draw_frame(display, window, gc, colormap, width, height, frame);
            XSync(display, False);
            printf("CANDIDATE_FRAME width=%d height=%d\n", width, height);
            fflush(stdout);
        }
        if (toggle_window) {
            toggle_window = 0;
            if (hidden) {
                hidden = 0;
                XMapRaised(display, window);
                XSync(display, False);
                draw_frame(display, window, gc, colormap, width, height, frame);
                XSync(display, False);
                printf("CANDIDATE_SHOWN width=%d height=%d\n", width, height);
            } else {
                hidden = 1;
                XUnmapWindow(display, window);
                XSync(display, False);
                printf("CANDIDATE_HIDDEN\n");
            }
            fflush(stdout);
        }
        if (quit_requested)
            break;
        if (poll(&poll_fd, 1, 50) < 0 && errno != EINTR)
            break;
    }

    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    XCloseDisplay(display);
    return 0;
}
