#include "bluez.h"
#include "app.h"
#include "hci.h"
#include <stdlib.h>
#include <string.h>

static GDBusObjectManager *mgr;
static GDBusConnection *conn;
static GHashTable *devices;   /* path -> BtDevice* */
static GPtrArray *adapters;   /* BtAdapter* */
static guint cur_adapter;
static gboolean all_adapters = TRUE;
static BzEventFn handler;

static void emit(BtDevice *d, const char *prop, GVariant *val) {
  if (handler)
    handler(d, prop, val);
  app_dirty();
}

static void device_free(BtDevice *d) {
  g_free(d->path);
  g_free(d->address);
  g_clear_object(&d->dev);
  g_clear_object(&d->battery);
  g_free(d->busy);
  g_free(d);
}

static void adapter_free(BtAdapter *a) {
  g_free(a->path);
  g_clear_object(&a->proxy);
  g_free(a);
}

static void push_rssi(BtDevice *d, int dbm) {
  d->last_seen = g_get_monotonic_time();
  if (d->hist_len == RSSI_HIST) {
    memmove(d->rssi_hist, d->rssi_hist + 1, sizeof(gint16) * (RSSI_HIST - 1));
    d->hist_len--;
  }
  d->rssi_hist[d->hist_len++] = dbm;
}

static void record_rssi(BtDevice *d, GVariant *v) {
  if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_INT16))
    push_rssi(d, g_variant_get_int16(v));
}

static BtAdapter *find_adapter(const char *path) {
  for (guint i = 0; i < adapters->len; i++) {
    BtAdapter *a = adapters->pdata[i];
    if (g_str_equal(a->path, path))
      return a;
  }
  return NULL;
}

static void scan_object(GDBusObject *obj) {
  const char *path = g_dbus_object_get_object_path(obj);

  GDBusInterface *ai = g_dbus_object_get_interface(obj, BZ_ADAPTER);
  if (ai) {
    if (!find_adapter(path)) {
      BtAdapter *a = g_new0(BtAdapter, 1);
      a->path = g_strdup(path);
      a->proxy = G_DBUS_PROXY(ai);
      g_ptr_array_add(adapters, a);
      emit(NULL, "+added", NULL);
    } else {
      g_object_unref(ai);
    }
  }

  GDBusInterface *di = g_dbus_object_get_interface(obj, BZ_DEVICE);
  if (!di)
    return;
  BtDevice *d = g_hash_table_lookup(devices, path);
  gboolean is_new = !d;
  if (is_new) {
    d = g_new0(BtDevice, 1);
    d->path = g_strdup(path);
    d->dev = G_DBUS_PROXY(di);
    d->address = bz_str(d->dev, "Address");
    if (!d->address)
      d->address = g_strdup("??:??:??:??:??:??");
    g_hash_table_insert(devices, d->path, d);
  } else {
    g_object_unref(di);
  }

  GDBusInterface *bi = g_dbus_object_get_interface(obj, BZ_BATTERY);
  if (bi && !d->battery)
    d->battery = G_DBUS_PROXY(bi);
  else if (bi)
    g_object_unref(bi);

  if (is_new) {
    g_autoptr(GVariant) rssi = bz_prop(d->dev, "RSSI");
    record_rssi(d, rssi);
    emit(d, "+added", NULL);
  }
}

static void on_object_added(GDBusObjectManager *m, GDBusObject *obj, gpointer ud) {
  (void)m; (void)ud;
  scan_object(obj);
}

static void drop_path(const char *path) {
  BtDevice *d = g_hash_table_lookup(devices, path);
  if (d) {
    emit(d, "+removed", NULL);
    g_hash_table_remove(devices, path);
  }
  BtAdapter *a = find_adapter(path);
  if (a) {
    g_ptr_array_remove(adapters, a);
    if (cur_adapter >= adapters->len)
      cur_adapter = 0;
    emit(NULL, "+removed", NULL);
  }
}

static void on_object_removed(GDBusObjectManager *m, GDBusObject *obj, gpointer ud) {
  (void)m; (void)ud;
  drop_path(g_dbus_object_get_object_path(obj));
}

