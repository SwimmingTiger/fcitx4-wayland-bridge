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

    bool finished;
    bool final_ok;
};

typedef struct MockServer MockServer;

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

    s->final_ok = ok;
    s->finished = true;

    if (ok) {
        printf("MOCK_PASS\n");
    } else {
        printf("MOCK_FAIL grab=%d a_press=%d a_release=%d preedit=%d "
               "preedit_cursor=%d commit=%d keysym=%d bad_forward=%d\n",
               s->saw_grab,
               s->saw_a_press,
               s->saw_a_release,
               s->saw_preedit,
               s->saw_preedit_cursor,
               s->saw_commit,
               s->saw_keysym,
               s->bad_forwarded_key);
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

    memset(&server, 0, sizeof(server));
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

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
    free(server.keymap);

    return (server.finished && server.final_ok) ? 0 : 1;
}
