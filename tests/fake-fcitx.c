/*
 * A tiny fake org.fcitx.Fcitx service for the isolated integration test.
 *
 * It deliberately implements only the methods and signals used by
 * fcitx4-wayland-bridge.  It must be run on a private D-Bus session bus
 * (tests/run-integration.sh does that) so it does not disturb the real fcitx.
 *
 * Deterministic behavior:
 *   key 'a' (press/release): return 0, not consumed
 *   key 'b' (press):         emit UpdatePreedit("测", 3), return 1
 *   key 'c' (press):         emit CommitString("测试"), return 1
 *   key 'd' (press):         emit ForwardKey(Return, 0, press), return 1
 *   other keys:              return 0
 */

#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <xkbcommon/xkbcommon-keysyms.h>

#define BUS_NAME "org.fcitx.Fcitx"
#define IM_PATH "/inputmethod"
#define IC_PATH "/inputcontext_4471"
#define IM_IFACE "org.fcitx.Fcitx.InputMethod"
#define IC_IFACE "org.fcitx.Fcitx.InputContext"

static const char utf8_ce[] = "\xE6\xB5\x8B";             /* 测 */
static const char utf8_test[] = "\xE6\xB5\x8B\xE8\xAF\x95"; /* 测试 */

static GDBusConnection *bus;
static GMainLoop *loop;
static GDBusNodeInfo *im_node;
static GDBusNodeInfo *ic_node;

static const char im_xml[] =
    "<node>"
    "  <interface name='" IM_IFACE "'>"
    "    <method name='CreateICv3'>"
    "      <arg name='appname' type='s' direction='in'/>"
    "      <arg name='pid' type='i' direction='in'/>"
    "      <arg name='icid' type='i' direction='out'/>"
    "      <arg name='enable' type='b' direction='out'/>"
    "      <arg name='keyval1' type='u' direction='out'/>"
    "      <arg name='state1' type='u' direction='out'/>"
    "      <arg name='keyval2' type='u' direction='out'/>"
    "      <arg name='state2' type='u' direction='out'/>"
    "    </method>"
    "    <method name='GetCurrentIM'>"
    "      <arg name='name' type='s' direction='out'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const char ic_xml[] =
    "<node>"
    "  <interface name='" IC_IFACE "'>"
    "    <method name='FocusIn'/>"
    "    <method name='FocusOut'/>"
    "    <method name='Reset'/>"
    "    <method name='DestroyIC'/>"
    "    <method name='SetCapacity'>"
    "      <arg name='caps' type='u' direction='in'/>"
    "    </method>"
    "    <method name='ProcessKeyEvent'>"
    "      <arg name='keyval' type='u' direction='in'/>"
    "      <arg name='keycode' type='u' direction='in'/>"
    "      <arg name='state' type='u' direction='in'/>"
    "      <arg name='type' type='i' direction='in'/>"
    "      <arg name='time' type='u' direction='in'/>"
    "      <arg name='ret' type='i' direction='out'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static void emit_signal(const char *name, GVariant *parameters)
{
    GError *error = NULL;
    GVariant *value = g_variant_ref_sink(parameters);

    if (!g_dbus_connection_emit_signal(bus,
                                       NULL,
                                       IC_PATH,
                                       IC_IFACE,
                                       name,
                                       value,
                                       &error)) {
        fprintf(stderr,
                "fake-fcitx: failed to emit %s: %s\n",
                name,
                error ? error->message : "unknown error");
        g_clear_error(&error);
    } else {
        printf("SIGNAL %s\n", name);
    }
    g_variant_unref(value);
}

static void on_method_call(GDBusConnection *connection,
                           const gchar *sender,
                           const gchar *object_path,
                           const gchar *interface_name,
                           const gchar *method_name,
                           GVariant *parameters,
                           GDBusMethodInvocation *invocation,
                           gpointer user_data)
{
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)user_data;

    if (strcmp(interface_name, IM_IFACE) == 0) {
        if (strcmp(method_name, "CreateICv3") == 0) {
            const gchar *appname = NULL;
            gint32 pid = -1;

            g_variant_get(parameters, "(&si)", &appname, &pid);
            printf("CALL CreateICv3 app=%s pid=%d\n",
                   appname ? appname : "(null)", (int)pid);
            g_dbus_method_invocation_return_value(
                invocation,
                g_variant_new("(ibuuuu)", (gint32)4471, TRUE,
                              (guint32)0, (guint32)0,
                              (guint32)0, (guint32)0));
            return;
        }
        if (strcmp(method_name, "GetCurrentIM") == 0) {
            printf("CALL GetCurrentIM\n");
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(s)", "fake-fcitx"));
            return;
        }
    } else if (strcmp(interface_name, IC_IFACE) == 0) {
        if (strcmp(method_name, "SetCapacity") == 0) {
            guint32 caps = 0;

            g_variant_get(parameters, "(u)", &caps);
            printf("CALL SetCapacity %u\n", caps);
            g_dbus_method_invocation_return_value(invocation, NULL);
            return;
        }
        if (strcmp(method_name, "FocusIn") == 0 ||
            strcmp(method_name, "FocusOut") == 0 ||
            strcmp(method_name, "Reset") == 0 ||
            strcmp(method_name, "DestroyIC") == 0) {
            printf("CALL %s\n", method_name);
            g_dbus_method_invocation_return_value(invocation, NULL);
            return;
        }
        if (strcmp(method_name, "ProcessKeyEvent") == 0) {
            guint32 keyval = 0;
            guint32 keycode = 0;
            guint32 state = 0;
            gint32 type = 0;
            guint32 time = 0;
            gint32 consumed = 0;

            g_variant_get(parameters, "(uuuiu)",
                          &keyval, &keycode, &state, &type, &time);
            printf("CALL ProcessKeyEvent keyval=0x%x keycode=%u state=0x%x type=%d time=%u\n",
                   keyval, keycode, state, (int)type, time);

            if (keyval == XKB_KEY_b) {
                consumed = 1;
                if (type == 0)
                    emit_signal("UpdatePreedit",
                                g_variant_new("(si)", utf8_ce, (gint32)3));
            } else if (keyval == XKB_KEY_c) {
                consumed = 1;
                if (type == 0)
                    emit_signal("CommitString",
                                g_variant_new("(s)", utf8_test));
            } else if (keyval == XKB_KEY_d) {
                consumed = 1;
                if (type == 0)
                    emit_signal("ForwardKey",
                                g_variant_new("(uui)",
                                              (guint32)XKB_KEY_Return,
                                              (guint32)0,
                                              (gint32)0));
            }

            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(i)", consumed));
            return;
        }
    }

    g_dbus_method_invocation_return_error(
        invocation,
        G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD,
        "fake-fcitx: unsupported method %s.%s",
        interface_name,
        method_name);
}

