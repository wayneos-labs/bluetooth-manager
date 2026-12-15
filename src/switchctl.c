#include "switchctl.h"
#include "app.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <string.h>
#include <unistd.h>

/* The colours live in the controller's SPI flash at 0x6050 (body, buttons).
 * hid-nintendo doesn't publish them, so ask once with subcommand 0x10 over
 * hidraw; the kernel driver stays bound and ignores the extra reply.
 * hidraw access needs a udev rule (README). */

#define COLOR_ADDR 0x6050
#define COLOR_LEN 6
#define REPLY_TIMEOUT_MS 1000

typedef enum { ST_IDLE, ST_PENDING, ST_DONE } State;

typedef struct {
  char *addr;
  State st;
  guint32 body, buttons;
  int fd, tries;
  guint watch, timeout;
  gint64 retry_at; /* monotonic µs */
} Ctl;

static GHashTable *ctls; /* addr -> Ctl, kept for the session: colours never change */
static gboolean warned_access;
static GHashTable *woken; /* addr -> HID device name of the connection that got 08 00 */
static guint wake_id;

gboolean switchctl_is(BtDevice *d) {
  g_autofree char *ma = bz_str(d->dev, "Modalias");
  return ma && (g_str_has_prefix(ma, "usb:v057Ep2006") || g_str_has_prefix(ma, "usb:v057Ep2007") ||
                g_str_has_prefix(ma, "usb:v057Ep2009"));
}

static void finish(Ctl *c, gint64 retry_in) {
  if (c->watch)
    g_source_remove(c->watch);
  if (c->timeout)
    g_source_remove(c->timeout);
  if (c->fd >= 0)
    close(c->fd);
  c->watch = c->timeout = 0;
  c->fd = -1;
  if (c->st == ST_PENDING) {
    c->st = ST_IDLE;
    c->retry_at = g_get_monotonic_time() + retry_in;
  }
}

static gboolean on_timeout(gpointer data) {
  Ctl *c = data;
  c->timeout = 0;
  finish(c, ++c->tries < 3 ? 5 * G_USEC_PER_SEC : 60 * G_USEC_PER_SEC);
  return G_SOURCE_REMOVE;
}

static gboolean on_reply(int fd, GIOCondition cond, gpointer data) {
  Ctl *c = data;
  guint8 r[64];
  ssize_t n = (cond & G_IO_IN) ? read(fd, r, sizeof r) : -1;
  if (n < 0 && (errno == EAGAIN || errno == EINTR))
    return G_SOURCE_CONTINUE;
  if (n <= 0) { /* disconnected */
    c->watch = 0;
    finish(c, 5 * G_USEC_PER_SEC);
    return G_SOURCE_REMOVE;
  }
  /* 0x21: subcommand reply; [14] subcommand, [15..18] address, [20..] data */
  if (n < 20 + COLOR_LEN || r[0] != 0x21 || r[14] != 0x10 ||
      (guint32)(r[15] | r[16] << 8 | r[17] << 16 | (guint32)r[18] << 24) != COLOR_ADDR)
    return G_SOURCE_CONTINUE;
  c->body = r[20] << 16 | r[21] << 8 | r[22];
  c->buttons = r[23] << 16 | r[24] << 8 | r[25];
  c->st = ST_DONE;
  c->watch = 0;
  finish(c, 0);
  app_dirty();
  return G_SOURCE_REMOVE;
}

static char *hidraw_node(const char *addr) {
  g_autofree char *hid = bz_hid_dir(addr);
  g_autofree char *dir = hid ? g_build_filename(hid, "hidraw", NULL) : NULL;
  g_autoptr(GDir) d = dir ? g_dir_open(dir, 0, NULL) : NULL;
  const char *e = d ? g_dir_read_name(d) : NULL;
  return e ? g_build_filename("/dev", e, NULL) : NULL;
}

static int open_hidraw(const char *node) {
  int fd = open(node, O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0 && errno == EACCES && !warned_access) {
    warned_access = TRUE;
    app_log(LOG_WARN, "Switch controllers need access to %s (colours, reconnect by button): see the udev rule in the README", node);
  }
  return fd;
}

/* Subcommand 0x08 00 ("shipment low power state" off): fast reconnect on and
 * sleep instead of power-off when disconnected. A Switch sends it after every
 * connection; measured: without it a Joy-Con never pages the PC again. */