static void on_iface_added(GDBusObjectManager *m, GDBusObject *obj, GDBusInterface *i, gpointer ud) {
  (void)m; (void)i; (void)ud;
  scan_object(obj);
  BtDevice *d = g_hash_table_lookup(devices, g_dbus_object_get_object_path(obj));
  if (d)
    emit(d, "+iface", NULL);
}

static void on_iface_removed(GDBusObjectManager *m, GDBusObject *obj, GDBusInterface *i, gpointer ud) {
  (void)m; (void)ud;
  const char *path = g_dbus_object_get_object_path(obj);
  const char *name = g_dbus_proxy_get_interface_name(G_DBUS_PROXY(i));
  if (g_str_equal(name, BZ_DEVICE) || g_str_equal(name, BZ_ADAPTER)) {
    drop_path(path);
  } else if (g_str_equal(name, BZ_BATTERY)) {
    BtDevice *d = g_hash_table_lookup(devices, path);
    if (d) {
      g_clear_object(&d->battery);
      emit(d, "Percentage", NULL);
    }
  }
}

static void on_props_changed(GDBusObjectManagerClient *m, GDBusObjectProxy *obj, GDBusProxy *iface,
                             GVariant *changed, const char *const *invalidated, gpointer ud) {
  (void)m; (void)ud;
  const char *path = g_dbus_object_get_object_path(G_DBUS_OBJECT(obj));
  const char *name = g_dbus_proxy_get_interface_name(iface);
  BtDevice *d = NULL;

  if (g_str_equal(name, BZ_DEVICE) || g_str_equal(name, BZ_BATTERY)) {
    d = g_hash_table_lookup(devices, path);
    if (!d)
      return;
  } else if (!g_str_equal(name, BZ_ADAPTER)) {
    return;
  }

  GVariantIter it;
  const char *key;
  GVariant *val;
  g_variant_iter_init(&it, changed);
  while (g_variant_iter_next(&it, "{&sv}", &key, &val)) {
    if (d && g_str_equal(key, "RSSI"))
      record_rssi(d, val);
    emit(d, key, val);
    g_variant_unref(val);
  }
  for (const char *const *p = invalidated; p && *p; p++)
    emit(d, *p, NULL);
}

gboolean bz_init(BzEventFn h, GError **err) {
  handler = h;
  devices = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)device_free);
  adapters = g_ptr_array_new_with_free_func((GDestroyNotify)adapter_free);

  conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, err);
  if (!conn)
    return FALSE;
  mgr = g_dbus_object_manager_client_new_sync(conn, G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_NONE,
                                              "org.bluez", "/", NULL, NULL, NULL, NULL, err);
  if (!mgr)
    return FALSE;

  g_signal_connect(mgr, "object-added", G_CALLBACK(on_object_added), NULL);
  g_signal_connect(mgr, "object-removed", G_CALLBACK(on_object_removed), NULL);
  g_signal_connect(mgr, "interface-added", G_CALLBACK(on_iface_added), NULL);
  g_signal_connect(mgr, "interface-removed", G_CALLBACK(on_iface_removed), NULL);
  g_signal_connect(mgr, "interface-proxy-properties-changed", G_CALLBACK(on_props_changed), NULL);

  GList *objs = g_dbus_object_manager_get_objects(mgr);
  /* adapters first so device lookups by adapter work */
  for (GList *l = objs; l; l = l->next) {
    GDBusInterface *ai = g_dbus_object_get_interface(l->data, BZ_ADAPTER);
    if (ai) {
      scan_object(l->data);
      g_object_unref(ai);
    }
  }
  for (GList *l = objs; l; l = l->next)
    scan_object(l->data);
  g_list_free_full(objs, g_object_unref);
  return TRUE;
}

GDBusConnection *bz_conn(void) { return conn; }

GPtrArray *bz_adapters(void) { return adapters; }

BtAdapter *bz_adapter(void) {
  return adapters->len ? adapters->pdata[cur_adapter] : NULL;
}

