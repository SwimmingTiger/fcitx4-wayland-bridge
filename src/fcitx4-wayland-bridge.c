/*
 * fcitx4-wayland-bridge
 *
 * Bridges KWin's Wayland input-method-v1 protocol to the Fcitx 4 D-Bus
 * input context API.
 *
 * KWin 5.27 starts this program as a special Wayland client and gives it a
 * private WAYLAND_SOCKET.  Only that connection can bind the hidden
 * zwp_input_method_v1 global.  Keyboard events received through the grabbed
 * wl_keyboard are forwarded to Fcitx 4; preedit and commit strings from Fcitx
 * are sent back through the input method context.
 */

#include "input-method-unstable-v1-client-protocol.h"

#include <errno.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "0.2.1"
#endif

#define APP_NAME "fcitx4-wayland-bridge"

#define FCITX_SERVICE "org.fcitx.Fcitx"
#define FCITX_IM_PATH "/inputmethod"
#define FCITX_IM_IFACE "org.fcitx.Fcitx.InputMethod"
#define FCITX_IC_IFACE "org.fcitx.Fcitx.InputContext"

/* Fcitx 4's FcitxCapacityFlags.  We only advertise preedit support. */
#define FCITX_CAPACITY_PREEDIT (1u << 1)

/* Fcitx 4's FcitxKeyEventType. */
#define FCITX_PRESS_KEY 0
#define FCITX_RELEASE_KEY 1

/* A D-Bus round trip to a local Fcitx server should be fast.  Keep a finite
 * timeout so a dead server cannot block KWin's input forwarding forever. */
#define FCITX_CALL_TIMEOUT_MS 2000

/* Candidate-window mirroring. */
#define MIRROR_POLL_MS 50
#define CANDIDATE_CPIS_MIN_HEIGHT 50
#define CANDIDATE_FCITX_MIN_HEIGHT 10
#define CANDIDATE_DISCOVERY_POLLS 2
#define CANDIDATE_RESCAN_POLLS 10
#define MIRROR_MAX_BUFFERS 4

typedef struct Bridge Bridge;
typedef struct PanelBuffer PanelBuffer;

struct Bridge {
    GMainLoop *loop;

    GDBusConnection *bus;
    guint fcitx_signal_id;
    gint icid;
    gchar *ic_path;
    gboolean ic_focused;
    guint retry_id;

    struct wl_display *display;
    struct wl_registry *registry;
    struct zwp_input_method_v1 *input_method;
    struct zwp_input_method_context_v1 *context;
    struct wl_keyboard *keyboard;

    /* Candidate window mirror: X11 window captured into a Wayland
     * input-panel overlay surface, positioned by KWin. */
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwp_input_panel_v1 *input_panel;
    struct wl_surface *panel_surface;
    struct zwp_input_panel_surface_v1 *panel_role;
    PanelBuffer *panel_buffers;
    gint panel_width;
    gint panel_height;
    guint32 panel_hash;
    gboolean panel_visible;
    Window candidate_window;
    gboolean candidate_is_cpis;
    Display *xdisplay;
    gboolean x11_failed;
    guint x11_poll_id;
    guint x11_poll_counter;

    struct xkb_context *xkb_context;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    gboolean wl_prepared;
    guint32 serial;
    guint32 last_time;

    GSource *wayland_source;
    guint sigterm_id;
    guint sigint_id;
    gboolean debug;
};

struct PanelBuffer {
    struct wl_buffer *wl_buffer;
    gpointer data;
    gsize size;
    gint width;
    gint height;
    gboolean busy;
    PanelBuffer *next;
};

static void log_message(Bridge *b, const char *level, const char *fmt, ...)
    G_GNUC_PRINTF(3, 4);

static void log_message(Bridge *b, const char *level, const char *fmt, ...)
{
    va_list ap;

    (void)b;
    fprintf(stderr, "%s: %s: ", APP_NAME, level);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

#define LOG_ERR(b, ...) log_message((b), "ERROR", __VA_ARGS__)
#define LOG_INFO(b, ...) log_message((b), "INFO", __VA_ARGS__)
#define LOG_DEBUG(b, ...)                        \
    do {                                         \
        if ((b)->debug)                          \
            log_message((b), "DEBUG", __VA_ARGS__); \
    } while (0)

static gboolean fcitx_ensure_ic(Bridge *b, gboolean quiet);
static void fcitx_destroy_ic(Bridge *b, gboolean quiet);
static void schedule_retry(Bridge *b);
static void cancel_retry(Bridge *b);
static void drop_context(Bridge *b, gboolean focus_out);
static void wayland_flush(Bridge *b);
static void panel_hide(Bridge *b);

/* -------------------------------------------------------------------------- */
/* Fcitx 4 D-Bus                                                               */
/* -------------------------------------------------------------------------- */

static GVariant *fcitx_call(Bridge *b,
                            const gchar *path,
                            const gchar *iface,
                            const gchar *method,
                            GVariant *params,
                            const GVariantType *reply_type,
                            GError **error)
{
    if (!b->bus) {
        if (params)
            g_variant_unref(g_variant_ref_sink(params));
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                            "D-Bus session bus is not connected");
        return NULL;
    }

    return g_dbus_connection_call_sync(b->bus,
                                       FCITX_SERVICE,
                                       path,
                                       iface,
                                       method,
                                       params,
                                       reply_type,
                                       G_DBUS_CALL_FLAGS_NONE,
                                       FCITX_CALL_TIMEOUT_MS,
                                       NULL,
                                       error);
}

static gboolean fcitx_call_void(Bridge *b,
                                const gchar *path,
                                const gchar *iface,
                                const gchar *method,
                                GVariant *params,
                                const gchar *description,
                                gboolean quiet)
{
    GError *error = NULL;
    GVariant *reply = fcitx_call(b, path, iface, method, params, NULL, &error);

    if (reply)
        g_variant_unref(reply);

    if (error) {
        if (quiet)
            LOG_DEBUG(b, "%s failed: %s", description, error->message);
        else
            LOG_ERR(b, "%s failed: %s", description, error->message);
        g_error_free(error);
        return FALSE;
    }
    return TRUE;
}

static gboolean fcitx_focus_in(Bridge *b, gboolean quiet)
{
    if (b->icid < 0 || !b->ic_path)
        return FALSE;
    if (!fcitx_call_void(b, b->ic_path, FCITX_IC_IFACE, "FocusIn", NULL,
                         "FocusIn", quiet))
        return FALSE;
    b->ic_focused = TRUE;
    return TRUE;
}

static gboolean fcitx_focus_out(Bridge *b, gboolean quiet)
{
    gboolean ok = TRUE;

    if (b->icid >= 0 && b->ic_path && b->ic_focused) {
        ok = fcitx_call_void(b, b->ic_path, FCITX_IC_IFACE, "FocusOut", NULL,
                             "FocusOut", quiet);
    }
    b->ic_focused = FALSE;
    return ok;
}

static void fcitx_destroy_ic(Bridge *b, gboolean quiet)
{
    if (b->icid < 0)
        return;

    if (b->ic_focused)
        fcitx_focus_out(b, quiet);

    if (b->ic_path) {
        fcitx_call_void(b, b->ic_path, FCITX_IC_IFACE, "DestroyIC", NULL,
                        "DestroyIC", quiet);
    }

    LOG_DEBUG(b, "Destroyed Fcitx input context %d", b->icid);
    b->icid = -1;
    g_clear_pointer(&b->ic_path, g_free);
    b->ic_focused = FALSE;
}

