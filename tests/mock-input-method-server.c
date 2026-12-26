/*
 * Minimal fake Wayland compositor for testing fcitx4-wayland-bridge.
 *
 * It exposes zwp_input_method_v1 and sends a scripted sequence of keyboard
 * events.  The bridge is expected to:
 *   - grab the keyboard,
 *   - forward "a" to the context because Fcitx reports it as not consumed,
 *   - send preedit "测" for "b",
 *   - commit "测试" for "c",
 *   - forward Fcitx's ForwardKey for "d" as a keysym request.
 *
 * At the end it sends deactivate and destroys the context and keyboard
 * resources immediately, matching KWin 5.27's behaviour.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "input-method-unstable-v1-server-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-server.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define TEXT_SERIAL 42u
#define CANDIDATE_HEIGHT 88
#define CANDIDATE_WIDTH_1 320
#define CANDIDATE_WIDTH_2 360

static const char utf8_ce[] = "\xE6\xB5\x8B";             /* 测 */
static const char utf8_test[] = "\xE6\xB5\x8B\xE8\xAF\x95"; /* 测试 */

enum {
    STEP_WAIT_GRAB = 0,
    STEP_SEND_A,
    STEP_SEND_B,
    STEP_SEND_C,
    STEP_SEND_D,
    STEP_DEACTIVATE,
    STEP_FINISH,
};

struct MockMapping;
struct MockBuffer;
struct MockSurface;

struct MockServer {
    struct wl_display *display;
    struct wl_resource *input_method;
    struct wl_resource *context;
    struct wl_resource *keyboard;
    struct wl_event_source *timer;
    struct wl_event_source *safety;

    char *keymap;
    size_t keymap_size;

    int step;
    uint32_t key_serial;
    uint32_t time_ms;

    bool saw_grab;
    bool saw_a_press;
    bool saw_a_release;
    bool saw_preedit;
    bool saw_preedit_cursor;
    bool saw_commit;
    bool saw_keysym;
    bool bad_forwarded_key;

    bool require_panel;
    bool saw_panel_overlay;
    bool saw_panel_frame1;
    bool saw_panel_frame2;
    bool saw_panel_hidden;
    bool panel_was_visible;
    unsigned int panel_commit_count;
    unsigned int panel_hide_count;

    struct MockMapping *mappings;
    struct MockBuffer *buffers;
    struct MockSurface *surfaces;

    bool finished;
    bool final_ok;
};

typedef struct MockServer MockServer;

struct MockMapping {
    void *data;
    size_t size;
    struct MockMapping *next;
};

struct MockPool {
    MockServer *server;
    struct MockMapping *mapping;
};

struct MockBuffer {
    MockServer *server;
    struct wl_resource *resource;
    struct MockMapping *mapping;
    size_t offset;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    struct MockBuffer *next;
};

struct MockSurface {
    MockServer *server;
    struct MockBuffer *current;
    struct MockBuffer *pending;
    bool pending_changed;
    bool visible;
    bool overlay;
    struct MockSurface *next;
};

typedef struct MockMapping MockMapping;
typedef struct MockPool MockPool;
typedef struct MockBuffer MockBuffer;
typedef struct MockSurface MockSurface;

static void send_key(MockServer *s, uint32_t key, uint32_t state)
{
    if (!s->keyboard)
        return;

    s->time_ms += 5;
    s->key_serial++;
    printf("SEND key=%u state=%u serial=%u time=%u\n",
           key, state, s->key_serial, s->time_ms);
    wl_keyboard_send_key(s->keyboard,
                         s->key_serial,
                         s->time_ms,
                         key,
                         state);
}

static void send_key_pair(MockServer *s, uint32_t key)
{
    send_key(s, key, WL_KEYBOARD_KEY_STATE_PRESSED);
    send_key(s, key, WL_KEYBOARD_KEY_STATE_RELEASED);
}