void bz_select_adapter(guint idx) {
  if (idx < adapters->len) {
    cur_adapter = idx;
    all_adapters = FALSE;
  }
  app_dirty();
}

void bz_show_all(void) {
  all_adapters = TRUE;
  app_dirty();
}

gboolean bz_showing_all(void) { return all_adapters; }

static gboolean on_adapter(BtDevice *d, BtAdapter *a) {
  size_t n = strlen(a->path);
  return strncmp(d->path, a->path, n) == 0 && d->path[n] == '/';
}

BtAdapter *bz_dev_adapter(BtDevice *d) {
  for (guint i = 0; i < adapters->len; i++)
    if (on_adapter(d, adapters->pdata[i]))
      return adapters->pdata[i];
  return NULL;
}

GPtrArray *bz_devices(void) {
  GPtrArray *out = g_ptr_array_new();
  BtAdapter *a = bz_adapter();
  if (!a)
    return out;
  GHashTableIter it;
  gpointer v;
  g_hash_table_iter_init(&it, devices);
  while (g_hash_table_iter_next(&it, NULL, &v))
    if (all_adapters ? bz_dev_adapter(v) != NULL : on_adapter(v, a))
      g_ptr_array_add(out, v);
  return out;
}

/* A device known to several adapters: prefer the one on the current adapter. */
BtDevice *bz_find(const char *id) {
  if (!id)
    return NULL;
  g_autoptr(GPtrArray) list = bz_devices();
  BtAdapter *a = bz_adapter();
  BtDevice *found = NULL;
  for (guint i = 0; i < list->len; i++) {
    BtDevice *d = list->pdata[i];
    if (g_str_equal(d->path, id))
      return d;
    if (g_ascii_strcasecmp(d->address, id) == 0) {
      if (on_adapter(d, a))
        return d;
      if (!found)
        found = d;
    }
  }
  return found;
}

GVariant *bz_prop(GDBusProxy *p, const char *prop) {
  return p ? g_dbus_proxy_get_cached_property(p, prop) : NULL;
}

static gboolean bz_prop_present(GDBusProxy *p, const char *prop) {
  g_autoptr(GVariant) v = bz_prop(p, prop);
  return v != NULL;
}

char *bz_str(GDBusProxy *p, const char *prop) {
  g_autoptr(GVariant) v = bz_prop(p, prop);
  if (v && (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ||
            g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH)))
    return g_variant_dup_string(v, NULL);
  return NULL;
}

char **bz_strv(GDBusProxy *p, const char *prop) {
  g_autoptr(GVariant) v = bz_prop(p, prop);
  if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING_ARRAY))
    return g_variant_dup_strv(v, NULL);
  return NULL;
}

gboolean bz_bool(GDBusProxy *p, const char *prop) {
  g_autoptr(GVariant) v = bz_prop(p, prop);
  return v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
}

gboolean bz_int(GDBusProxy *p, const char *prop, gint64 *out) {
  g_autoptr(GVariant) v = bz_prop(p, prop);
  if (!v)
    return FALSE;
  switch (g_variant_classify(v)) {
  case G_VARIANT_CLASS_BYTE:   *out = g_variant_get_byte(v); break;
  case G_VARIANT_CLASS_INT16:  *out = g_variant_get_int16(v); break;
  case G_VARIANT_CLASS_UINT16: *out = g_variant_get_uint16(v); break;
  case G_VARIANT_CLASS_INT32:  *out = g_variant_get_int32(v); break;
  case G_VARIANT_CLASS_UINT32: *out = g_variant_get_uint32(v); break;
  default: return FALSE;
  }
  return TRUE;
}

char *bz_name(BtDevice *d) {
  char *s = bz_str(d->dev, "Alias");
  if (!s)
    s = bz_str(d->dev, "Name");
  return s ? s : g_strdup(d->address);
}

