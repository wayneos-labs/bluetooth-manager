#include "gamepad.h"
#include "app.h"
#include "bluez.h"
#include "config.h"
#include "dsu.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <linux/uinput.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* The kernel splits a Wii Remote into several input devices; the Nunchuk is
 * one of its own without a joystick node, so most games never see it. Merge
 * Remote + Nunchuk into one virtual pad with the Xbox 360 button layout and
 * grab the originals so input isn't doubled. No motion: SDL pairs a pad with
 * its motion sensor by "uniq", which uinput devices can't have. */

enum { SRC_REMOTE, SRC_NUNCHUK, N_SRC };
static const char *src_names[N_SRC] = {"Nintendo Wii Remote", "Nintendo Wii Remote Nunchuk"};

typedef struct {
  char *addr;
  int ui;                 /* uinput fd */
  int fd[N_SRC];
  guint watch[N_SRC];
  struct input_absinfo stick[2]; /* Nunchuk ABS_HAT0X/Y ranges */
  gboolean up, down, left, right;
} Pad;

static GHashTable *pads; /* addr -> Pad */
static guint scan_id;

static void emit(Pad *p, int type, int code, int value) {
  struct input_event ev = {.type = type, .code = code, .value = value};
  if (write(p->ui, &ev, sizeof ev) < 0)
    return; /* uinput gone: the next scan rebuilds the pad */
}

static void close_src(Pad *p, int s) {
  if (p->watch[s])
    g_source_remove(p->watch[s]);
  if (p->fd[s] >= 0)
    close(p->fd[s]);
  p->watch[s] = 0;
  p->fd[s] = -1;
  if (s == SRC_NUNCHUK && p->ui >= 0) { /* unplugged: release stick, C and Z */
    emit(p, EV_ABS, ABS_X, 0);
    emit(p, EV_ABS, ABS_Y, 0);
    emit(p, EV_ABS, ABS_Z, 0);
    emit(p, EV_KEY, BTN_TL, 0);
    emit(p, EV_SYN, SYN_REPORT, 0);
  }
}

static void pad_free(Pad *p) {
  for (int s = 0; s < N_SRC; s++)
    close_src(p, s);
  if (p->ui >= 0) {
    ioctl(p->ui, UI_DEV_DESTROY);
    close(p->ui);
  }
  g_free(p->addr);
  g_free(p);
}

static int scale(const struct input_absinfo *a, int v) {
  int mid = (a->minimum + a->maximum) / 2, half = MAX(1, (a->maximum - a->minimum) / 2);
  return CLAMP((v - mid) * 32767 / half, -32768, 32767);
}

static void translate(Pad *p, int s, const struct input_event *ev) {
  if (ev->type == EV_SYN) {
    emit(p, EV_SYN, SYN_REPORT, 0);
    return;
  }
  if (s == SRC_NUNCHUK) {
    if (ev->type == EV_ABS && ev->code == ABS_HAT0X)
      emit(p, EV_ABS, ABS_X, scale(&p->stick[0], ev->value));
    else if (ev->type == EV_ABS && ev->code == ABS_HAT0Y) /* Wii: up is positive */
      emit(p, EV_ABS, ABS_Y, -scale(&p->stick[1], ev->value));
    else if (ev->type == EV_KEY && ev->code == BTN_C)
      emit(p, EV_KEY, BTN_TL, !!ev->value);
    else if (ev->type == EV_KEY && ev->code == BTN_Z)
      emit(p, EV_ABS, ABS_Z, ev->value ? 255 : 0);
    return;
  }
  if (ev->type != EV_KEY || ev->value == 2) /* skip key repeats */
    return;
  int on = !!ev->value;
  switch (ev->code) {
  case BTN_A:         emit(p, EV_KEY, BTN_A, on); return;
  case BTN_B:         emit(p, EV_KEY, BTN_B, on); return;
  case BTN_1:         emit(p, EV_KEY, BTN_X, on); return;
  case BTN_2:         emit(p, EV_KEY, BTN_Y, on); return;
  case KEY_NEXT:      emit(p, EV_KEY, BTN_START, on); return;  /* + */
  case KEY_PREVIOUS:  emit(p, EV_KEY, BTN_SELECT, on); return; /* − */
  case BTN_MODE:      emit(p, EV_KEY, BTN_MODE, on); return;   /* Home */
  case KEY_UP:        p->up = on; break;
  case KEY_DOWN:      p->down = on; break;
  case KEY_LEFT:      p->left = on; break;
  case KEY_RIGHT:     p->right = on; break;
  default:            return;
  }
  emit(p, EV_ABS, ABS_HAT0X, p->right - p->left);
  emit(p, EV_ABS, ABS_HAT0Y, p->down - p->up);
}

