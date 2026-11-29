#include "tray.h"
#include "app.h"
#include "bluez.h"
#include "config.h"
#include "smart.h"
#include <signal.h>
#include <stdio.h>
#include <string.h>

/* The top-bar icon is drawn by our GNOME Shell extension
 * (gnome-shell-extension/), which talks to this interface. */
#define TRAY_PATH  "/io/github/bluetooth_manager/Tray"
#define TRAY_IFACE "io.github.bluetooth_manager.Tray"
#define MAX_MENU_DEVICES 10

enum { M_SEPARATOR = 1 << 0, M_DISABLED = 1 << 1, M_CHECK = 1 << 2, M_CHECKED = 1 << 3 };

static const char iface_xml[] =
  "<node><interface name='" TRAY_IFACE "'>"
  "<property name='IconName' type='s' access='read'/>"
  "<method name='Open'/>"
  "<method name='CloseUi'/>"
  "<method name='GetMenu'><arg type='a(usu)' direction='out'/></method>"
  "<method name='ActivateMenu'><arg type='u' direction='in'/></method>"
  "</interface></node>";

typedef void (*MenuCb)(gpointer ud);

typedef struct {
  char *label;
  unsigned flags;
  MenuCb cb;
  gpointer ud;
  GDestroyNotify free_ud;
} MenuItem;

static GDBusConnection *bus;
static GPtrArray *menu; /* MenuItem*, id = index */
static char *icon;
static gboolean started;
static gboolean ui_open;
static int exit_status;
static guint update_id;

static gboolean name_has_owner(GDBusConnection *c, const char *name) {
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(
      c, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", name), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  gboolean owned = FALSE;
  if (r)
    g_variant_get(r, "(b)", &owned);
  return owned;
}

static char *self_exe(void) {
  char *exe = g_file_read_link("/proc/self/exe", NULL);
  /* after a reinstall the running binary shows up as "<path> (deleted)" */
  if (exe && g_str_has_suffix(exe, " (deleted)"))
    exe[strlen(exe) - strlen(" (deleted)")] = '\0';
  return exe ? exe : g_strdup("bluetooth-manager");
}

static void open_ui(gpointer ud) {
  (void)ud;
  if (ui_open) {
    app_log(LOG_INFO, "Terminal UI is already open");
    return;
  }
  g_autofree char *exe = self_exe();
  g_autofree char *gt = g_find_program_in_path("gnome-terminal");
  const char *gt_argv[] = {"gnome-terminal", "--geometry=125x35", "--", exe, NULL};
  const char *x_argv[] = {"x-terminal-emulator", "-e", exe, NULL};
  g_autoptr(GError) err = NULL;
  if (!g_spawn_async(NULL, (char **)(gt ? gt_argv : x_argv), NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err))
    app_log(LOG_ERR, "Opening terminal failed: %s", err->message);
}

/* the terminal UI exits on SIGTERM and its terminal window closes with it */
static void close_ui(void) {
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
      "GetConnectionUnixProcessID", g_variant_new("(s)", APP_UI_NAME), G_VARIANT_TYPE("(u)"),
      G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  guint32 pid = 0;
  if (r)
    g_variant_get(r, "(u)", &pid);
  if (pid > 1)
    kill((pid_t)pid, SIGTERM);
}

/* ---------- icon & menu ---------- */

static void set_icon(const char *name) {
  if (g_strcmp0(icon, name) == 0)
    return;
  g_free(icon);
  icon = g_strdup(name);
  if (!bus)
    return;
  GVariantBuilder changed;
  g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&changed, "{sv}", "IconName", g_variant_new_string(icon));
  g_dbus_connection_emit_signal(bus, NULL, TRAY_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                g_variant_new("(sa{sv}as)", TRAY_IFACE, &changed, NULL), NULL);
}

static void update_icon(void) {
  BtAdapter *a = bz_adapter();
  gboolean powered = a && bz_bool(a->proxy, "Powered");
  set_icon(!powered ? "bluetooth-manager-disabled-symbolic"
           : ui_open ? "bluetooth-manager-open-symbolic" : "bluetooth-manager-symbolic");
}

static void menu_item_free(MenuItem *it) {
  if (it->free_ud)
    it->free_ud(it->ud);
  g_free(it->label);
  g_free(it);
}