static gboolean fcitx_create_ic(Bridge *b, gboolean quiet)
{
    GError *error = NULL;
    GVariant *reply;
    gint32 icid = -1;
    gboolean enabled = FALSE;
    guint32 keyval1 = 0;
    guint32 state1 = 0;
    guint32 keyval2 = 0;
    guint32 state2 = 0;

    reply = fcitx_call(b,
                       FCITX_IM_PATH,
                       FCITX_IM_IFACE,
                       "CreateICv3",
                       g_variant_new("(si)", APP_NAME, (gint32)getpid()),
                       G_VARIANT_TYPE("(ibuuuu)"),
                       &error);
    if (!reply) {
        if (quiet) {
            LOG_DEBUG(b, "CreateICv3 failed: %s",
                      error ? error->message : "unknown error");
        } else {
            LOG_ERR(b, "CreateICv3 failed: %s",
                    error ? error->message : "unknown error");
        }
        g_clear_error(&error);
        return FALSE;
    }

    g_variant_get(reply, "(ibuuuu)", &icid, &enabled,
                  &keyval1, &state1, &keyval2, &state2);
    g_variant_unref(reply);

    if (icid < 0) {
        if (!quiet)
            LOG_ERR(b, "CreateICv3 returned an invalid input context id %d", icid);
        return FALSE;
    }

    b->icid = icid;
    b->ic_path = g_strdup_printf("/inputcontext_%d", (int)icid);
    b->ic_focused = FALSE;
    LOG_DEBUG(b,
              "Created Fcitx input context %d (enabled=%s, trigger1=0x%x/0x%x, trigger2=0x%x/0x%x)",
              (int)icid, enabled ? "yes" : "no",
              keyval1, state1, keyval2, state2);

    if (!fcitx_call_void(b, b->ic_path, FCITX_IC_IFACE, "SetCapacity",
                         g_variant_new("(u)", (guint32)FCITX_CAPACITY_PREEDIT),
                         "SetCapacity(CAPACITY_PREEDIT)", quiet)) {
        fcitx_destroy_ic(b, TRUE);
        return FALSE;
    }

    return TRUE;
}

static gboolean fcitx_ensure_ic(Bridge *b, gboolean quiet)
{
    if (!b->context)
        return FALSE;

    if (b->icid >= 0) {
        if (b->ic_focused)
            return TRUE;
        if (fcitx_focus_in(b, quiet))
            return TRUE;
        LOG_DEBUG(b, "Could not refocus the existing Fcitx input context");
        fcitx_destroy_ic(b, TRUE);
    }

    if (!fcitx_create_ic(b, quiet))
        return FALSE;

    if (!fcitx_focus_in(b, quiet)) {
        if (!quiet)
            LOG_ERR(b, "Could not focus the new Fcitx input context");
        fcitx_destroy_ic(b, TRUE);
        return FALSE;
    }

    return TRUE;
}