static void send_keymap(MockServer *s)
{
    int fd;
    ssize_t written;

    if (!s->keyboard || !s->keymap)
        return;

    fd = memfd_create("fcitx4-bridge-test-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "mock-server: memfd_create failed: %s\n",
                strerror(errno));
        return;
    }

    written = write(fd, s->keymap, s->keymap_size);
    if (written != (ssize_t)s->keymap_size) {
        fprintf(stderr, "mock-server: keymap write failed\n");
        close(fd);
        return;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        fprintf(stderr, "mock-server: keymap lseek failed\n");
        close(fd);
        return;
    }

    wl_keyboard_send_keymap(s->keyboard,
                            WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                            fd,
                            (uint32_t)s->keymap_size);
    close(fd);

    s->key_serial++;
    wl_keyboard_send_modifiers(s->keyboard, s->key_serial, 0, 0, 0, 0);
    printf("SENT keymap+modifiers (%zu bytes)\n", s->keymap_size);
}

static void finish_test(MockServer *s)
{
    bool ok = s->saw_grab &&
              s->saw_a_press &&
              s->saw_a_release &&
              s->saw_preedit &&
              s->saw_preedit_cursor &&
              s->saw_commit &&
              s->saw_keysym &&
              !s->bad_forwarded_key;

    if (s->require_panel) {
        ok = ok &&
             s->saw_panel_overlay &&
             s->saw_panel_frame1 &&
             s->saw_panel_frame2 &&
             s->saw_panel_hidden &&
             s->panel_commit_count >= 3 &&
             s->panel_hide_count >= 2;
    }

    s->final_ok = ok;
    s->finished = true;

    if (ok) {
        printf("MOCK_PASS\n");
    } else {
        printf("MOCK_FAIL grab=%d a_press=%d a_release=%d preedit=%d "
               "preedit_cursor=%d commit=%d keysym=%d bad_forward=%d "
               "panel_overlay=%d panel_frame1=%d panel_frame2=%d "
               "panel_hidden=%d panel_commits=%u panel_hides=%u\n",
               s->saw_grab,
               s->saw_a_press,
               s->saw_a_release,
               s->saw_preedit,
               s->saw_preedit_cursor,
               s->saw_commit,
               s->saw_keysym,
               s->bad_forwarded_key,
               s->saw_panel_overlay,
               s->saw_panel_frame1,
               s->saw_panel_frame2,
               s->saw_panel_hidden,
               s->panel_commit_count,
               s->panel_hide_count);
    }
    wl_display_terminate(s->display);
}

static int timer_cb(void *data)
{
    MockServer *s = data;

    switch (s->step) {
    case STEP_SEND_A:
        send_key_pair(s, KEY_A);
        s->step = STEP_SEND_B;
        wl_event_source_timer_update(s->timer, 400);
        break;
    case STEP_SEND_B:
        send_key_pair(s, KEY_B);
        s->step = STEP_SEND_C;
        wl_event_source_timer_update(s->timer, 400);
        break;
    case STEP_SEND_C:
        send_key_pair(s, KEY_C);
        s->step = STEP_SEND_D;
        wl_event_source_timer_update(s->timer, 400);
        break;
    case STEP_SEND_D:
        send_key_pair(s, KEY_D);
        s->step = STEP_DEACTIVATE;
        wl_event_source_timer_update(s->timer, 400);
        break;
    case STEP_DEACTIVATE:
        printf("SEND deactivate and destroy context/keyboard\n");
        if (s->input_method && s->context) {
            zwp_input_method_v1_send_deactivate(s->input_method, s->context);
        }
        /* KWin does not wait for the client after deactivate: it resets
         * its input context immediately, which destroys the context and
         * grabbed keyboard resources. */
        if (s->keyboard)
            wl_resource_destroy(s->keyboard);
        if (s->context)
            wl_resource_destroy(s->context);
        s->step = STEP_FINISH;
        wl_event_source_timer_update(s->timer, 300);
        break;
    case STEP_FINISH:
        finish_test(s);
        break;
    default:
        break;
    }

    if (s->display)
        wl_display_flush_clients(s->display);
    return 0;
}