static void menu_add(const char *label, unsigned flags, MenuCb cb, gpointer ud, GDestroyNotify free_ud) {
  MenuItem *it = g_new0(MenuItem, 1);
  it->label = g_strdup(label);
  it->flags = flags;
  it->cb = cb;
  it->ud = ud;
  it->free_ud = free_ud;
  g_ptr_array_add(menu, it);
}

static char *device_text(BtDevice *d) {
  g_autofree char *name = bz_label(d);
  int pct = bz_battery(d);
  return pct >= 0 ? g_strdup_printf("%s (%d%%)", name, pct) : g_strdup(name);
}

static void device_cb(gpointer ud) {
  BtDevice *d = bz_find(ud);
  if (!d)
    return;
  if (bz_bool(d->dev, "Connected"))
    smart_disconnect(d);
  else
    smart_connect(d);
}

static void power_cb(gpointer ud) {
  (void)ud;
  BtAdapter *a = bz_adapter();
  if (a)
    smart_power(!bz_bool(a->proxy, "Powered"));
}

static void scan_cb(gpointer ud) {
  (void)ud;
  smart_toggle_scan();
}

static void quit_cb(gpointer ud) {
  (void)ud;
  app_log(LOG_INFO, "Quit from indicator");
  app_quit();
}

static gint menu_cmp(gconstpointer a, gconstpointer b) {
  BtDevice *x = *(BtDevice **)a, *y = *(BtDevice **)b;
  int rx = bz_bool(x->dev, "Connected") ? 0 : config_is_fav(x->address) ? 1 : 2;
  int ry = bz_bool(y->dev, "Connected") ? 0 : config_is_fav(y->address) ? 1 : 2;
  if (rx != ry)
    return rx - ry;
  g_autofree char *nx = bz_name(x), *ny = bz_name(y);
  return g_ascii_strcasecmp(nx, ny);
}

static void build_menu(void) {
  BtAdapter *a = bz_adapter();
  gboolean powered = a && bz_bool(a->proxy, "Powered");

  if (menu)
    g_ptr_array_unref(menu);
  menu = g_ptr_array_new_with_free_func((GDestroyNotify)menu_item_free);
  menu_add("Open Bluetooth Manager", ui_open ? M_DISABLED : 0, open_ui, NULL, NULL);
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);

  g_autoptr(GPtrArray) all = bz_devices();
  g_autoptr(GPtrArray) list = g_ptr_array_new();
  for (guint i = 0; i < all->len; i++) {
    BtDevice *d = all->pdata[i];
    if (bz_bool(d->dev, "Paired") || config_is_fav(d->address))
      g_ptr_array_add(list, d);
  }
  g_ptr_array_sort(list, menu_cmp);
  for (guint i = 0; i < list->len && i < MAX_MENU_DEVICES; i++) {
    BtDevice *d = list->pdata[i];
    gboolean conn = bz_bool(d->dev, "Connected");
    g_autofree char *text = device_text(d);
    g_autofree char *label = d->busy ? g_strdup_printf("◌ %s — %s…", text, d->busy)
                                     : g_strdup_printf("%s %s%s", conn ? "●" : "○", text,
                                                       config_is_fav(d->address) ? " ★" : "");
    menu_add(label, powered && !d->busy ? 0 : M_DISABLED, device_cb, g_strdup(d->address), g_free);
  }
  if (!list->len)
    menu_add("No paired devices", M_DISABLED, NULL, NULL, NULL);

  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  menu_add("Bluetooth", M_CHECK | (powered ? M_CHECKED : 0) | (a ? 0 : M_DISABLED), power_cb, NULL, NULL);
  menu_add("Scanning", M_CHECK | (a && bz_bool(a->proxy, "Discovering") ? M_CHECKED : 0) |
           (powered ? 0 : M_DISABLED), scan_cb, NULL, NULL);
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  menu_add("Quit", 0, quit_cb, NULL, NULL);
}

static gboolean update_now(gpointer ud) {
  (void)ud;
  update_id = 0;
  update_icon();
  return G_SOURCE_REMOVE;
}

static void schedule_update(void) {
  if (!update_id)
    update_id = g_timeout_add(200, update_now, NULL); /* coalesce bursts */
}