static gboolean fcitx_retry_cb(gpointer data)
{
    Bridge *b = data;

    if (!b->context) {
        b->retry_id = 0;
        return G_SOURCE_REMOVE;
    }

    if (fcitx_ensure_ic(b, TRUE)) {
        b->retry_id = 0;
        LOG_INFO(b, "Fcitx became available and the input context is ready");
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

static void schedule_retry(Bridge *b)
{
    if (!b->context || b->retry_id)
        return;
    LOG_DEBUG(b, "Fcitx is unavailable; retrying in one second");
    b->retry_id = g_timeout_add_seconds(1, fcitx_retry_cb, b);
}

static void cancel_retry(Bridge *b)
{
    if (b->retry_id) {
        g_source_remove(b->retry_id);
        b->retry_id = 0;
    }
}

static gboolean fcitx_process_key(Bridge *b,
                                  guint32 keyval,
                                  guint32 keycode,
                                  guint32 state,
                                  gboolean pressed,
                                  guint32 time)
{
    GError *error = NULL;
    GVariant *reply;
    gint32 ret = 0;

    if (b->icid < 0 || !b->ic_path)
        return FALSE;

    reply = fcitx_call(b,
                       b->ic_path,
                       FCITX_IC_IFACE,
                       "ProcessKeyEvent",
                       g_variant_new("(uuuiu)",
                                     keyval,
                                     keycode,
                                     state,
                                     (gint32)(pressed ? FCITX_PRESS_KEY : FCITX_RELEASE_KEY),
                                     time),
                       G_VARIANT_TYPE("(i)"),
                       &error);
    if (!reply) {
        LOG_ERR(b, "ProcessKeyEvent failed: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        fcitx_destroy_ic(b, TRUE);
        schedule_retry(b);
        return FALSE;
    }

    g_variant_get(reply, "(i)", &ret);
    g_variant_unref(reply);

    LOG_DEBUG(b, "ProcessKeyEvent(keyval=0x%x, keycode=%u, state=0x%x, %s) -> %d",
              keyval, keycode, state, pressed ? "press" : "release", ret);
    return ret != 0;
}

/* -------------------------------------------------------------------------- */
/* Wayland helpers                                                             */
/* -------------------------------------------------------------------------- */

static void wayland_flush(Bridge *b)
{
    if (!b->display)
        return;
    if (wl_display_flush(b->display) < 0 && errno != EAGAIN) {
        LOG_ERR(b, "Wayland flush failed: %s", strerror(errno));
    }
}

static void send_preedit(Bridge *b, const gchar *text, gint32 cursor)
{
    gsize len;

    if (!b->context)
        return;

    if (!text)
        text = "";

    len = strlen(text);
    if (len == 0) {
        cursor = -1;
    } else if (cursor < 0) {
        cursor = -1;
    } else if ((gsize)cursor > len) {
        cursor = (gint32)len;
    }

    zwp_input_method_context_v1_preedit_cursor(b->context, cursor);
    zwp_input_method_context_v1_preedit_string(b->context, b->serial, text, "");
    wayland_flush(b);
}

static void drop_context(Bridge *b, gboolean focus_out)
{
    struct zwp_input_method_context_v1 *context = b->context;
    struct wl_keyboard *keyboard = b->keyboard;

    b->context = NULL;
    b->keyboard = NULL;
    b->serial = 0;
    b->last_time = 0;
    cancel_retry(b);
    panel_hide(b);

    if (focus_out && b->icid >= 0)
        fcitx_focus_out(b, TRUE);

    if (keyboard)
        wl_keyboard_destroy(keyboard);
    if (context)
        wl_proxy_destroy((struct wl_proxy *)context);
}

/* -------------------------------------------------------------------------- */
/* Candidate window mirroring                                                  */
/* -------------------------------------------------------------------------- */

static int mirror_x11_error_handler(Display *display, XErrorEvent *event)
{
    (void)display;
    (void)event;
    return 0;
}

static guint8 mirror_color_channel(unsigned long value, unsigned long mask)
{
    unsigned long m = mask;
    unsigned long channel;
    unsigned int shift = 0;
    unsigned int bits = 0;

    if (!mask)
        return 0;
    while (!(m & 1UL)) {
        m >>= 1;
        shift++;
    }
    while (m & 1UL) {
        m >>= 1;
        bits++;
    }
    channel = value >> shift;
    if (bits <= 8)
        channel = (channel * 255UL) / ((1UL << bits) - 1UL);
    else
        channel >>= (bits - 8);
    return (guint8)(channel & 0xff);
}

static gboolean mirror_open_x11(Bridge *b)
{
    if (b->xdisplay)
        return TRUE;
    if (b->x11_failed)
        return FALSE;

    b->xdisplay = XOpenDisplay(NULL);
    if (!b->xdisplay) {
        b->x11_failed = TRUE;
        LOG_ERR(b, "Could not open the X11 display for candidate mirroring; "
                   "candidate windows will not be shown");
        return FALSE;
    }
    XSetErrorHandler(mirror_x11_error_handler);
    LOG_INFO(b, "Opened X11 display for candidate mirroring");
    return TRUE;
}

static gboolean mirror_is_candidate(Bridge *b,
                                    Window window,
                                    const XWindowAttributes *attr,
                                    gboolean *is_cpis)
{
    XClassHint hint = {NULL, NULL};
    gchar *title = NULL;
    gboolean cpis = FALSE;
    gboolean fcitx = FALSE;
    gboolean matched = FALSE;

    if (!attr || attr->width <= 0 || attr->height <= 0)
        return FALSE;

    if (XGetClassHint(b->xdisplay, window, &hint)) {
        if (hint.res_name) {
            if (g_ascii_strcasecmp(hint.res_name, "cpis-panel-service") == 0)
                cpis = TRUE;
            else if (g_ascii_strcasecmp(hint.res_name, "fcitx") == 0)
                fcitx = TRUE;
        }
        if (hint.res_class) {
            if (g_ascii_strcasecmp(hint.res_class, "cpis-panel-service") == 0)
                cpis = TRUE;
            else if (g_ascii_strcasecmp(hint.res_class, "fcitx") == 0)
                fcitx = TRUE;
        }
        if (hint.res_name)
            XFree(hint.res_name);
        if (hint.res_class)
            XFree(hint.res_class);
    }

    if (cpis && attr->height >= CANDIDATE_CPIS_MIN_HEIGHT) {
        *is_cpis = TRUE;
        matched = TRUE;
    } else if (fcitx) {
        if (XFetchName(b->xdisplay, window, &title) && title &&
            g_ascii_strcasecmp(title, "Fcitx Input Window") == 0) {
            *is_cpis = FALSE;
            matched = TRUE;
        }
        if (title)
            XFree(title);
    }

    return matched;
}

static gboolean mirror_window_usable(const XWindowAttributes *attr,
                                     gboolean is_cpis)
{
    gint min_height = is_cpis
                          ? CANDIDATE_CPIS_MIN_HEIGHT
                          : CANDIDATE_FCITX_MIN_HEIGHT;

    return attr &&
           attr->map_state == IsViewable &&
           attr->width > 0 &&
           attr->height >= min_height &&
           attr->width <= 4096 &&
           attr->height <= 2048;
}

static Window mirror_scan_candidate(Bridge *b, gboolean *is_cpis)
{
    Window root_return = None;
    Window parent_return = None;
    Window *children = NULL;
    Window best_view_cpis = None;
    Window best_view_other = None;
    Window best_hidden_cpis = None;
    Window best_hidden_other = None;
    unsigned int nchildren = 0;
    unsigned int i;

    *is_cpis = FALSE;
    if (!XQueryTree(b->xdisplay,
                    DefaultRootWindow(b->xdisplay),
                    &root_return,
                    &parent_return,
                    &children,
                    &nchildren))
        return None;

    for (i = 0; i < nchildren; i++) {
        XWindowAttributes attr;
        gboolean cpis = FALSE;

        if (!XGetWindowAttributes(b->xdisplay, children[i], &attr))
            continue;
        if (!mirror_is_candidate(b, children[i], &attr, &cpis))
            continue;

        if (attr.map_state == IsViewable) {
            if (cpis) {
                if (!best_view_cpis)
                    best_view_cpis = children[i];
            } else if (!best_view_other) {
                best_view_other = children[i];
            }
        } else {
            if (cpis) {
                if (!best_hidden_cpis)
                    best_hidden_cpis = children[i];
            } else if (!best_hidden_other) {
                best_hidden_other = children[i];
            }
        }
    }
    if (children)
        XFree(children);

    if (best_view_cpis) {
        *is_cpis = TRUE;
        return best_view_cpis;
    }
    if (best_view_other) {
        *is_cpis = FALSE;
        return best_view_other;
    }
    if (best_hidden_cpis) {
        *is_cpis = TRUE;
        return best_hidden_cpis;
    }
    if (best_hidden_other) {
        *is_cpis = FALSE;
        return best_hidden_other;
    }
    return None;
}

static void panel_buffer_release(void *data, struct wl_buffer *buffer)
{
    PanelBuffer *entry = data;

    (void)buffer;
    entry->busy = FALSE;
}

static const struct wl_buffer_listener panel_buffer_listener = {
    .release = panel_buffer_release,
};

static void panel_destroy_buffer(Bridge *b, PanelBuffer *entry)
{
    PanelBuffer **link = &b->panel_buffers;

    while (*link && *link != entry)
        link = &(*link)->next;
    if (*link)
        *link = entry->next;

    if (entry->wl_buffer)
        wl_buffer_destroy(entry->wl_buffer);
    if (entry->data)
        munmap(entry->data, entry->size);
    g_free(entry);
}

static void panel_destroy_buffers(Bridge *b)
{
    while (b->panel_buffers)
        panel_destroy_buffer(b, b->panel_buffers);
}

static PanelBuffer *panel_create_buffer(Bridge *b, gint width, gint height)
{
    gint stride;
    gsize size;
    gint fd;
    gpointer data;
    struct wl_shm_pool *pool;
    struct wl_buffer *buffer;
    PanelBuffer *entry;

    if (!b->shm || width <= 0 || height <= 0 ||
        width > 4096 || height > 2048)
        return NULL;

    stride = width * 4;
    size = (gsize)stride * (gsize)height;
    fd = memfd_create("fcitx4-wayland-bridge-panel", MFD_CLOEXEC);
    if (fd < 0) {
        LOG_ERR(b, "Could not create shared memory for candidate mirror: %s",
                strerror(errno));
        return NULL;
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        LOG_ERR(b, "Could not size shared memory for candidate mirror: %s",
                strerror(errno));
        close(fd);
        return NULL;
    }
    data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        LOG_ERR(b, "Could not map shared memory for candidate mirror: %s",
                strerror(errno));
        close(fd);
        return NULL;
    }

    pool = wl_shm_create_pool(b->shm, fd, (gint32)size);
    if (!pool) {
        munmap(data, size);
        close(fd);
        return NULL;
    }
    buffer = wl_shm_pool_create_buffer(pool,
                                       0,
                                       width,
                                       height,
                                       stride,
                                       WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!buffer) {
        munmap(data, size);
        return NULL;
    }

    entry = g_new0(PanelBuffer, 1);
    entry->wl_buffer = buffer;
    entry->data = data;
    entry->size = size;
    entry->width = width;
    entry->height = height;
    wl_buffer_add_listener(buffer, &panel_buffer_listener, entry);
    entry->next = b->panel_buffers;
    b->panel_buffers = entry;
    return entry;
}

static PanelBuffer *panel_acquire_buffer(Bridge *b, gint width, gint height)
{
    PanelBuffer *entry;
    PanelBuffer *reusable = NULL;
    guint count = 0;

    for (entry = b->panel_buffers; entry; entry = entry->next) {
        count++;
        if (entry->busy)
            continue;
        if (entry->width == width && entry->height == height)
            return entry;
        if (!reusable)
            reusable = entry;
    }

    if (reusable) {
        panel_destroy_buffer(b, reusable);
        count--;
    } else if (count >= MIRROR_MAX_BUFFERS) {
        return NULL;
    }
    return panel_create_buffer(b, width, height);
}

static void panel_hide(Bridge *b)
{
    if (!b->panel_surface || !b->panel_visible)
        return;

    wl_surface_attach(b->panel_surface, NULL, 0, 0);
    wl_surface_commit(b->panel_surface);
    b->panel_visible = FALSE;
    wayland_flush(b);
    LOG_DEBUG(b, "Hid candidate window mirror");
}

static gboolean panel_present_image(Bridge *b, XImage *image)
{
    gint width = image->width;
    gint height = image->height;
    gboolean size_changed;
    gboolean attach;
    guint32 hash = 2166136261u;
    guint32 *pixels;
    PanelBuffer *entry;
    gint x;
    gint y;

    if (width <= 0 || height <= 0 || width > 4096 || height > 2048)
        return FALSE;

    size_changed = b->panel_width != width ||
                   b->panel_height != height;
    entry = panel_acquire_buffer(b, width, height);
    if (!entry)
        return FALSE;

    pixels = entry->data;
    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            unsigned long pixel = XGetPixel(image, x, y);
            guint8 r = mirror_color_channel(pixel, image->red_mask);
            guint8 g = mirror_color_channel(pixel, image->green_mask);
            guint8 bl = mirror_color_channel(pixel, image->blue_mask);
            guint32 out = 0xff000000u |
                          ((guint32)r << 16) |
                          ((guint32)g << 8) |
                          (guint32)bl;
            pixels[(gsize)y * (gsize)width + (gsize)x] = out;
            hash = (hash ^ out) * 16777619u;
        }
    }

    attach = !b->panel_visible || size_changed || hash != b->panel_hash;
    if (attach) {
        gboolean was_visible = b->panel_visible;

        wl_surface_attach(b->panel_surface, entry->wl_buffer, 0, 0);
        wl_surface_damage(b->panel_surface, 0, 0, width, height);
        wl_surface_commit(b->panel_surface);
        entry->busy = TRUE;
        b->panel_visible = TRUE;
        b->panel_width = width;
        b->panel_height = height;
        b->panel_hash = hash;
        if (was_visible)
            LOG_DEBUG(b, "Mirroring candidate window (%dx%d)", width, height);
        else
            LOG_INFO(b, "Showing candidate window mirror (%dx%d)", width, height);
        wayland_flush(b);
    }
    return TRUE;
}