static gboolean on_input(int fd, GIOCondition cond, gpointer data) {
  Pad *p = data;
  int s = fd == p->fd[SRC_REMOTE] ? SRC_REMOTE : SRC_NUNCHUK;
  struct input_event evs[64];
  ssize_t n = (cond & G_IO_IN) ? read(fd, evs, sizeof evs) : -1;
  if (n < 0 && (errno == EAGAIN || errno == EINTR))
    return G_SOURCE_CONTINUE;
  if (n <= 0) { /* device removed (extension unplugged or link down) */
    p->watch[s] = 0;
    close_src(p, s);
    return G_SOURCE_REMOVE;
  }
  for (ssize_t i = 0; i < n / (ssize_t)sizeof *evs; i++) {
    translate(p, s, &evs[i]);
    if (s == SRC_NUNCHUK) /* our grab hides its motion from the DSU server */
      dsu_nunchuk_input(p->addr, &evs[i]);
  }
  return G_SOURCE_CONTINUE;
}

static int uinput_create(void) {
  int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    app_log(LOG_ERR, "Wii gamepad: can't open /dev/uinput: %s", g_strerror(errno));
    return -1;
  }
  static const int keys[] = {BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT,
                             BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR};
  ioctl(fd, UI_SET_EVBIT, EV_KEY);
  ioctl(fd, UI_SET_EVBIT, EV_ABS);
  for (gsize i = 0; i < G_N_ELEMENTS(keys); i++)
    ioctl(fd, UI_SET_KEYBIT, keys[i]);
  static const struct { int code, min, max, fuzz, flat; } axes[] = {
    {ABS_X, -32768, 32767, 16, 128}, {ABS_Y, -32768, 32767, 16, 128}, {ABS_Z, 0, 255, 0, 0},
    {ABS_RX, -32768, 32767, 16, 128}, {ABS_RY, -32768, 32767, 16, 128}, {ABS_RZ, 0, 255, 0, 0},
    {ABS_HAT0X, -1, 1, 0, 0}, {ABS_HAT0Y, -1, 1, 0, 0},
  };
  for (gsize i = 0; i < G_N_ELEMENTS(axes); i++) {
    struct uinput_abs_setup a = {.code = axes[i].code,
                                 .absinfo = {.minimum = axes[i].min, .maximum = axes[i].max,
                                             .fuzz = axes[i].fuzz, .flat = axes[i].flat}};
    ioctl(fd, UI_SET_ABSBIT, axes[i].code);
    ioctl(fd, UI_ABS_SETUP, &a);
  }
  /* No vendor/product: SDL then uses our name and its generic mapping; the
   * real Wii ids would pull in database entries for the raw kernel layout. */
  struct uinput_setup us = {.id = {.bustype = BUS_VIRTUAL, .version = 1}};
  g_strlcpy(us.name, "Nintendo Wii Remote", sizeof us.name);
  if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
    app_log(LOG_ERR, "Wii gamepad: creating the virtual pad failed: %s", g_strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

/* evdev node of the named input device under the Remote's HID device */
char *gamepad_find_node(const char *hid, const char *name) {
  g_autofree char *base = g_build_filename(hid, "input", NULL);
  g_autoptr(GDir) dir = g_dir_open(base, 0, NULL);
  const char *in;
  while (dir && (in = g_dir_read_name(dir))) {
    g_autofree char *np = g_build_filename(base, in, "name", NULL);
    g_autofree char *n = NULL;
    if (!g_file_get_contents(np, &n, NULL, NULL) || !g_str_equal(g_strstrip(n), name))
      continue;
    g_autofree char *ip = g_build_filename(base, in, NULL);
    g_autoptr(GDir) sub = g_dir_open(ip, 0, NULL);
    const char *e;
    while (sub && (e = g_dir_read_name(sub)))
      if (g_str_has_prefix(e, "event"))
        return g_build_filename("/dev/input", e, NULL);
  }
  return NULL;
}

static void open_src(Pad *p, const char *hid, int s) {
  g_autofree char *node = gamepad_find_node(hid, src_names[s]);
  if (!node)
    return;
  int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return;
  if (ioctl(fd, EVIOCGRAB, 1) < 0) { /* another instance still owns it: retry next scan */
    close(fd);
    return;
  }
  if (s == SRC_NUNCHUK) {
    ioctl(fd, EVIOCGABS(ABS_HAT0X), &p->stick[0]);
    ioctl(fd, EVIOCGABS(ABS_HAT0Y), &p->stick[1]);
  }
  p->fd[s] = fd;
  p->watch[s] = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_input, p);
}