static const GDBusInterfaceVTable method_vtable = {
    .method_call = on_method_call,
    .get_property = NULL,
    .set_property = NULL,
};

static void on_bus_acquired(GDBusConnection *connection,
                            const gchar *name,
                            gpointer user_data)
{
    GError *error = NULL;
    GDBusInterfaceInfo *im_iface;
    GDBusInterfaceInfo *ic_iface;

    (void)name;
    (void)user_data;

    bus = connection;
    im_node = g_dbus_node_info_new_for_xml(im_xml, &error);
    if (!im_node) {
        fprintf(stderr, "fake-fcitx: bad IM introspection XML: %s\n",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        if (loop)
            g_main_loop_quit(loop);
        return;
    }
    ic_node = g_dbus_node_info_new_for_xml(ic_xml, &error);
    if (!ic_node) {
        fprintf(stderr, "fake-fcitx: bad IC introspection XML: %s\n",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        if (loop)
            g_main_loop_quit(loop);
        return;
    }

    im_iface = g_dbus_node_info_lookup_interface(im_node, IM_IFACE);
    ic_iface = g_dbus_node_info_lookup_interface(ic_node, IC_IFACE);
    if (!im_iface || !ic_iface) {
        fprintf(stderr, "fake-fcitx: interface lookup failed\n");
        if (loop)
            g_main_loop_quit(loop);
        return;
    }

    if (g_dbus_connection_register_object(bus, IM_PATH, im_iface,
                                          &method_vtable, NULL, NULL,
                                          &error) == 0) {
        fprintf(stderr, "fake-fcitx: register %s failed: %s\n",
                IM_PATH, error ? error->message : "unknown error");
        g_clear_error(&error);
        if (loop)
            g_main_loop_quit(loop);
        return;
    }
    if (g_dbus_connection_register_object(bus, IC_PATH, ic_iface,
                                          &method_vtable, NULL, NULL,
                                          &error) == 0) {
        fprintf(stderr, "fake-fcitx: register %s failed: %s\n",
                IC_PATH, error ? error->message : "unknown error");
        g_clear_error(&error);
        if (loop)
            g_main_loop_quit(loop);
        return;
    }
}

static void on_name_acquired(GDBusConnection *connection,
                             const gchar *name,
                             gpointer user_data)
{
    (void)connection;
    (void)name;
    (void)user_data;
    printf("READY\n");
}

static void on_name_lost(GDBusConnection *connection,
                         const gchar *name,
                         gpointer user_data)
{
    (void)connection;
    (void)user_data;
    fprintf(stderr, "fake-fcitx: lost D-Bus name %s\n", name);
    if (loop)
        g_main_loop_quit(loop);
}

static gboolean on_terminate(gpointer user_data)
{
    (void)user_data;
    if (loop)
        g_main_loop_quit(loop);
    return G_SOURCE_CONTINUE;
}

int main(void)
{
    guint owner_id;
    guint sigterm_id;
    guint sigint_id;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    loop = g_main_loop_new(NULL, FALSE);
    owner_id = g_bus_own_name(G_BUS_TYPE_SESSION,
                              BUS_NAME,
                              G_BUS_NAME_OWNER_FLAGS_NONE,
                              on_bus_acquired,
                              on_name_acquired,
                              on_name_lost,
                              NULL,
                              NULL);
    sigterm_id = g_unix_signal_add(SIGTERM, on_terminate, NULL);
    sigint_id = g_unix_signal_add(SIGINT, on_terminate, NULL);

    g_main_loop_run(loop);

    g_source_remove(sigterm_id);
    g_source_remove(sigint_id);
    g_bus_unown_name(owner_id);
    if (im_node)
        g_dbus_node_info_unref(im_node);
    if (ic_node)
        g_dbus_node_info_unref(ic_node);
    g_main_loop_unref(loop);
    return 0;
}