static void try_create_panel(Bridge *b)
{
    if (b->panel_surface ||
        !b->compositor ||
        !b->shm ||
        !b->input_panel ||
        !b->input_method)
        return;

    b->panel_surface = wl_compositor_create_surface(b->compositor);
    if (!b->panel_surface) {
        LOG_ERR(b, "Could not create the candidate mirror surface");
        return;
    }
    b->panel_role = zwp_input_panel_v1_get_input_panel_surface(
        b->input_panel, b->panel_surface);
    if (!b->panel_role) {
        LOG_ERR(b, "Could not create the input-panel surface role");
        wl_surface_destroy(b->panel_surface);
        b->panel_surface = NULL;
        return;
    }
    zwp_input_panel_surface_v1_set_overlay_panel(b->panel_role);
    LOG_INFO(b, "Created input-panel overlay surface for candidate mirroring");
    wayland_flush(b);
}

static gboolean mirror_poll_cb(gpointer data)
{
    Bridge *b = data;
    XWindowAttributes attr;
    XImage *image;
    gboolean viewable = FALSE;
    gboolean need_scan = FALSE;
    gboolean is_cpis = FALSE;

    if (!b->panel_surface)
        return G_SOURCE_CONTINUE;

    if (!b->context || b->icid < 0 || !b->ic_focused) {
        panel_hide(b);
        return G_SOURCE_CONTINUE;
    }
    if (!mirror_open_x11(b)) {
        panel_hide(b);
        return G_SOURCE_CONTINUE;
    }

    b->x11_poll_counter++;

    if (b->candidate_window != None) {
        if (!XGetWindowAttributes(b->xdisplay, b->candidate_window, &attr)) {
            b->candidate_window = None;
            need_scan = TRUE;
        } else {
            viewable = mirror_window_usable(&attr, b->candidate_is_cpis);
        }
    }

    if (b->candidate_window == None) {
        if ((b->x11_poll_counter % CANDIDATE_DISCOVERY_POLLS) == 1)
            need_scan = TRUE;
    } else if (!viewable &&
               (b->x11_poll_counter % CANDIDATE_RESCAN_POLLS) == 0) {
        need_scan = TRUE;
    }

    if (need_scan) {
        Window found = mirror_scan_candidate(b, &is_cpis);
        if (found != None) {
            if (found != b->candidate_window) {
                LOG_INFO(b, "Found candidate X11 window 0x%lx (%s)",
                         (unsigned long)found,
                         is_cpis ? "cpis-panel-service" : "fcitx");
            }
            b->candidate_window = found;
            b->candidate_is_cpis = is_cpis;
            if (XGetWindowAttributes(b->xdisplay, found, &attr)) {
                viewable = mirror_window_usable(&attr, is_cpis);
            } else {
                b->candidate_window = None;
                viewable = FALSE;
            }
        } else if (b->candidate_window == None) {
            viewable = FALSE;
        }
    }

    if (!viewable) {
        panel_hide(b);
        return G_SOURCE_CONTINUE;
    }
    image = XGetImage(b->xdisplay,
                      b->candidate_window,
                      0, 0,
                      (unsigned int)attr.width,
                      (unsigned int)attr.height,
                      AllPlanes,
                      ZPixmap);
    if (!image) {
        LOG_DEBUG(b, "XGetImage failed for candidate window 0x%lx",
                  (unsigned long)b->candidate_window);
        return G_SOURCE_CONTINUE;
    }
    panel_present_image(b, image);
    XDestroyImage(image);
    return G_SOURCE_CONTINUE;
}

static void panel_cleanup(Bridge *b)
{
    if (b->x11_poll_id) {
        g_source_remove(b->x11_poll_id);
        b->x11_poll_id = 0;
    }
    panel_hide(b);
    if (b->panel_role) {
        zwp_input_panel_surface_v1_destroy(b->panel_role);
        b->panel_role = NULL;
    }
    if (b->panel_surface) {
        wl_surface_destroy(b->panel_surface);
        b->panel_surface = NULL;
    }
    panel_destroy_buffers(b);
    if (b->xdisplay) {
        XCloseDisplay(b->xdisplay);
        b->xdisplay = NULL;
    }
    if (b->compositor) {
        wl_proxy_destroy((struct wl_proxy *)b->compositor);
        b->compositor = NULL;
    }
    if (b->shm) {
        wl_proxy_destroy((struct wl_proxy *)b->shm);
        b->shm = NULL;
    }
    if (b->input_panel) {
        wl_proxy_destroy((struct wl_proxy *)b->input_panel);
        b->input_panel = NULL;
    }
}