char *bz_label(BtDevice *d) {
  char *name = bz_name(d);
  g_autoptr(GPtrArray) list = bz_devices();
  for (guint i = 0; i < list->len; i++) {
    BtDevice *o = list->pdata[i];
    g_autofree char *other = g_str_equal(o->address, d->address) ? NULL : bz_name(o);
    if (other && g_str_equal(other, name)) {
      char *label = g_strdup_printf("%s ·%s", name, d->address + 12);
      g_free(name);
      return label;
    }
  }
  return name;
}

gboolean bz_has_name(BtDevice *d) {
  g_autoptr(GVariant) v = bz_prop(d->dev, "Name");
  return v != NULL;
}

/* percent of a kernel power supply; drivers that only know levels (Switch
 * controllers) get the middle of the level's range */
static int supply_percent(const char *dir) {
  g_autofree char *cap = g_build_filename(dir, "capacity", NULL);
  g_autofree char *lvl = g_build_filename(dir, "capacity_level", NULL);
  g_autofree char *text = NULL;
  if (g_file_get_contents(cap, &text, NULL, NULL))
    return CLAMP(atoi(text), 0, 100);
  if (!g_file_get_contents(lvl, &text, NULL, NULL))
    return -1;
  static const struct { const char *level; int pct; } levels[] = {
    {"Full", 100}, {"High", 75}, {"Normal", 50}, {"Low", 25}, {"Critical", 5}};
  for (guint i = 0; i < G_N_ELEMENTS(levels); i++)
    if (g_str_has_prefix(text, levels[i].level))
      return levels[i].pct;
  return -1;
}

/* Some HID devices (e.g. PlayStation, Switch controllers) report their battery
 * only to the kernel: /sys/class/power_supply/<driver prefix>-<address>[-battery],
 * or named after the HID device and found under its sysfs dir */
static int kernel_battery(BtDevice *d) {
  g_autofree char *mac = g_ascii_strdown(d->address, -1);
  g_autoptr(GDir) dir = g_dir_open("/sys/class/power_supply", 0, NULL);
  const char *e;
  while (dir && (e = g_dir_read_name(dir))) {
    if (!strstr(e, mac))
      continue;
    g_autofree char *path = g_build_filename("/sys/class/power_supply", e, NULL);
    int pct = supply_percent(path);
    if (pct >= 0)
      return pct;
  }
  g_autofree char *hid = bz_hid_dir(d->address);
  g_autofree char *sup = hid ? g_build_filename(hid, "power_supply", NULL) : NULL;
  g_autoptr(GDir) hdir = sup ? g_dir_open(sup, 0, NULL) : NULL;
  while (hdir && (e = g_dir_read_name(hdir))) {
    g_autofree char *path = g_build_filename(sup, e, NULL);
    int pct = supply_percent(path);
    if (pct >= 0)
      return pct;
  }
  return -1;
}

char *bz_hid_dir(const char *addr) {
  g_autofree char *want = g_strconcat("HID_UNIQ=", addr, NULL);
  g_autoptr(GDir) dir = g_dir_open("/sys/bus/hid/devices", 0, NULL);
  const char *e;
  while (dir && (e = g_dir_read_name(dir))) {
    if (!g_str_has_prefix(e, "0005:")) /* bus 0005 = Bluetooth */
      continue;
    g_autofree char *path = g_build_filename("/sys/bus/hid/devices", e, "uevent", NULL);
    g_autofree char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL))
      continue;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++)
      if (g_ascii_strcasecmp(*l, want) == 0)
        return g_build_filename("/sys/bus/hid/devices", e, NULL);
  }
  return NULL;
}

char *bz_hid_attr(BtDevice *d, const char *attr) {
  g_autofree char *dir = bz_hid_dir(d->address);
  g_autofree char *path = dir ? g_build_filename(dir, attr, NULL) : NULL;
  char *text = NULL;
  if (!path || !g_file_get_contents(path, &text, NULL, NULL))
    return NULL;
  return g_strstrip(text);
}