static void tray_event(BtDevice *d, const char *prop, GVariant *val) {
  smart_event(d, prop, val);
  if (!d && g_str_equal(prop, "Powered"))
    schedule_update();
}

/* ---------- D-Bus interface for the shell extension ---------- */

static void method_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                        const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)ud;
  if (g_str_equal(method, "GetMenu")) {
    build_menu();
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(usu)"));
    for (guint i = 0; i < menu->len; i++) {
      MenuItem *it = menu->pdata[i];
      g_variant_builder_add(&b, "(usu)", i, it->label ? it->label : "", it->flags);
    }
    g_dbus_method_invocation_return_value(inv, g_variant_new("(a(usu))", &b));
    return;
  }
  g_dbus_method_invocation_return_value(inv, NULL);
  if (g_str_equal(method, "Open")) {
    open_ui(NULL);
  } else if (g_str_equal(method, "CloseUi")) {
    close_ui();
  } else if (g_str_equal(method, "ActivateMenu")) {
    guint32 id;
    g_variant_get(params, "(u)", &id);
    MenuItem *it = menu && id < menu->len ? menu->pdata[id] : NULL;
    if (it && it->cb && !(it->flags & (M_DISABLED | M_SEPARATOR)))
      it->cb(it->ud);
  }
}

static GVariant *get_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                              const char *prop, GError **err, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)prop; (void)err; (void)ud;
  return g_variant_new_string(icon ? icon : "bluetooth-manager-symbolic");
}

/* ---------- terminal UI presence ---------- */

static void ui_appeared(GDBusConnection *c, const char *name, const char *owner, gpointer ud) {
  (void)c; (void)name; (void)owner; (void)ud;
  if (ui_open)
    return;
  ui_open = TRUE;
  smart_set_paused(TRUE);
  app_log(LOG_INFO, "Terminal UI opened — background automation paused");
  update_icon();
}

static void ui_vanished(GDBusConnection *c, const char *name, gpointer ud) {
  (void)c; (void)name; (void)ud;
  if (!ui_open)
    return;
  ui_open = FALSE;
  config_load(); /* the TUI may have changed settings */
  smart_set_paused(FALSE);
  app_log(LOG_INFO, "Terminal UI closed — background automation resumed");
  update_icon();
}

/* ---------- lifecycle ---------- */

static void on_bus(GDBusConnection *c, const char *name, gpointer ud) {
  (void)name; (void)ud;
  static const GDBusInterfaceVTable vt = {.method_call = method_call, .get_property = get_property};
  g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(iface_xml, NULL);
  bus = c;
  g_dbus_connection_register_object(c, TRAY_PATH, info->interfaces[0], &vt, NULL, NULL, NULL);
}

static void on_acquired(GDBusConnection *c, const char *name, gpointer ud) {
  (void)c; (void)name; (void)ud;
  started = TRUE;
  log_open("tray");
  config_load();
  smart_init();

  g_autoptr(GError) err = NULL;
  if (!bz_init(tray_event, &err)) {
    app_log(LOG_ERR, "Cannot talk to BlueZ: %s", err->message);
    fprintf(stderr, "Cannot talk to BlueZ: %s\n", err->message);
    exit_status = 1;
    app_quit();
    return;
  }
  g_bus_watch_name(G_BUS_TYPE_SESSION, APP_UI_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE, ui_appeared, ui_vanished,
                   NULL, NULL);
  app_log(LOG_OK, "Running in background (top-bar indicator)");
  smart_startup(FALSE);
  update_now(NULL);
}

static void on_lost(GDBusConnection *c, const char *name, gpointer ud) {
  (void)name; (void)ud;
  if (!c) {
    fprintf(stderr, "No session bus — the indicator needs a desktop session\n");
    exit_status = 1;
  } else if (!started) {
    /* already running in the background: just bring up the terminal UI */
    ui_open = name_has_owner(c, APP_UI_NAME);
    open_ui(NULL);
  } else {
    app_log(LOG_ERR, "Lost bus name %s, exiting", APP_TRAY_NAME);
  }
  app_quit();
}

int tray_main(void) {
  g_bus_own_name(G_BUS_TYPE_SESSION, APP_TRAY_NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, on_bus, on_acquired,
                 on_lost, NULL, NULL);
  g_main_loop_run(app_main_loop());
  return exit_status;
}