/* -------------------------------------------------------------------------- */
/* Fcitx signal handling                                                       */
/* -------------------------------------------------------------------------- */

static void handle_formatted_preedit(Bridge *b, GVariant *parameters)
{
    GVariant *items;
    GVariant *cursor_value;
    GVariantIter *iter;
    GVariant *item;
    GString *text;
    gint32 cursor = -1;

    items = g_variant_get_child_value(parameters, 0);
    cursor_value = g_variant_get_child_value(parameters, 1);
    g_variant_get(cursor_value, "i", &cursor);
    g_variant_unref(cursor_value);

    text = g_string_new(NULL);
    iter = g_variant_iter_new(items);
    while ((item = g_variant_iter_next_value(iter))) {
        const gchar *segment = NULL;
        gint32 format = 0;

        g_variant_get(item, "(&si)", &segment, &format);
        (void)format;
        if (segment)
            g_string_append(text, segment);
        g_variant_unref(item);
    }
    g_variant_iter_free(iter);
    g_variant_unref(items);

    send_preedit(b, text->str, cursor);
    g_string_free(text, TRUE);
}

static void fcitx_signal_cb(GDBusConnection *connection,
                            const gchar *sender_name,
                            const gchar *object_path,
                            const gchar *interface_name,
                            const gchar *signal_name,
                            GVariant *parameters,
                            gpointer user_data)
{
    Bridge *b = user_data;
    gboolean is_current_ic;

    (void)connection;
    (void)sender_name;
    (void)interface_name;

    is_current_ic = b->context && b->ic_path && object_path &&
                    strcmp(object_path, b->ic_path) == 0;
    if (!is_current_ic) {
        LOG_DEBUG(b, "Ignoring Fcitx signal %s from %s",
                  signal_name, object_path ? object_path : "(null)");
        return;
    }

    if (strcmp(signal_name, "CommitString") == 0) {
        const gchar *text;

        g_variant_get(parameters, "(&s)", &text);
        LOG_DEBUG(b, "CommitString: \"%s\"", text);
        if (text && *text) {
            zwp_input_method_context_v1_commit_string(b->context, b->serial, text);
            wayland_flush(b);
        }
    } else if (strcmp(signal_name, "UpdatePreedit") == 0) {
        const gchar *text;
        gint32 cursor;

        g_variant_get(parameters, "(&si)", &text, &cursor);
        LOG_DEBUG(b, "UpdatePreedit: \"%s\" cursor=%d", text, (int)cursor);
        send_preedit(b, text, cursor);
    } else if (strcmp(signal_name, "UpdateFormattedPreedit") == 0) {
        /* Not requested through SetCapacity, but handle it defensively. */
        handle_formatted_preedit(b, parameters);
    } else if (strcmp(signal_name, "ForwardKey") == 0) {
        guint32 keyval = 0;
        guint32 state = 0;
        gint32 type = FCITX_PRESS_KEY;

        g_variant_get(parameters, "(uui)", &keyval, &state, &type);
        LOG_DEBUG(b, "ForwardKey: keyval=0x%x state=0x%x type=%d",
                  keyval, state, (int)type);

        zwp_input_method_context_v1_keysym(b->context,
                                           b->serial,
                                           b->last_time,
                                           keyval,
                                           type == FCITX_PRESS_KEY
                                               ? WL_KEYBOARD_KEY_STATE_PRESSED
                                               : WL_KEYBOARD_KEY_STATE_RELEASED,
                                           state);
        wayland_flush(b);
    } else if (strcmp(signal_name, "CurrentIM") == 0) {
        const gchar *name = "";
        const gchar *unique_name = "";
        const gchar *lang = "";

        g_variant_get(parameters, "(&s&s&s)", &name, &unique_name, &lang);
        LOG_DEBUG(b, "CurrentIM: %s (%s, %s)", name, unique_name, lang);
    } else if (strcmp(signal_name, "DeleteSurroundingText") == 0) {
        LOG_DEBUG(b, "Ignoring DeleteSurroundingText (not advertised)");
    } else if (strcmp(signal_name, "UpdateClientSideUI") == 0) {
        LOG_DEBUG(b, "Ignoring UpdateClientSideUI (not advertised)");
    } else if (strcmp(signal_name, "EnableIM") == 0 ||
               strcmp(signal_name, "CloseIM") == 0) {
        LOG_DEBUG(b, "Fcitx signal %s", signal_name);
    } else {
        LOG_DEBUG(b, "Unhandled Fcitx signal %s", signal_name);
    }
}

/* -------------------------------------------------------------------------- */
/* Grabbed keyboard                                                           */
/* -------------------------------------------------------------------------- */

static void keyboard_keymap(void *data,
                            struct wl_keyboard *keyboard,
                            uint32_t format,
                            int32_t fd,
                            uint32_t size)
{
    Bridge *b = data;
    char *map;
    char *copy;
    struct xkb_keymap *keymap;
    struct xkb_state *state;

    (void)keyboard;

    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        LOG_DEBUG(b, "Ignoring keymap format %u", format);
        close(fd);
        return;
    }

    if (size == 0 || !b->xkb_context) {
        close(fd);
        return;
    }

    map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        LOG_ERR(b, "Could not map the Wayland keymap: %s", strerror(errno));
        close(fd);
        return;
    }

    /* mmap() memory is not necessarily NUL terminated as far as C is
     * concerned, so make a copy before passing it to libxkbcommon. */
    copy = g_strndup(map, size);
    munmap(map, size);
    close(fd);

    keymap = xkb_keymap_new_from_string(b->xkb_context,
                                        copy,
                                        XKB_KEYMAP_FORMAT_TEXT_V1,
                                        XKB_KEYMAP_COMPILE_NO_FLAGS);
    g_free(copy);
    if (!keymap) {
        LOG_ERR(b, "Could not compile the Wayland keymap");
        return;
    }

    state = xkb_state_new(keymap);
    if (!state) {
        LOG_ERR(b, "Could not create the XKB state");
        xkb_keymap_unref(keymap);
        return;
    }

    if (b->xkb_state)
        xkb_state_unref(b->xkb_state);
    if (b->xkb_keymap)
        xkb_keymap_unref(b->xkb_keymap);

    b->xkb_keymap = keymap;
    b->xkb_state = state;
    LOG_DEBUG(b, "Loaded XKB keymap (%u bytes)", size);
}

static void keyboard_enter(void *data,
                           struct wl_keyboard *keyboard,
                           uint32_t serial,
                           struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
    (void)keys;
}

static void keyboard_leave(void *data,
                           struct wl_keyboard *keyboard,
                           uint32_t serial,
                           struct wl_surface *surface)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
}