/* Names BlueZ's wiimote plugin matches to supply the binary PIN. */
gboolean bz_is_wii(BtDevice *d) {
  static const char *names[] = {"Nintendo RVL-CNT-01", "Nintendo RVL-CNT-01-TR",
                                "Nintendo RVL-CNT-01-UC", "Nintendo RVL-WBC-01"};
  g_autofree char *name = bz_str(d->dev, "Name");
  for (gsize i = 0; name && i < G_N_ELEMENTS(names); i++)
    if (g_str_equal(name, names[i]))
      return TRUE;
  g_autofree char *ma = bz_str(d->dev, "Modalias");
  return ma && (g_str_has_prefix(ma, "usb:v057Ep0306") || g_str_has_prefix(ma, "usb:v057Ep0330"));
}

int bz_battery(BtDevice *d) {
  gint64 v;
  if (bz_int(d->battery, "Percentage", &v))
    return (int)v;
  return bz_bool(d->dev, "Connected") ? kernel_battery(d) : -1;
}

gboolean bz_has_uuid(BtDevice *d, const char *short_uuid) {
  g_auto(GStrv) uuids = bz_strv(d->dev, "UUIDs");
  g_autofree char *full = g_strdup_printf("0000%s-0000-1000-8000-00805f9b34fb", short_uuid);
  for (char **u = uuids; u && *u; u++)
    if (g_ascii_strcasecmp(*u, full) == 0)
      return TRUE;
  return FALSE;
}

/* BR/EDR Read RSSI is relative to the golden receive range, whose lower
 * limit is at most -56 dBm; map it to a rough absolute value. */
int bz_link_dbm(BtDevice *d) {
  if (d->link_le)
    return d->link_rssi;
  return d->link_rssi < 0 ? -56 + d->link_rssi : d->link_rssi > 0 ? -36 + d->link_rssi : -46;
}

gboolean bz_rssi(BtDevice *d, int *dbm) {
  gint64 v;
  if (bz_int(d->dev, "RSSI", &v)) {
    *dbm = (int)v;
    return TRUE;
  }
  if (d->link_valid && bz_bool(d->dev, "Connected")) {
    *dbm = bz_link_dbm(d);
    return TRUE;
  }
  return FALSE;
}

void bz_poll_link(void) {
  g_autoptr(GPtrArray) list = bz_devices();
  for (guint i = 0; i < list->len; i++) {
    BtDevice *d = list->pdata[i];
    BtAdapter *a = bz_dev_adapter(d);
    const char *base = a ? strrchr(a->path, '/') : NULL;
    int dev_id = base && g_str_has_prefix(base, "/hci") ? atoi(base + 4) : 0;
    d->link_valid = bz_bool(d->dev, "Connected") &&
                    hci_read_rssi(dev_id, d->address, &d->link_rssi, &d->link_le);
    if (d->link_valid && !bz_prop_present(d->dev, "RSSI"))
      push_rssi(d, bz_link_dbm(d));
  }
  app_dirty();
}

char *bz_gatt_char(BtDevice *d, const char *short_uuid) {
  g_autofree char *full = g_strdup_printf("0000%s-0000-1000-8000-00805f9b34fb", short_uuid);
  g_autofree char *prefix = g_strconcat(d->path, "/", NULL);
  GList *objs = g_dbus_object_manager_get_objects(mgr);
  char *found = NULL;
  for (GList *l = objs; l && !found; l = l->next) {
    const char *path = g_dbus_object_get_object_path(l->data);
    if (!g_str_has_prefix(path, prefix))
      continue;
    g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, BZ_GATT_CHAR);
    g_autofree char *uuid = i ? bz_str(G_DBUS_PROXY(i), "UUID") : NULL;
    if (uuid && g_ascii_strcasecmp(uuid, full) == 0)
      found = g_strdup(path);
  }
  g_list_free_full(objs, g_object_unref);
  return found;
}

void bz_set_busy(BtDevice *d, const char *label) {
  g_free(d->busy);
  d->busy = g_strdup(label);
  app_dirty();
}

typedef struct {
  char *addr;
  BzDone cb;
  gpointer ud;
} CallCtx;