static gboolean wake_scan(gpointer data) {
  (void)data;
  g_autoptr(GPtrArray) devs = bz_devices();
  for (guint i = 0; i < devs->len; i++) {
    BtDevice *d = devs->pdata[i];
    if (!bz_bool(d->dev, "Connected") || !switchctl_is(d))
      continue;
    g_autofree char *hid = bz_hid_dir(d->address);
    g_autofree char *inputs = hid ? g_build_filename(hid, "input", NULL) : NULL;
    if (!inputs || !g_file_test(inputs, G_FILE_TEST_IS_DIR)) /* kernel driver still setting it up */
      continue;
    g_autofree char *conn = g_path_get_basename(hid); /* new name on every connection */
    if (g_strcmp0(g_hash_table_lookup(woken, d->address), conn) == 0)
      continue;
    g_autofree char *node = hidraw_node(d->address);
    int fd = node ? open_hidraw(node) : -1;
    if (fd < 0)
      continue;
    static const guint8 cmd[12] = {0x01, 0x00, 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x08, 0x00};
    gboolean ok = write(fd, cmd, sizeof cmd) == sizeof cmd;
    close(fd);
    if (ok)
      g_hash_table_insert(woken, g_strdup(d->address), g_steal_pointer(&conn));
  }
  return G_SOURCE_CONTINUE;
}

void switchctl_set_active(gboolean on) {
  if (!woken)
    woken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  if (on && !wake_id) {
    wake_id = g_timeout_add_seconds(1, wake_scan, NULL);
  } else if (!on && wake_id) {
    g_source_remove(wake_id);
    wake_id = 0;
  }
}

static void start(Ctl *c) {
  g_autofree char *node = hidraw_node(c->addr);
  if (!node) { /* kernel device not there yet */
    c->retry_at = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    return;
  }
  c->fd = open_hidraw(node);
  if (c->fd < 0) {
    c->retry_at = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    return;
  }
  /* output report 0x01: counter, neutral rumble, subcommand 0x10 SPI read (address, length) */
  guint8 cmd[16] = {0x01, 0x00, 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x10,
                    COLOR_ADDR & 0xff, COLOR_ADDR >> 8 & 0xff, 0, 0, COLOR_LEN};
  if (write(c->fd, cmd, sizeof cmd) != sizeof cmd) {
    close(c->fd);
    c->fd = -1;
    c->retry_at = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    return;
  }
  c->st = ST_PENDING;
  c->watch = g_unix_fd_add(c->fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_reply, c);
  c->timeout = g_timeout_add(REPLY_TIMEOUT_MS, on_timeout, c);
}

gboolean switchctl_colors(BtDevice *d, guint32 *body, guint32 *buttons) {
  if (!switchctl_is(d))
    return FALSE;
  if (!ctls)
    ctls = g_hash_table_new(g_str_hash, g_str_equal);
  Ctl *c = g_hash_table_lookup(ctls, d->address);
  if (!c) {
    c = g_new0(Ctl, 1);
    c->addr = g_strdup(d->address);
    c->fd = -1;
    g_hash_table_insert(ctls, c->addr, c);
  }
  if (c->st == ST_DONE) {
    *body = c->body;
    *buttons = c->buttons;
    return TRUE;
  }
  if (c->st == ST_IDLE && bz_bool(d->dev, "Connected") && g_get_monotonic_time() >= c->retry_at)
    start(c);
  return FALSE;
}

const char *switchctl_glyph(BtDevice *d) {
  g_autofree char *ma = bz_str(d->dev, "Modalias");
  return ma && g_str_has_prefix(ma, "usb:v057Ep2006") ? "Ⓛ" : ma && g_str_has_prefix(ma, "usb:v057Ep2007") ? "Ⓡ" : "Ⓟ";
}

const char *switchctl_color_name(guint32 rgb) {
  static const struct { guint32 rgb; const char *name; } names[] = {
    {0x828282, "Gray"},        {0x0ab9e6, "Neon Blue"},   {0xff3c28, "Neon Red"},
    {0xe6ff00, "Neon Yellow"}, {0xff3278, "Neon Pink"},   {0x1edc00, "Neon Green"},
    {0x4655f5, "Blue"},        {0xb400e6, "Neon Purple"}, {0xfaa005, "Neon Orange"},
  };
  for (guint i = 0; i < G_N_ELEMENTS(names); i++)
    if (names[i].rgb == rgb)
      return names[i].name;
  return NULL;
}
