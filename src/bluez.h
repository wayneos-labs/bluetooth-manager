#pragma once
#include <gio/gio.h>

#define BZ_DEVICE  "org.bluez.Device1"
#define BZ_ADAPTER "org.bluez.Adapter1"
#define BZ_BATTERY "org.bluez.Battery1"

#define RSSI_HIST 24

typedef struct {
  char *path;
  char *address;
  GDBusProxy *dev;
  GDBusProxy *battery;    /* may be NULL */
  gint64 last_seen;       /* monotonic µs of last RSSI update, 0 = never */
  gint16 rssi_hist[RSSI_HIST];
  int hist_len;
  char *busy;             /* label of running operation or NULL */
  gboolean user_disconnect;
} BtDevice;

typedef struct {
  char *path;
  GDBusProxy *proxy;
} BtAdapter;

/* d == NULL: adapter event. prop "+added"/"+removed" for device lifecycle.
 * val is NULL when the property was invalidated. */
typedef void (*BzEventFn)(BtDevice *d, const char *prop, GVariant *val);
typedef void (*BzDone)(const char *addr, GError *err, gpointer ud);

gboolean bz_init(BzEventFn handler, GError **err);
GDBusConnection *bz_conn(void);

GPtrArray *bz_adapters(void);
BtAdapter *bz_adapter(void);
void bz_select_adapter(guint idx);
GPtrArray *bz_devices(void);   /* new array (not owning) for current adapter */
BtDevice *bz_find(const char *addr);

/* Cached property getters. NULL proxy is allowed. */
char *bz_str(GDBusProxy *p, const char *prop);
char **bz_strv(GDBusProxy *p, const char *prop);
gboolean bz_bool(GDBusProxy *p, const char *prop);
gboolean bz_int(GDBusProxy *p, const char *prop, gint64 *out);
GVariant *bz_prop(GDBusProxy *p, const char *prop);

char *bz_name(BtDevice *d);       /* alias, name or address */
gboolean bz_has_name(BtDevice *d);
int bz_battery(BtDevice *d);      /* -1 if unknown */
gboolean bz_has_uuid(BtDevice *d, const char *short_uuid);
void bz_set_busy(BtDevice *d, const char *label);

void bz_call(const char *path, const char *iface, const char *method, GVariant *args,
             int timeout_ms, const char *addr, BzDone cb, gpointer ud);
void bz_dev_call(BtDevice *d, const char *method, GVariant *args, int timeout_ms, BzDone cb, gpointer ud);
void bz_set(const char *path, const char *iface, const char *prop, GVariant *v,
            const char *addr, BzDone cb, gpointer ud);
void bz_remove(BtDevice *d, BzDone cb, gpointer ud);
void bz_discovery(gboolean on, const char *transport);

gboolean bz_err_is(const GError *e, const char *name);  /* e.g. "AuthenticationFailed" */
const char *bz_err_msg(const GError *e);