static int safety_cb(void *data)
{
    MockServer *s = data;

    printf("MOCK_TIMEOUT step=%d\n", s->step);
    s->final_ok = false;
    s->finished = true;
    wl_display_terminate(s->display);
    return 0;
}

static void keyboard_resource_destroyed(struct wl_resource *resource)
{
    MockServer *s = wl_resource_get_user_data(resource);

    if (s && s->keyboard == resource)
        s->keyboard = NULL;
}

static void keyboard_release(struct wl_client *client,
                             struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface keyboard_impl = {
    .release = keyboard_release,
};

static void context_destroyed(struct wl_resource *resource)
{
    MockServer *s = wl_resource_get_user_data(resource);

    if (s && s->context == resource)
        s->context = NULL;
}

static void context_destroy(struct wl_client *client,
                            struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void context_commit_string(struct wl_client *client,
                                  struct wl_resource *resource,
                                  uint32_t serial,
                                  const char *text)
{
    MockServer *s = wl_resource_get_user_data(resource);

    (void)client;
    printf("CTX commit_string serial=%u text=%s\n", serial, text ? text : "(null)");
    if (serial == TEXT_SERIAL && text && strcmp(text, utf8_test) == 0)
        s->saw_commit = true;
}

static void context_preedit_string(struct wl_client *client,
                                   struct wl_resource *resource,
                                   uint32_t serial,
                                   const char *text,
                                   const char *commit)
{
    MockServer *s = wl_resource_get_user_data(resource);

    (void)client;
    printf("CTX preedit_string serial=%u text=%s commit=%s\n",
           serial, text ? text : "(null)", commit ? commit : "(null)");
    if (serial == TEXT_SERIAL && text && strcmp(text, utf8_ce) == 0 &&
        commit && commit[0] == '\0')
        s->saw_preedit = true;
}

static void context_preedit_styling(struct wl_client *client,
                                    struct wl_resource *resource,
                                    uint32_t index,
                                    uint32_t length,
                                    uint32_t style)
{
    (void)client;
    (void)resource;
    (void)index;
    (void)length;
    (void)style;
}

static void context_preedit_cursor(struct wl_client *client,
                                   struct wl_resource *resource,
                                   int32_t index)
{
    MockServer *s = wl_resource_get_user_data(resource);

    (void)client;
    printf("CTX preedit_cursor index=%d\n", (int)index);
    if (index == 3)
        s->saw_preedit_cursor = true;
}

static void context_delete_surrounding_text(struct wl_client *client,
                                            struct wl_resource *resource,
                                            int32_t index,
                                            uint32_t length)
{
    (void)client;
    (void)resource;
    (void)index;
    (void)length;
}

static void context_cursor_position(struct wl_client *client,
                                    struct wl_resource *resource,
                                    int32_t index,
                                    int32_t anchor)
{
    (void)client;
    (void)resource;
    (void)index;
    (void)anchor;
}

static void context_modifiers_map(struct wl_client *client,
                                  struct wl_resource *resource,
                                  struct wl_array *map)
{
    (void)client;
    (void)resource;
    (void)map;
}

static void context_keysym(struct wl_client *client,
                           struct wl_resource *resource,
                           uint32_t serial,
                           uint32_t time,
                           uint32_t sym,
                           uint32_t state,
                           uint32_t modifiers)
{
    MockServer *s = wl_resource_get_user_data(resource);

    (void)client;
    printf("CTX keysym serial=%u time=%u sym=0x%x state=%u modifiers=0x%x\n",
           serial, time, sym, state, modifiers);
    if (serial == TEXT_SERIAL &&
        sym == XKB_KEY_Return &&
        state == WL_KEYBOARD_KEY_STATE_PRESSED)
        s->saw_keysym = true;
}

static void context_grab_keyboard(struct wl_client *client,
                                  struct wl_resource *resource,
                                  uint32_t keyboard)
{
    MockServer *s = wl_resource_get_user_data(resource);

    printf("CTX grab_keyboard\n");
    if (s->keyboard) {
        printf("MOCK_FAIL duplicate grab_keyboard\n");
        return;
    }

    s->keyboard = wl_resource_create(client, &wl_keyboard_interface, 1, keyboard);
    if (!s->keyboard) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(s->keyboard,
                                   &keyboard_impl,
                                   s,
                                   keyboard_resource_destroyed);

    s->saw_grab = true;
    send_keymap(s);
    s->step = STEP_SEND_A;
    wl_event_source_timer_update(s->timer, 400);
    wl_display_flush_clients(s->display);
}

static void context_key(struct wl_client *client,
                        struct wl_resource *resource,
                        uint32_t serial,
                        uint32_t time,
                        uint32_t key,
                        uint32_t state)
{
    MockServer *s = wl_resource_get_user_data(resource);

    (void)client;
    printf("CTX key serial=%u time=%u key=%u state=%u\n",
           serial, time, key, state);

    if (key == KEY_A) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
            s->saw_a_press = true;
        else if (state == WL_KEYBOARD_KEY_STATE_RELEASED)
            s->saw_a_release = true;
    } else if (key == KEY_B || key == KEY_C || key == KEY_D) {
        s->bad_forwarded_key = true;
    }
}

static void context_modifiers(struct wl_client *client,
                              struct wl_resource *resource,
                              uint32_t serial,
                              uint32_t mods_depressed,
                              uint32_t mods_latched,
                              uint32_t mods_locked,
                              uint32_t group)
{
    (void)client;
    (void)resource;
    printf("CTX modifiers serial=%u depressed=0x%x latched=0x%x "
           "locked=0x%x group=%u\n",
           serial, mods_depressed, mods_latched, mods_locked, group);
}

static void context_language(struct wl_client *client,
                             struct wl_resource *resource,
                             uint32_t serial,
                             const char *language)
{
    (void)client;
    (void)resource;
    (void)serial;
    (void)language;
}

static void context_text_direction(struct wl_client *client,
                                   struct wl_resource *resource,
                                   uint32_t serial,
                                   uint32_t direction)
{
    (void)client;
    (void)resource;
    (void)serial;
    (void)direction;
}

static const struct zwp_input_method_context_v1_interface context_impl = {
    .destroy = context_destroy,
    .commit_string = context_commit_string,
    .preedit_string = context_preedit_string,
    .preedit_styling = context_preedit_styling,
    .preedit_cursor = context_preedit_cursor,
    .delete_surrounding_text = context_delete_surrounding_text,
    .cursor_position = context_cursor_position,
    .modifiers_map = context_modifiers_map,
    .keysym = context_keysym,
    .grab_keyboard = context_grab_keyboard,
    .key = context_key,
    .modifiers = context_modifiers,
    .language = context_language,
    .text_direction = context_text_direction,
};

static uint32_t panel_pixel_rgb(MockBuffer *buffer, uint32_t x, uint32_t y)
{
    const uint8_t *row = (const uint8_t *)buffer->mapping->data +
                         buffer->offset +
                         (size_t)y * (size_t)buffer->stride;
    const uint8_t *pixel = row + (size_t)x * 4;

    return ((uint32_t)pixel[2] << 16) |
           ((uint32_t)pixel[1] << 8) |
           (uint32_t)pixel[0];
}

static bool panel_check_quadrants(MockBuffer *buffer, int frame)
{
    static const uint32_t expected1[4] = {
        0xff0000u, 0x00ff00u, 0x0000ffu, 0xffffffu
    };
    static const uint32_t expected2[4] = {
        0xffff00u, 0xff00ffu, 0x00ffffu, 0x808080u
    };
    const uint32_t *expected;
    uint32_t width;
    uint32_t height;
    uint32_t x1;
    uint32_t x2;
    uint32_t y1;
    uint32_t y2;

    if (frame == 1) {
        expected = expected1;
        width = CANDIDATE_WIDTH_1;
        height = CANDIDATE_HEIGHT;
    } else if (frame == 2) {
        expected = expected2;
        width = CANDIDATE_WIDTH_2;
        height = CANDIDATE_HEIGHT;
    } else {
        return false;
    }

    if (buffer->width != width || buffer->height != height ||
        buffer->stride != width * 4)
        return false;

    x1 = width / 4;
    x2 = width - x1;
    y1 = height / 4;
    y2 = height - y1;
    return panel_pixel_rgb(buffer, x1, y1) == expected[0] &&
           panel_pixel_rgb(buffer, x2, y1) == expected[1] &&
           panel_pixel_rgb(buffer, x1, y2) == expected[2] &&
           panel_pixel_rgb(buffer, x2, y2) == expected[3];
}

static void panel_check_buffer(MockServer *server, MockBuffer *buffer)
{
    bool frame1 = buffer->format == WL_SHM_FORMAT_XRGB8888 &&
                  panel_check_quadrants(buffer, 1);
    bool frame2 = buffer->format == WL_SHM_FORMAT_XRGB8888 &&
                  panel_check_quadrants(buffer, 2);

    printf("PANEL_BUFFER width=%u height=%u stride=%u format=%u "
           "frame1=%d frame2=%d\n",
           buffer->width,
           buffer->height,
           buffer->stride,
           buffer->format,
           frame1,
           frame2);

    if (frame1)
        server->saw_panel_frame1 = true;
    if (frame2)
        server->saw_panel_frame2 = true;
}

static void buffer_destroy(struct wl_client *client,
                           struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_buffer_interface buffer_impl = {
    .destroy = buffer_destroy,
};

static void pool_destroy(struct wl_client *client,
                         struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void pool_create_buffer(struct wl_client *client,
                               struct wl_resource *resource,
                               uint32_t id,
                               int32_t offset,
                               int32_t width,
                               int32_t height,
                               int32_t stride,
                               uint32_t format)
{
    MockPool *pool = wl_resource_get_user_data(resource);
    MockServer *server = pool->server;
    MockBuffer *buffer;
    struct wl_resource *buffer_resource;
    size_t end;

    if (offset < 0 || width <= 0 || height <= 0 || stride <= 0 ||
        (size_t)offset > pool->mapping->size) {
        wl_resource_post_error(resource, WL_SHM_ERROR_INVALID_STRIDE,
                               "invalid buffer parameters");
        return;
    }
    end = (size_t)offset +
          (size_t)stride * (size_t)height;
    if (end < (size_t)offset || end > pool->mapping->size) {
        wl_resource_post_error(resource, WL_SHM_ERROR_INVALID_FD,
                               "buffer does not fit in pool");
        return;
    }

    buffer_resource = wl_resource_create(client,
                                         &wl_buffer_interface,
                                         1,
                                         id);
    if (!buffer_resource) {
        wl_client_post_no_memory(client);
        return;
    }
    buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        wl_resource_destroy(buffer_resource);
        wl_client_post_no_memory(client);
        return;
    }
    buffer->server = server;
    buffer->resource = buffer_resource;
    buffer->mapping = pool->mapping;
    buffer->offset = (size_t)offset;
    buffer->width = (uint32_t)width;
    buffer->height = (uint32_t)height;
    buffer->stride = (uint32_t)stride;
    buffer->format = format;
    buffer->next = server->buffers;
    server->buffers = buffer;
    wl_resource_set_implementation(buffer_resource,
                                   &buffer_impl,
                                   buffer,
                                   NULL);
}

static const struct wl_shm_pool_interface pool_impl = {
    .create_buffer = pool_create_buffer,
    .destroy = pool_destroy,
};

static void surface_destroy(struct wl_client *client,
                            struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *buffer_resource,
                           int32_t x,
                           int32_t y)
{
    MockSurface *surface = wl_resource_get_user_data(resource);

    (void)client;
    (void)x;
    (void)y;
    surface->pending = buffer_resource
                           ? wl_resource_get_user_data(buffer_resource)
                           : NULL;
    surface->pending_changed = true;
}

static void surface_damage(struct wl_client *client,
                           struct wl_resource *resource,
                           int32_t x,
                           int32_t y,
                           int32_t width,
                           int32_t height)
{
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static void surface_commit(struct wl_client *client,
                           struct wl_resource *resource)
{
    MockSurface *surface = wl_resource_get_user_data(resource);
    MockServer *server = surface->server;
    bool was_visible = surface->visible;
    MockBuffer *previous;

    (void)client;
    if (!surface->pending_changed)
        return;
    surface->pending_changed = false;
    previous = surface->current;
    surface->current = surface->pending;
    surface->pending = NULL;
    surface->visible = surface->current != NULL;
    if (!surface->visible) {
        if (was_visible || server->panel_was_visible) {
            server->saw_panel_hidden = true;
            server->panel_hide_count++;
            printf("PANEL_HIDDEN count=%u\n", server->panel_hide_count);
        }
        return;
    }

    server->panel_was_visible = true;
    server->panel_commit_count++;
    printf("PANEL_COMMIT count=%u\n", server->panel_commit_count);
    panel_check_buffer(server, surface->current);
    /* KWin keeps the current surface buffer referenced until a different
     * buffer replaces it.  Release only the replaced buffer, not the new
     * current one, so a single-buffer client would deadlock here. */
    if (previous && previous != surface->current && previous->resource) {
        wl_buffer_send_release(previous->resource);
        wl_display_flush_clients(server->display);
    }
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .commit = surface_commit,
};

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t id)
{
    MockServer *server = wl_resource_get_user_data(resource);
    struct wl_resource *surface_resource;
    MockSurface *surface;

    surface_resource = wl_resource_create(client,
                                          &wl_surface_interface,
                                          1,
                                          id);
    if (!surface_resource) {
        wl_client_post_no_memory(client);
        return;
    }
    surface = calloc(1, sizeof(*surface));
    if (!surface) {
        wl_resource_destroy(surface_resource);
        wl_client_post_no_memory(client);
        return;
    }
    surface->server = server;
    surface->next = server->surfaces;
    server->surfaces = surface;
    wl_resource_set_implementation(surface_resource,
                                   &surface_impl,
                                   surface,
                                   NULL);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
};

static void shm_create_pool(struct wl_client *client,
                            struct wl_resource *resource,
                            uint32_t id,
                            int32_t fd,
                            int32_t size)
{
    MockServer *server = wl_resource_get_user_data(resource);
    struct wl_resource *pool_resource;
    MockPool *pool;
    MockMapping *mapping;
    void *data;

    if (size <= 0) {
        wl_resource_post_error(resource, WL_SHM_ERROR_INVALID_STRIDE,
                               "invalid pool size");
        close(fd);
        return;
    }
    data = mmap(NULL,
                (size_t)size,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                fd,
                0);
    close(fd);
    if (data == MAP_FAILED) {
        wl_resource_post_error(resource, WL_SHM_ERROR_INVALID_FD,
                               "could not map shm pool");
        return;
    }

    pool_resource = wl_resource_create(client,
                                       &wl_shm_pool_interface,
                                       1,
                                       id);
    if (!pool_resource) {
        munmap(data, (size_t)size);
        wl_client_post_no_memory(client);
        return;
    }
    mapping = calloc(1, sizeof(*mapping));
    pool = calloc(1, sizeof(*pool));
    if (!mapping || !pool) {
        free(mapping);
        free(pool);
        wl_resource_destroy(pool_resource);
        munmap(data, (size_t)size);
        wl_client_post_no_memory(client);
        return;
    }
    mapping->data = data;
    mapping->size = (size_t)size;
    mapping->next = server->mappings;
    server->mappings = mapping;
    pool->server = server;
    pool->mapping = mapping;
    wl_resource_set_implementation(pool_resource,
                                   &pool_impl,
                                   pool,
                                   NULL);
}

static const struct wl_shm_interface shm_impl = {
    .create_pool = shm_create_pool,
};

static void bind_compositor(struct wl_client *client,
                            void *data,
                            uint32_t version,
                            uint32_t id)
{
    struct wl_resource *resource;

    (void)version;
    resource = wl_resource_create(client,
                                  &wl_compositor_interface,
                                  1,
                                  id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &compositor_impl, data, NULL);
}

static void bind_shm(struct wl_client *client,
                     void *data,
                     uint32_t version,
                     uint32_t id)
{
    struct wl_resource *resource;

    (void)version;
    resource = wl_resource_create(client, &wl_shm_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &shm_impl, data, NULL);
    wl_shm_send_format(resource, WL_SHM_FORMAT_XRGB8888);
    wl_shm_send_format(resource, WL_SHM_FORMAT_ARGB8888);
}

static void input_panel_role_overlay(struct wl_client *client,
                                     struct wl_resource *resource)
{
    MockSurface *surface = wl_resource_get_user_data(resource);
    MockServer *server = surface->server;

    (void)client;
    surface->overlay = true;
    server->saw_panel_overlay = true;
    printf("PANEL_OVERLAY\n");
}

static const struct zwp_input_panel_surface_v1_interface panel_role_impl = {
    .set_overlay_panel = input_panel_role_overlay,
};

static void input_panel_get_surface(struct wl_client *client,
                                    struct wl_resource *resource,
                                    uint32_t id,
                                    struct wl_resource *surface_resource)
{
    struct wl_resource *role;

    (void)resource;
    role = wl_resource_create(client,
                              &zwp_input_panel_surface_v1_interface,
                              1,
                              id);
    if (!role) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(role,
                                   &panel_role_impl,
                                   wl_resource_get_user_data(surface_resource),
                                   NULL);
}

static const struct zwp_input_panel_v1_interface input_panel_impl = {
    .get_input_panel_surface = input_panel_get_surface,
};

static void bind_input_panel(struct wl_client *client,
                             void *data,
                             uint32_t version,
                             uint32_t id)
{
    struct wl_resource *resource;

    (void)version;
    resource = wl_resource_create(client,
                                  &zwp_input_panel_v1_interface,
                                  1,
                                  id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &input_panel_impl, data, NULL);
}

static void bind_input_method(struct wl_client *client,
                              void *data,
                              uint32_t version,
                              uint32_t id)
{
    MockServer *s = data;
    struct wl_resource *input_method;
    struct wl_resource *context;

    (void)version;

    input_method = wl_resource_create(client,
                                      &zwp_input_method_v1_interface,
                                      1,
                                      id);
    if (!input_method) {
        wl_client_post_no_memory(client);
        return;
    }
    s->input_method = input_method;

    context = wl_resource_create(client,
                                 &zwp_input_method_context_v1_interface,
                                 1,
                                 0);
    if (!context) {
        wl_client_post_no_memory(client);
        return;
    }
    s->context = context;
    wl_resource_set_implementation(context,
                                   &context_impl,
                                   s,
                                   context_destroyed);

    printf("BIND input_method -> activate context + commit_state(%u)\n",
           TEXT_SERIAL);
    zwp_input_method_v1_send_activate(input_method, context);
    zwp_input_method_context_v1_send_commit_state(context, TEXT_SERIAL);
    wl_display_flush_clients(s->display);
}

static bool prepare_keymap(MockServer *s)
{
    struct xkb_context *xkb_context = NULL;
    struct xkb_keymap *xkb_keymap = NULL;
    struct xkb_rule_names names;

    memset(&names, 0, sizeof(names));
    names.rules = "evdev";
    names.model = "pc105";
    names.layout = "us";
    names.variant = "";
    names.options = "";

    xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!xkb_context)
        return false;
    xkb_keymap = xkb_keymap_new_from_names(xkb_context,
                                           &names,
                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!xkb_keymap) {
        xkb_context_unref(xkb_context);
        return false;
    }

    s->keymap = xkb_keymap_get_as_string(xkb_keymap,
                                         XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!s->keymap) {
        xkb_keymap_unref(xkb_keymap);
        xkb_context_unref(xkb_context);
        return false;
    }
    s->keymap_size = strlen(s->keymap) + 1;

    xkb_keymap_unref(xkb_keymap);
    xkb_context_unref(xkb_context);
    return true;
}

int main(int argc, char **argv)
{
    const char *socket_name = argc > 1 ? argv[1] : "bridge-test";
    struct MockServer server;
    struct wl_event_loop *event_loop;
    struct wl_global *global;
    struct MockMapping *mapping;
    struct MockBuffer *buffer;
    struct MockSurface *surface;

    memset(&server, 0, sizeof(server));
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    server.require_panel = argc > 2 && strcmp(argv[2], "require-panel") == 0;

    if (!prepare_keymap(&server)) {
        fprintf(stderr, "mock-server: could not generate XKB keymap\n");
        return 1;
    }

    server.display = wl_display_create();
    if (!server.display) {
        fprintf(stderr, "mock-server: wl_display_create failed\n");
        free(server.keymap);
        return 1;
    }

    event_loop = wl_display_get_event_loop(server.display);
    server.timer = wl_event_loop_add_timer(event_loop, timer_cb, &server);
    server.safety = wl_event_loop_add_timer(event_loop, safety_cb, &server);
    if (!server.timer || !server.safety) {
        fprintf(stderr, "mock-server: could not add timers\n");
        wl_display_destroy(server.display);
        free(server.keymap);
        return 1;
    }
    wl_event_source_timer_update(server.safety, 12000);

    global = wl_global_create(server.display,
                              &zwp_input_method_v1_interface,
                              1,
                              &server,
                              bind_input_method);
    if (!global) {
        fprintf(stderr, "mock-server: wl_global_create failed\n");
        wl_display_destroy(server.display);
        free(server.keymap);
        return 1;
    }
    if (!wl_global_create(server.display,
                          &wl_compositor_interface,
                          1,
                          &server,
                          bind_compositor) ||
        !wl_global_create(server.display,
                          &wl_shm_interface,
                          1,
                          &server,
                          bind_shm) ||
        !wl_global_create(server.display,
                          &zwp_input_panel_v1_interface,
                          1,
                          &server,
                          bind_input_panel)) {
        fprintf(stderr, "mock-server: could not create panel globals\n");
        wl_display_destroy(server.display);
        free(server.keymap);
        return 1;
    }

    if (wl_display_add_socket(server.display, socket_name) < 0) {
        fprintf(stderr, "mock-server: wl_display_add_socket(%s) failed: %s\n",
                socket_name, strerror(errno));
        wl_display_destroy(server.display);
        free(server.keymap);
        return 1;
    }

    printf("MOCK_READY socket=%s\n", socket_name);
    wl_display_run(server.display);

    wl_event_source_remove(server.timer);
    wl_event_source_remove(server.safety);
    wl_display_destroy(server.display);
    for (mapping = server.mappings; mapping; mapping = mapping->next)
        munmap(mapping->data, mapping->size);
    for (buffer = server.buffers; buffer;) {
        struct MockBuffer *next = buffer->next;
        free(buffer);
        buffer = next;
    }
    for (surface = server.surfaces; surface;) {
        struct MockSurface *next = surface->next;
        free(surface);
        surface = next;
    }
    for (mapping = server.mappings; mapping;) {
        struct MockMapping *next = mapping->next;
        free(mapping);
        mapping = next;
    }
    free(server.keymap);

    return (server.finished && server.final_ok) ? 0 : 1;
}