static gboolean scan(gpointer data) {
  (void)data;
  if (!cfg.wii_gamepad) { /* switched off, e.g. for Dolphin's "Real Wii Remote" */
    g_hash_table_remove_all(pads);
    return G_SOURCE_CONTINUE;
  }
  g_autoptr(GHashTable) live = g_hash_table_new(g_str_hash, g_str_equal);
  g_autoptr(GPtrArray) devs = bz_devices();
  for (guint i = 0; i < devs->len; i++) {
    BtDevice *d = devs->pdata[i];
    if (!bz_bool(d->dev, "Connected") || !bz_is_wii(d))
      continue;
    g_autofree char *hid = bz_hid_dir(d->address);
    if (!hid)
      continue;
    Pad *p = g_hash_table_lookup(pads, d->address);
    if (!p) {
      g_autofree char *remote = gamepad_find_node(hid, src_names[SRC_REMOTE]);
      if (!remote) /* Balance Board, Pro Controller: nothing to merge */
        continue;
      int ui = uinput_create();
      if (ui < 0)
        continue;
      app_log(LOG_OK, "Wii gamepad: %s merged into one virtual pad", d->address);
      p = g_new0(Pad, 1);
      p->addr = g_strdup(d->address);
      p->ui = ui;
      p->fd[0] = p->fd[1] = -1;
      g_hash_table_insert(pads, p->addr, p);
    }
    g_hash_table_add(live, p->addr);
    for (int s = 0; s < N_SRC; s++)
      if (p->fd[s] < 0)
        open_src(p, hid, s);
  }
  GHashTableIter it;
  gpointer key, val;
  g_hash_table_iter_init(&it, pads);
  while (g_hash_table_iter_next(&it, &key, &val))
    if (!g_hash_table_contains(live, key)) {
      app_log(LOG_INFO, "Wii gamepad: %s gone, virtual pad removed", (char *)key);
      g_hash_table_iter_remove(&it);
    }
  return G_SOURCE_CONTINUE;
}

guint gamepad_count(void) {
  return pads ? g_hash_table_size(pads) : 0;
}

gboolean gamepad_has(const char *addr) {
  return pads && g_hash_table_contains(pads, addr);
}

void gamepad_set_active(gboolean on) {
  if (!pads)
    pads = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)pad_free);
  if (on && !scan_id) {
    scan_id = g_timeout_add_seconds(1, scan, NULL);
  } else if (!on && scan_id) {
    g_source_remove(scan_id);
    scan_id = 0;
    g_hash_table_remove_all(pads); /* release the grabs for the other instance */
  }
}