static void call_done(GObject *src, GAsyncResult *res, gpointer data) {
  CallCtx *c = data;
  GError *e = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
  if (r)
    g_variant_unref(r);
  if (c->cb)
    c->cb(c->addr, e, c->ud);
  else if (e)
    app_log(LOG_ERR, "%s", bz_err_msg(e));
  g_clear_error(&e);
  g_free(c->addr);
  g_free(c);
  app_dirty();
}

void bz_call(const char *path, const char *iface, const char *method, GVariant *args,
             int timeout_ms, const char *addr, BzDone cb, gpointer ud) {
  CallCtx *c = g_new0(CallCtx, 1);
  c->addr = g_strdup(addr);
  c->cb = cb;
  c->ud = ud;
  g_dbus_connection_call(conn, "org.bluez", path, iface, method, args, NULL,
                         G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, call_done, c);
}

void bz_dev_call(BtDevice *d, const char *method, GVariant *args, int timeout_ms, BzDone cb, gpointer ud) {
  bz_call(d->path, BZ_DEVICE, method, args, timeout_ms, d->path, cb, ud);
}

void bz_set(const char *path, const char *iface, const char *prop, GVariant *v,
            const char *addr, BzDone cb, gpointer ud) {
  bz_call(path, "org.freedesktop.DBus.Properties", "Set",
          g_variant_new("(ssv)", iface, prop, v), 10000, addr, cb, ud);
}

void bz_remove(BtDevice *d, BzDone cb, gpointer ud) {
  g_autofree char *adapter = bz_str(d->dev, "Adapter");
  if (!adapter)
    adapter = g_path_get_dirname(d->path);
  bz_call(adapter, BZ_ADAPTER, "RemoveDevice", g_variant_new("(o)", d->path), 10000,
          d->path, cb, ud);
}

static void discovery_done(const char *addr, GError *e, gpointer ud) {
  (void)addr;
  /* "not started"/"in progress" are harmless when toggling quickly */
  if (e && !bz_err_is(e, "InProgress") && !bz_err_is(e, "Failed"))
    app_log(LOG_WARN, "%s discovery: %s", ud ? "Start" : "Stop", bz_err_msg(e));
}

static void adapter_discovery(BtAdapter *a, gboolean on, const char *transport) {
  if (on) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Transport", g_variant_new_string(transport ? transport : "auto"));
    g_variant_builder_add(&b, "{sv}", "DuplicateData", g_variant_new_boolean(TRUE));
    bz_call(a->path, BZ_ADAPTER, "SetDiscoveryFilter", g_variant_new("(a{sv})", &b), 5000, NULL,
            discovery_done, GINT_TO_POINTER(1));
  }
  bz_call(a->path, BZ_ADAPTER, on ? "StartDiscovery" : "StopDiscovery", NULL, 5000, NULL,
          discovery_done, GINT_TO_POINTER(on));
}

/* Showing all adapters: also every other powered adapter. */
void bz_discovery(gboolean on, const char *transport) {
  BtAdapter *cur = bz_adapter();
  for (guint i = 0; i < adapters->len; i++) {
    BtAdapter *a = adapters->pdata[i];
    if (a == cur || (all_adapters && bz_bool(a->proxy, "Powered")))
      adapter_discovery(a, on, transport);
  }
}

gboolean bz_discovering(void) {
  BtAdapter *cur = bz_adapter();
  for (guint i = 0; i < adapters->len; i++) {
    BtAdapter *a = adapters->pdata[i];
    if ((a == cur || all_adapters) && bz_bool(a->proxy, "Discovering"))
      return TRUE;
  }
  return FALSE;
}

gboolean bz_err_is(const GError *e, const char *name) {
  if (!e)
    return FALSE;
  g_autofree char *remote = g_dbus_error_get_remote_error(e);
  return remote && g_str_has_prefix(remote, "org.bluez.Error.") &&
         g_str_equal(remote + strlen("org.bluez.Error."), name);
}

const char *bz_err_msg(const GError *e) {
  if (!e)
    return "";
  const char *m = e->message;
  if (g_str_has_prefix(m, "GDBus.Error:")) {
    const char *sep = strstr(m, ": ");
    if (sep)
      return sep + 2;
  }
  return m;
}
