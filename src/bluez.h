#pragma once
#include <gio/gio.h>

#define BZ_DEVICE  "org.bluez.Device1"
#define BZ_ADAPTER "org.bluez.Adapter1"
#define BZ_BATTERY "org.bluez.Battery1"
#define BZ_GATT_CHAR "org.bluez.GattCharacteristic1"

#define RSSI_HIST 48

typedef struct {
  char *path;
  char *address;
  GDBusProxy *dev;
  GDBusProxy *battery;    /* may be NULL */
  gint64 last_seen;       /* monotonic µs of last RSSI update, 0 = never */
  gint16 rssi_hist[RSSI_HIST];
  int hist_len;
  char *busy;             /* label of running operation or NULL */
  int link_rssi;          /* HCI Read RSSI of the live connection */
  gboolean link_valid;
  gboolean link_le;       /* LE: dBm; BR/EDR: dB relative to golden range */
  gboolean user_disconnect;
} BtDevice;

typedef struct {
  char *path;
  GDBusProxy *proxy;
} BtAdapter;

/* d == NULL: adapter event. prop "+added"/"+removed" for device lifecycle.
 * val is NULL when the property was invalidated. */
typedef void (*BzEventFn)(BtDevice *d, const char *prop, GVariant *val);
typedef void (*BzDone)(const char *id, GError *err, gpointer ud);

gboolean bz_init(BzEventFn handler, GError **err);
GDBusConnection *bz_conn(void);

GPtrArray *bz_adapters(void);
BtAdapter *bz_adapter(void);
void bz_select_adapter(guint idx); /* also limits the device list to it */
void bz_show_all(void);            /* list devices of every adapter (default) */
gboolean bz_showing_all(void);
BtAdapter *bz_dev_adapter(BtDevice *d);
GPtrArray *bz_devices(void);   /* new array (not owning) for the shown adapter(s) */
BtDevice *bz_find(const char *id); /* object path (exact) or address (any adapter) */

/* Cached property getters. NULL proxy is allowed. */
char *bz_str(GDBusProxy *p, const char *prop);
char **bz_strv(GDBusProxy *p, const char *prop);
gboolean bz_bool(GDBusProxy *p, const char *prop);
gboolean bz_int(GDBusProxy *p, const char *prop, gint64 *out);
GVariant *bz_prop(GDBusProxy *p, const char *prop);

char *bz_name(BtDevice *d);       /* alias, name or address */
char *bz_label(BtDevice *d);      /* name, plus address tail if another device shares it */
gboolean bz_has_name(BtDevice *d);
int bz_battery(BtDevice *d);      /* -1 if unknown */
gboolean bz_rssi(BtDevice *d, int *dbm); /* scan RSSI, else estimate from the live link */
int bz_link_dbm(BtDevice *d);
void bz_poll_link(void);          /* refresh link RSSI of connected devices */
char *bz_hid_dir(const char *addr);         /* sysfs dir of the kernel's BT HID device, or NULL */
char *bz_hid_attr(BtDevice *d, const char *attr); /* stripped sysfs attribute of it, or NULL */
gboolean bz_is_wii(BtDevice *d);           /* Wii Remote / Plus, Balance Board, Wii U Pro */
gboolean bz_has_uuid(BtDevice *d, const char *short_uuid);
char *bz_gatt_char(BtDevice *d, const char *short_uuid); /* object path, or NULL */
void bz_set_busy(BtDevice *d, const char *label);

void bz_call(const char *path, const char *iface, const char *method, GVariant *args,
             int timeout_ms, const char *addr, BzDone cb, gpointer ud);
void bz_dev_call(BtDevice *d, const char *method, GVariant *args, int timeout_ms, BzDone cb, gpointer ud);
void bz_set(const char *path, const char *iface, const char *prop, GVariant *v,
            const char *addr, BzDone cb, gpointer ud);
void bz_remove(BtDevice *d, BzDone cb, gpointer ud);
void bz_discovery(gboolean on, const char *transport);
gboolean bz_discovering(void);   /* any shown adapter is scanning */

gboolean bz_err_is(const GError *e, const char *name);  /* e.g. "AuthenticationFailed" */
const char *bz_err_msg(const GError *e);