static void keyboard_key(void *data,
                         struct wl_keyboard *keyboard,
                         uint32_t serial,
                         uint32_t time,
                         uint32_t key,
                         uint32_t state)
{
    Bridge *b = data;
    gboolean pressed = state != WL_KEYBOARD_KEY_STATE_RELEASED;
    guint32 keycode = key + 8; /* evdev -> X11/XKB keycode */
    xkb_keysym_t sym = XKB_KEY_NoSymbol;
    guint32 mods = 0;

    (void)keyboard;

    b->last_time = time;

    if (!b->context)
        return;

    if (b->xkb_state) {
        /* The wl_keyboard::modifiers event is the authority for the XKB
         * modifier and layout state.  Do not call xkb_state_update_key() here:
         * xkbcommon documents that update_key() and update_mask() should not
         * be mixed, and QtWayland uses the same update_mask()-only approach. */
        sym = xkb_state_key_get_one_sym(b->xkb_state, keycode);
        mods = (guint32)xkb_state_serialize_mods(b->xkb_state,
                                                 XKB_STATE_MODS_EFFECTIVE);
    }

    if (b->icid >= 0 && sym != XKB_KEY_NoSymbol) {
        gboolean consumed = fcitx_process_key(b, (guint32)sym, keycode, mods,
                                              pressed, time);
        if (consumed)
            return;
    } else if (b->icid < 0) {
        /* If Fcitx was not ready at activation time, keep forwarding keys
         * normally and let the retry timer establish the input context. */
        schedule_retry(b);
    }

    /* The key was not consumed by Fcitx: forward the original wl_keyboard
     * event so that the focused client keeps normal keyboard behavior. */
    LOG_DEBUG(b, "Forwarding key to client: key=%u state=%u", key, state);
    zwp_input_method_context_v1_key(b->context, serial, time, key, state);
    wayland_flush(b);
}

static void keyboard_modifiers(void *data,
                               struct wl_keyboard *keyboard,
                               uint32_t serial,
                               uint32_t depressed,
                               uint32_t latched,
                               uint32_t locked,
                               uint32_t group)
{
    Bridge *b = data;

    (void)keyboard;

    if (b->xkb_state) {
        xkb_state_update_mask(b->xkb_state,
                              depressed, latched, locked,
                              0, 0, group);
    }

    if (!b->context)
        return;

    zwp_input_method_context_v1_modifiers(b->context,
                                          serial,
                                          depressed, latched, locked, group);
    wayland_flush(b);
}

static void keyboard_repeat_info(void *data,
                                 struct wl_keyboard *keyboard,
                                 int32_t rate,
                                 int32_t delay)
{
    (void)data;
    (void)keyboard;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

/* -------------------------------------------------------------------------- */
/* Input method context                                                        */
/* -------------------------------------------------------------------------- */

static void context_surrounding_text(void *data,
                                     struct zwp_input_method_context_v1 *context,
                                     const char *text,
                                     uint32_t cursor,
                                     uint32_t anchor)
{
    Bridge *b = data;

    (void)context;
    (void)text;
    (void)cursor;
    (void)anchor;
    LOG_DEBUG(b, "Ignoring surrounding_text (not advertised)");
}

static void context_reset(void *data,
                          struct zwp_input_method_context_v1 *context)
{
    Bridge *b = data;

    (void)context;
    LOG_DEBUG(b, "Client requested input context reset");

    if (b->icid >= 0) {
        if (!fcitx_call_void(b, b->ic_path, FCITX_IC_IFACE, "Reset", NULL,
                             "Reset", TRUE)) {
            fcitx_destroy_ic(b, TRUE);
            schedule_retry(b);
        }
    }
}

static void context_content_type(void *data,
                                 struct zwp_input_method_context_v1 *context,
                                 uint32_t hint,
                                 uint32_t purpose)
{
    Bridge *b = data;

    (void)context;
    LOG_DEBUG(b, "content_type hint=0x%x purpose=%u", hint, purpose);
}

static void context_invoke_action(void *data,
                                  struct zwp_input_method_context_v1 *context,
                                  uint32_t button,
                                  uint32_t index)
{
    Bridge *b = data;

    (void)context;
    (void)button;
    (void)index;
    LOG_DEBUG(b, "Ignoring invoke_action");
}

static void context_commit_state(void *data,
                                 struct zwp_input_method_context_v1 *context,
                                 uint32_t serial)
{
    Bridge *b = data;

    (void)context;
    b->serial = serial;
    LOG_DEBUG(b, "commit_state serial=%u", serial);
}

static void context_preferred_language(void *data,
                                       struct zwp_input_method_context_v1 *context,
                                       const char *language)
{
    Bridge *b = data;

    (void)context;
    LOG_DEBUG(b, "preferred_language=%s", language ? language : "(null)");
}

static const struct zwp_input_method_context_v1_listener context_listener = {
    .surrounding_text = context_surrounding_text,
    .reset = context_reset,
    .content_type = context_content_type,
    .invoke_action = context_invoke_action,
    .commit_state = context_commit_state,
    .preferred_language = context_preferred_language,
};

static void input_method_activate(void *data,
                                  struct zwp_input_method_v1 *input_method,
                                  struct zwp_input_method_context_v1 *context)
{
    Bridge *b = data;
    struct wl_keyboard *keyboard;

    (void)input_method;

    if (!context)
        return;

    if (b->context) {
        LOG_DEBUG(b, "Received a new activation while a context is active");
        drop_context(b, TRUE);
    }

    b->context = context;
    b->serial = 0;
    b->last_time = 0;
    zwp_input_method_context_v1_add_listener(context, &context_listener, b);

    keyboard = zwp_input_method_context_v1_grab_keyboard(context);
    if (keyboard) {
        b->keyboard = keyboard;
        wl_keyboard_add_listener(keyboard, &keyboard_listener, b);
    } else {
        LOG_ERR(b, "KWin did not create a keyboard grab");
    }

    LOG_DEBUG(b, "Activated Wayland input-method context");
    wayland_flush(b);

    if (fcitx_ensure_ic(b, FALSE)) {
        cancel_retry(b);
    } else {
        schedule_retry(b);
    }
}

static void input_method_deactivate(void *data,
                                    struct zwp_input_method_v1 *input_method,
                                    struct zwp_input_method_context_v1 *context)
{
    Bridge *b = data;

    (void)input_method;

    if (b->context != context) {
        LOG_DEBUG(b, "Received deactivate for an unknown context");
        if (context)
            wl_proxy_destroy((struct wl_proxy *)context);
        return;
    }

    LOG_DEBUG(b, "Deactivated Wayland input-method context");

    /* KWin destroys its side of the context immediately after sending the
     * deactivate event.  Only release our local proxies here; sending a
     * destructor request for an object the server already destroyed would be
     * a Wayland protocol error. */
    drop_context(b, TRUE);
    wayland_flush(b);
}

static const struct zwp_input_method_v1_listener input_method_listener = {
    .activate = input_method_activate,
    .deactivate = input_method_deactivate,
};

/* -------------------------------------------------------------------------- */
/* Wayland event source                                                        */
/* -------------------------------------------------------------------------- */

typedef struct {
    GSource parent;
    Bridge *bridge;
    gpointer fd_tag;
} WaylandSource;

static gboolean wayland_source_prepare(GSource *source, gint *timeout)
{
    WaylandSource *wayland_source = (WaylandSource *)source;
    Bridge *b = wayland_source->bridge;

    *timeout = -1;

    if (b->wl_prepared) {
        wayland_flush(b);
        return FALSE;
    }

    if (wl_display_prepare_read(b->display) == 0) {
        b->wl_prepared = TRUE;
        wayland_flush(b);
        return FALSE;
    }

    /* libwayland already has queued events.  Dispatch them before polling
     * again; returning TRUE makes GMainContext call dispatch immediately. */
    wl_display_dispatch_pending(b->display);
    wayland_flush(b);
    return TRUE;
}

static gboolean wayland_source_check(GSource *source)
{
    WaylandSource *wayland_source = (WaylandSource *)source;
    Bridge *b = wayland_source->bridge;
    GIOCondition revents;

    if (!b->wl_prepared)
        return FALSE;

    revents = g_source_query_unix_fd(source, wayland_source->fd_tag);
    return (revents & (G_IO_IN | G_IO_ERR | G_IO_HUP)) != 0;
}

static gboolean wayland_source_dispatch(GSource *source,
                                        GSourceFunc callback,
                                        gpointer user_data)
{
    WaylandSource *wayland_source = (WaylandSource *)source;
    Bridge *b = wayland_source->bridge;

    (void)callback;
    (void)user_data;

    if (b->wl_prepared) {
        if (wl_display_read_events(b->display) < 0) {
            b->wl_prepared = FALSE;
            LOG_ERR(b, "Wayland connection error: %s", strerror(errno));
            if (b->loop)
                g_main_loop_quit(b->loop);
            return G_SOURCE_REMOVE;
        }
        b->wl_prepared = FALSE;
    }

    if (wl_display_dispatch_pending(b->display) < 0) {
        LOG_ERR(b, "Wayland dispatch error: %s", strerror(errno));
        if (b->loop)
            g_main_loop_quit(b->loop);
        return G_SOURCE_REMOVE;
    }

    wayland_flush(b);
    return G_SOURCE_CONTINUE;
}

static void wayland_source_finalize(GSource *source)
{
    WaylandSource *wayland_source = (WaylandSource *)source;
    Bridge *b = wayland_source->bridge;

    if (b && b->wl_prepared && b->display) {
        wl_display_cancel_read(b->display);
        b->wl_prepared = FALSE;
    }
}

static GSourceFuncs wayland_source_funcs = {
    .prepare = wayland_source_prepare,
    .check = wayland_source_check,
    .dispatch = wayland_source_dispatch,
    .finalize = wayland_source_finalize,
};

static GSource *wayland_source_new(Bridge *b)
{
    GSource *source;
    WaylandSource *wayland_source;

    source = g_source_new(&wayland_source_funcs, sizeof(WaylandSource));
    wayland_source = (WaylandSource *)source;
    wayland_source->bridge = b;
    wayland_source->fd_tag = g_source_add_unix_fd(
        source,
        wl_display_get_fd(b->display),
        G_IO_IN | G_IO_ERR | G_IO_HUP);
    g_source_attach(source, NULL);
    return source;
}

/* -------------------------------------------------------------------------- */
/* Wayland registry                                                            */
/* -------------------------------------------------------------------------- */

static void registry_global(void *data,
                            struct wl_registry *registry,
                            uint32_t name,
                            const char *interface,
                            uint32_t version)
{
    Bridge *b = data;

    if (strcmp(interface, zwp_input_method_v1_interface.name) == 0 &&
        !b->input_method) {
        b->input_method = wl_registry_bind(registry,
                                           name,
                                           &zwp_input_method_v1_interface,
                                           1);
        if (b->input_method) {
            zwp_input_method_v1_add_listener(b->input_method,
                                             &input_method_listener,
                                             b);
            LOG_DEBUG(b, "Bound zwp_input_method_v1 (global %u, version %u)",
                      name, version);
        }
    } else if (strcmp(interface, wl_compositor_interface.name) == 0 &&
               !b->compositor) {
        b->compositor = wl_registry_bind(registry,
                                         name,
                                         &wl_compositor_interface,
                                         1);
        LOG_DEBUG(b, "Bound wl_compositor (global %u, version %u)",
                  name, version);
    } else if (strcmp(interface, wl_shm_interface.name) == 0 &&
               !b->shm) {
        b->shm = wl_registry_bind(registry,
                                  name,
                                  &wl_shm_interface,
                                  1);
        LOG_DEBUG(b, "Bound wl_shm (global %u, version %u)", name, version);
    } else if (strcmp(interface, zwp_input_panel_v1_interface.name) == 0 &&
               !b->input_panel) {
        b->input_panel = wl_registry_bind(registry,
                                          name,
                                          &zwp_input_panel_v1_interface,
                                          1);
        LOG_DEBUG(b, "Bound zwp_input_panel_v1 (global %u, version %u)",
                  name, version);
    }
    try_create_panel(b);
}

static void registry_global_remove(void *data,
                                   struct wl_registry *registry,
                                   uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static gboolean bridge_init_wayland(Bridge *b)
{
    b->display = wl_display_connect(NULL);
    if (!b->display) {
        LOG_ERR(b, "Could not connect to the Wayland display: %s",
                strerror(errno));
        return FALSE;
    }

    b->registry = wl_display_get_registry(b->display);
    if (!b->registry) {
        LOG_ERR(b, "Could not get the Wayland registry");
        return FALSE;
    }
    wl_registry_add_listener(b->registry, &registry_listener, b);

    if (wl_display_roundtrip(b->display) < 0) {
        LOG_ERR(b, "Wayland roundtrip failed: %s", strerror(errno));
        return FALSE;
    }
    if (wl_display_roundtrip(b->display) < 0) {
        LOG_ERR(b, "Wayland roundtrip failed: %s", strerror(errno));
        return FALSE;
    }

    if (!b->input_method) {
        LOG_ERR(b,
                "zwp_input_method_v1 is not available on this Wayland connection. "
                "This program must be launched by KWin as its input method "
                "(kwinrc [Wayland] InputMethod); running it as a normal Wayland "
                "client cannot work. See README.md for configuration.");
        return FALSE;
    }

    try_create_panel(b);
    return TRUE;
}

/* -------------------------------------------------------------------------- */
/* D-Bus setup and check mode                                                  */
/* -------------------------------------------------------------------------- */

static gboolean bridge_init_dbus(Bridge *b)
{
    GError *error = NULL;

    b->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!b->bus) {
        LOG_ERR(b, "Could not connect to the D-Bus session bus: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return FALSE;
    }

    b->fcitx_signal_id = g_dbus_connection_signal_subscribe(
        b->bus,
        FCITX_SERVICE,
        FCITX_IC_IFACE,
        NULL,
        NULL,
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        fcitx_signal_cb,
        b,
        NULL);
    return TRUE;
}

static void check_current_im(Bridge *b)
{
    GError *error = NULL;
    GVariant *reply;
    const gchar *name = NULL;

    reply = fcitx_call(b, FCITX_IM_PATH, FCITX_IM_IFACE, "GetCurrentIM",
                       NULL, G_VARIANT_TYPE("(s)"), &error);
    if (!reply) {
        printf("当前输入法: 无法获取 (%s)\n",
               error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }

    g_variant_get(reply, "(&s)", &name);
    printf("当前输入法: %s\n", name ? name : "(空)");
    g_variant_unref(reply);
}

static gboolean check_fcitx(Bridge *b)
{
    GError *error = NULL;
    gboolean ok = TRUE;

    b->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!b->bus) {
        fprintf(stderr, "检查失败: 无法连接 D-Bus 会话总线: %s\n",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return FALSE;
    }

    printf("Fcitx D-Bus 服务: %s\n", FCITX_SERVICE);
    check_current_im(b);

    if (!fcitx_create_ic(b, FALSE) ||
        !fcitx_focus_in(b, FALSE) ||
        !fcitx_focus_out(b, FALSE)) {
        fprintf(stderr,
                "检查失败: 无法创建或聚焦 Fcitx 4 输入上下文。"
                "请确认 fcitx 4 正在运行，且 D-Bus 接口可用。\n");
        fcitx_destroy_ic(b, TRUE);
        g_object_unref(b->bus);
        b->bus = NULL;
        return FALSE;
    }

    fcitx_destroy_ic(b, TRUE);
    g_object_unref(b->bus);
    b->bus = NULL;

    if (ok)
        printf("检查通过: 输入上下文创建、聚焦、失焦和销毁均成功。\n");
    return ok;
}

/* -------------------------------------------------------------------------- */
/* Main                                                                        */
/* -------------------------------------------------------------------------- */

static gboolean quit_signal_cb(gpointer data)
{
    Bridge *b = data;

    LOG_INFO(b, "Received termination signal, exiting");
    if (b->loop)
        g_main_loop_quit(b->loop);
    return G_SOURCE_CONTINUE;
}

static void print_usage(FILE *out, const char *prog)
{
    fprintf(out,
            "用法: %s [选项]\n"
            "\n"
            "将 Fcitx 4 的 D-Bus 输入上下文桥接到 KWin 的 Wayland input-method-v1。\n"
            "正常情况下由 KWin 作为输入法进程启动，不应手动运行。\n"
            "\n"
            "选项:\n"
            "  --check-fcitx  检查并测试 Fcitx 4 的 D-Bus 输入上下文接口后退出\n"
            "  --debug        输出调试日志\n"
            "  --version      显示版本信息\n"
            "  -h, --help     显示本帮助\n"
            "\n"
            "启用/禁用 KWin 集成的脚本: fcitx4-wayland-bridge-setup enable|disable\n",
            prog);
}

static void bridge_cleanup(Bridge *b)
{
    cancel_retry(b);

    if (b->sigterm_id) {
        g_source_remove(b->sigterm_id);
        b->sigterm_id = 0;
    }
    if (b->sigint_id) {
        g_source_remove(b->sigint_id);
        b->sigint_id = 0;
    }

    if (b->wayland_source) {
        g_source_destroy(b->wayland_source);
        g_source_unref(b->wayland_source);
        b->wayland_source = NULL;
    }

    if (b->context) {
        LOG_DEBUG(b, "Cleaning up active input-method context");
        drop_context(b, TRUE);
    }

    if (b->icid >= 0)
        fcitx_destroy_ic(b, TRUE);

    panel_cleanup(b);

    if (b->fcitx_signal_id) {
        g_dbus_connection_signal_unsubscribe(b->bus, b->fcitx_signal_id);
        b->fcitx_signal_id = 0;
    }

    if (b->bus) {
        g_object_unref(b->bus);
        b->bus = NULL;
    }

    if (b->input_method) {
        wl_proxy_destroy((struct wl_proxy *)b->input_method);
        b->input_method = NULL;
    }
    if (b->registry) {
        wl_registry_destroy(b->registry);
        b->registry = NULL;
    }
    if (b->display) {
        wl_display_disconnect(b->display);
        b->display = NULL;
    }

    if (b->xkb_state) {
        xkb_state_unref(b->xkb_state);
        b->xkb_state = NULL;
    }
    if (b->xkb_keymap) {
        xkb_keymap_unref(b->xkb_keymap);
        b->xkb_keymap = NULL;
    }
    if (b->xkb_context) {
        xkb_context_unref(b->xkb_context);
        b->xkb_context = NULL;
    }

    if (b->loop) {
        g_main_loop_unref(b->loop);
        b->loop = NULL;
    }
}

int main(int argc, char **argv)
{
    Bridge bridge;
    gboolean debug = FALSE;
    gboolean check_only = FALSE;
    int status = EXIT_FAILURE;
    int i;

    setlocale(LC_ALL, "");
    memset(&bridge, 0, sizeof(bridge));
    bridge.icid = -1;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 ||
            strcmp(argv[i], "-h") == 0) {
            print_usage(stdout, argv[0]);
            return EXIT_SUCCESS;
        } else if (strcmp(argv[i], "--version") == 0 ||
                   strcmp(argv[i], "-V") == 0) {
            printf("%s %s\n", APP_NAME, PROJECT_VERSION);
            return EXIT_SUCCESS;
        } else if (strcmp(argv[i], "--debug") == 0) {
            debug = TRUE;
        } else if (strcmp(argv[i], "--check-fcitx") == 0) {
            check_only = TRUE;
        } else {
            fprintf(stderr, "未知选项: %s\n\n", argv[i]);
            print_usage(stderr, argv[0]);
            return 2;
        }
    }

    bridge.debug = debug;

    if (check_only)
        return check_fcitx(&bridge) ? EXIT_SUCCESS : EXIT_FAILURE;

    /* Writing to a closed Wayland connection should produce an error return,
     * not terminate the process with SIGPIPE. */
    signal(SIGPIPE, SIG_IGN);

    bridge.loop = g_main_loop_new(NULL, FALSE);
    if (!bridge.loop) {
        fprintf(stderr, "%s: could not create the main loop\n", APP_NAME);
        return EXIT_FAILURE;
    }

    bridge.sigterm_id = g_unix_signal_add(SIGTERM, quit_signal_cb, &bridge);
    bridge.sigint_id = g_unix_signal_add(SIGINT, quit_signal_cb, &bridge);

    /* Connect D-Bus before the first Wayland roundtrip.  KWin may send the
     * first activate event during that roundtrip if a text input is already
     * active, and the activation path needs the fcitx D-Bus connection. */
    if (!bridge_init_dbus(&bridge))
        goto out;

    /* The first activate event can be delivered while bridge_init_wayland()
     * is still inside its registry roundtrip.  The keyboard keymap event can
     * follow immediately, so create the XKB context before connecting to
     * Wayland. */
    bridge.xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!bridge.xkb_context)
        LOG_ERR(&bridge, "Could not create the XKB context; keyboard input "
                         "will be forwarded without input method processing");

    if (!bridge_init_wayland(&bridge))
        goto out;

    bridge.wayland_source = wayland_source_new(&bridge);
    if (!bridge.wayland_source) {
        LOG_ERR(&bridge, "Could not create the Wayland event source");
        goto out;
    }

    bridge.x11_poll_id = g_timeout_add(MIRROR_POLL_MS,
                                       mirror_poll_cb,
                                       &bridge);
    if (!bridge.x11_poll_id)
        LOG_ERR(&bridge, "Could not start the candidate mirror timer");

    LOG_INFO(&bridge, "started; waiting for KWin to activate a text input");

    g_main_loop_run(bridge.loop);
    status = EXIT_SUCCESS;

out:
    bridge_cleanup(&bridge);
    return status;
}
