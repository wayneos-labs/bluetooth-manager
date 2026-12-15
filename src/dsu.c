#include "dsu.h"
#include "app.h"
#include "bluez.h"
#include "config.h"
#include "gamepad.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <linux/input.h>
#include <math.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* SDL can't deliver Wii MotionPlus gyro on Linux, so emulators that speak the
 * cemuhook protocol (yuzu family, Dolphin, Cemu, …) get motion from here.
 * Protocol: github.com/v1993/cemuhook-protocol. Units and axes as in
 * linuxmotehook2, which reads the same kernel devices. The devices are read,
 * not grabbed, so the virtual pad keeps working alongside. */

#define N_SLOTS 4
#define CLIENT_TIMEOUT (5 * G_USEC_PER_SEC)
#define ACCEL_PER_G 102.5f
#define GYRO_PER_DPS 189.5f
#define NUNCHUK_PER_G 205.0f /* measured: 184..218; same axes as the Remote */
#define CAL_WINDOW G_USEC_PER_SEC      /* still this long → new gyro bias */
#define CAL_STD GYRO_PER_DPS          /* max standard deviation per axis that counts as still */
#define TILT_TAU 0.06f /* s: Nunchuk accelerometer smoothing before deriving rotation (measured best tradeoff) */

enum { SRC_ACCEL, SRC_MP, N_SRC };
/* per slot kind: a Remote (accelerometer + MotionPlus) or its Nunchuk (accelerometer only) */
static const char *src_names[2][N_SRC] = {
  {"Nintendo Wii Remote Accelerometer", "Nintendo Wii Remote Motion Plus"},
  {"Nintendo Wii Remote Nunchuk", NULL},
};

typedef struct {
  int idx;
  gboolean nunchuk;
  char *addr;
  guint8 mac[6];
  int fd[N_SRC];
  guint watch[N_SRC];
  int val[N_SRC][3]; /* latest ABS_RX/RY/RZ */
  guint64 stamp;     /* µs of the latest accelerometer report */
  float bias[3];     /* gyro at rest, subtracted from every report */
  float lp[3], dir[3], rate[2]; /* Nunchuk: smoothed accel, its last direction, derived pitch/roll °/s */
  guint64 lp_t;                 /* time of lp; 0 restarts the filter */
  double cal_sum[3], cal_sq[3]; /* current window */
  int cal_n;
  guint64 cal_start;
} Slot;

typedef struct {
  struct sockaddr_in to;
  guint8 flags, slot, mac[6]; /* subscription: 0 all, 1 by slot, 2 by MAC */
  gint64 seen;
  guint32 packet;
} Client;

static Slot *slots[N_SLOTS];
static GArray *clients; /* Client */
static int sock = -1;
static guint sock_watch, scan_id;
static guint32 server_id;
static gboolean bind_failed;

static guint32 crc32(const guint8 *p, gsize n) {
  static guint32 table[256];
  if (!table[1])
    for (guint32 i = 0; i < 256; i++) {
      guint32 c = i;
      for (int k = 0; k < 8; k++)
        c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
  guint32 c = 0xFFFFFFFFu;
  while (n--)
    c = table[(c ^ *p++) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

static void put16(guint8 *p, guint16 v) { v = GUINT16_TO_LE(v); memcpy(p, &v, 2); }
static void put32(guint8 *p, guint32 v) { v = GUINT32_TO_LE(v); memcpy(p, &v, 4); }
static void put64(guint8 *p, guint64 v) { v = GUINT64_TO_LE(v); memcpy(p, &v, 8); }
static void putf(guint8 *p, float f) { guint32 v; memcpy(&v, &f, 4); put32(p, v); }
static guint32 get32(const guint8 *p) { guint32 v; memcpy(&v, p, 4); return GUINT32_FROM_LE(v); }

static void send_packet(guint8 *p, gsize len, guint32 type, const struct sockaddr_in *to) {
  memcpy(p, "DSUS", 4);
  put16(p + 4, 1001);
  put16(p + 6, len - 16);
  put32(p + 8, 0);
  put32(p + 12, server_id);
  put32(p + 16, type);
  put32(p + 8, crc32(p, len));
  sendto(sock, p, len, MSG_DONTWAIT, (const struct sockaddr *)to, sizeof *to);
}

/* slot, state, model, connection, MAC, battery: shared by info and data */
static void put_slot(guint8 *b, int i) {
  Slot *s = slots[i];
  b[0] = i;
  if (!s)
    return;
  b[1] = 2;                       /* connected */
  b[2] = s->fd[SRC_MP] >= 0 || s->nunchuk ? 2 : 1; /* full gyro (Nunchuk: derived) / accelerometer only */
  b[3] = 2;                       /* Bluetooth */
  memcpy(b + 4, s->mac, 6);
}

/* accelerometer in g, DSU axes */
static void accel_g(const Slot *s, float out[3]) {
  const int *a = s->val[SRC_ACCEL];
  float per_g = s->nunchuk ? NUNCHUK_PER_G : ACCEL_PER_G;
  out[0] = a[0] / per_g;
  out[1] = -a[2] / per_g;
  out[2] = -a[1] / per_g;
}

static void send_data(Slot *s) {
  if (!clients || !clients->len)
    return;
  const int *g = s->val[SRC_MP];
  guint8 p[100] = {0}, *b = p + 20;
  put_slot(b, s->idx);
  b[11] = 1;
  b[20] = b[21] = b[22] = b[23] = 128; /* sticks neutral */
  float acc[3];
  accel_g(s, acc);
  put64(b + 48, s->stamp);
  putf(b + 56, acc[0]);
  putf(b + 60, acc[1]);
  putf(b + 64, acc[2]);
  if (s->nunchuk) { /* no gyro: pitch and roll from the accelerometer, yaw unknown */
    putf(b + 68, s->rate[0]);
    putf(b + 76, s->rate[1]);
  } else {
    putf(b + 68, (g[2] - s->bias[2]) / GYRO_PER_DPS); /* pitch */
    putf(b + 72, (g[0] - s->bias[0]) / GYRO_PER_DPS); /* yaw */
    putf(b + 76, (g[1] - s->bias[1]) / GYRO_PER_DPS); /* roll */
  }
  gint64 now = g_get_monotonic_time();
  for (guint i = clients->len; i-- > 0;) {
    Client *c = &g_array_index(clients, Client, i);
    if (now - c->seen > CLIENT_TIMEOUT) {
      g_array_remove_index_fast(clients, i);
      continue;
    }
    if ((c->flags & 1 && c->slot != s->idx) || (c->flags & 2 && memcmp(c->mac, s->mac, 6)))
      continue;
    put32(b + 12, c->packet++);
    send_packet(p, sizeof p, 0x100002, &c->to);
  }
}

static void subscribe(const struct sockaddr_in *from, const guint8 *m) {
  Client *c = NULL;
  for (guint i = 0; i < clients->len && !c; i++) {
    Client *x = &g_array_index(clients, Client, i);
    if (x->to.sin_addr.s_addr == from->sin_addr.s_addr && x->to.sin_port == from->sin_port &&
        x->flags == m[0] && x->slot == m[1] && !memcmp(x->mac, m + 2, 6))
      c = x;
  }
  if (!c) {
    Client n = {.to = *from, .flags = m[0], .slot = m[1]};
    memcpy(n.mac, m + 2, 6);
    g_array_append_val(clients, n);
    c = &g_array_index(clients, Client, clients->len - 1);
    if (clients->len == 1)
      app_log(LOG_INFO, "Wii motion: an emulator is reading motion data");
  }
  c->seen = g_get_monotonic_time();
}

static gboolean on_request(int fd, GIOCondition cond, gpointer data) {
  (void)cond, (void)data;
  guint8 b[128], p[32];
  struct sockaddr_in from;
  socklen_t fl = sizeof from;
  ssize_t n = recvfrom(fd, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
  if (n < 20 || memcmp(b, "DSUC", 4))
    return G_SOURCE_CONTINUE;
  gsize len = MIN((gsize)(b[6] | b[7] << 8) + 16, (gsize)n);
  guint32 crc = get32(b + 8);
  put32(b + 8, 0);
  if (len < 20 || crc32(b, len) != crc)
    return G_SOURCE_CONTINUE;
  const guint8 *m = b + 20;
  gsize ml = len - 20;
  switch (get32(b + 16)) {
  case 0x100000: /* protocol version */
    memset(p, 0, sizeof p);
    put16(p + 20, 1001);
    send_packet(p, 22, 0x100000, &from);
    break;
  case 0x100001: /* controller info for the listed slots */
    for (guint i = 0; ml >= 4 && i < MIN(get32(m), 4u) && 4 + i < ml; i++) {
      if (m[4 + i] >= N_SLOTS)
        continue;
      memset(p, 0, sizeof p);
      put_slot(p + 20, m[4 + i]);
      send_packet(p, 32, 0x100001, &from);
    }
    break;
  case 0x100002: /* (re)subscribe to data */
    if (ml >= 8)
      subscribe(&from, m);
    break;
  }
  return G_SOURCE_CONTINUE;
}

static void close_src(Slot *s, int src) {
  if (s->watch[src])
    g_source_remove(s->watch[src]);
  if (s->fd[src] >= 0)
    close(s->fd[src]);
  s->watch[src] = 0;
  s->fd[src] = -1;
  memset(s->val[src], 0, sizeof s->val[src]);
  if (src == SRC_MP)
    s->cal_n = 0;
}

/* The gyro reads about ±1 °/s at rest, so a view drifts. Whenever the remote
 * holds still for CAL_WINDOW, its average becomes the new bias. */
static void track_bias(Slot *s, guint64 t) {
  const int *g = s->val[SRC_MP];
  if (!s->cal_n) {
    s->cal_start = t;
    memset(s->cal_sum, 0, sizeof s->cal_sum);
    memset(s->cal_sq, 0, sizeof s->cal_sq);
  }
  for (int k = 0; k < 3; k++) {
    s->cal_sum[k] += g[k];
    s->cal_sq[k] += (double)g[k] * g[k];
  }
  if (++s->cal_n < 10 || t - s->cal_start < CAL_WINDOW)
    return;
  gboolean still = TRUE;
  double mean[3];
  for (int k = 0; k < 3; k++) {
    mean[k] = s->cal_sum[k] / s->cal_n;
    still &= s->cal_sq[k] / s->cal_n - mean[k] * mean[k] <= (double)CAL_STD * CAL_STD;
  }
  if (still)
    for (int k = 0; k < 3; k++)
      s->bias[k] = mean[k];
  s->cal_n = 0;
}

static void slot_free(int i) {
  Slot *s = slots[i];
  if (!s)
    return;
  for (int src = 0; src < N_SRC; src++)
    close_src(s, src);
  g_free(s->addr);
  g_free(s);
  slots[i] = NULL;
}

/* The Nunchuk has no gyro. How fast the smoothed gravity direction turns gives
 * pitch and roll rates; signs and gain checked against the Remote's MotionPlus
 * (gain 1.0-1.1). Shaking reads as brief rotation, turning about gravity as none. */
static void track_tilt(Slot *s, guint64 t) {
  float a[3];
  accel_g(s, a);
  float dt = (t - s->lp_t) / (float)G_USEC_PER_SEC;
  if (!s->lp_t || t <= s->lp_t || dt > 0.2f) { /* start, gap or clock switch */
    memcpy(s->lp, a, sizeof a);
    s->rate[0] = s->rate[1] = 0;
  } else {
    float k = 1 - expf(-dt / TILT_TAU);
    for (int i = 0; i < 3; i++)
      s->lp[i] += k * (a[i] - s->lp[i]);
  }
  float m = sqrtf(s->lp[0] * s->lp[0] + s->lp[1] * s->lp[1] + s->lp[2] * s->lp[2]);
  if (m < 0.1f) /* free fall: no direction */
    return;
  float u[3] = {s->lp[0] / m, s->lp[1] / m, s->lp[2] / m};
  if (s->lp_t && t > s->lp_t && dt <= 0.2f) {
    float rad_s = 180 / G_PI / dt;
    s->rate[0] = (u[1] * s->dir[2] - u[2] * s->dir[1]) * rad_s;  /* (u × dir).x */
    s->rate[1] = -(u[0] * s->dir[1] - u[1] * s->dir[0]) * rad_s; /* −(u × dir).z */
  }
  memcpy(s->dir, u, sizeof u);
  s->lp_t = t;
}

static void handle(Slot *s, int src, const struct input_event *ev) {
  if (ev->type == EV_ABS && ev->code >= ABS_RX && ev->code <= ABS_RZ) {
    s->val[src][ev->code - ABS_RX] = ev->value;
  } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
    guint64 t = (guint64)ev->input_event_sec * G_USEC_PER_SEC + ev->input_event_usec;
    if (src == SRC_ACCEL) { /* the protocol advances time with the accelerometer only */
      s->stamp = t;
      if (s->nunchuk)
        track_tilt(s, t);
    } else
      track_bias(s, t);
    send_data(s);
  }
}

static gboolean on_input(int fd, GIOCondition cond, gpointer data) {
  Slot *s = data;
  int src = fd == s->fd[SRC_ACCEL] ? SRC_ACCEL : SRC_MP;
  struct input_event evs[64];
  ssize_t n = (cond & G_IO_IN) ? read(fd, evs, sizeof evs) : -1;
  if (n < 0 && (errno == EAGAIN || errno == EINTR))
    return G_SOURCE_CONTINUE;
  if (n <= 0) { /* device removed: the next scan reopens or drops the slot */
    s->watch[src] = 0;
    close_src(s, src);
    return G_SOURCE_REMOVE;
  }
  for (ssize_t i = 0; i < n / (ssize_t)sizeof *evs; i++)
    handle(s, src, &evs[i]);
  return G_SOURCE_CONTINUE;
}

void dsu_nunchuk_input(const char *addr, const struct input_event *ev) {
  int idx = dsu_slot(addr, TRUE);
  if (idx >= 0)
    handle(slots[idx], SRC_ACCEL, ev);
}

static void open_src(Slot *s, const char *hid, int src) {
  const char *name = src_names[s->nunchuk][src];
  g_autofree char *node = name ? gamepad_find_node(hid, name) : NULL;
  if (!node)
    return;
  int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return;
  int clk = CLOCK_MONOTONIC;
  ioctl(fd, EVIOCSCLOCKID, &clk);
  s->fd[src] = fd;
  s->watch[src] = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_input, s);
}

static void stop_server(void) {
  for (int i = 0; i < N_SLOTS; i++)
    slot_free(i);
  if (sock_watch)
    g_source_remove(sock_watch);
  if (sock >= 0)
    close(sock);
  sock_watch = 0;
  sock = -1;
  if (clients)
    g_array_set_size(clients, 0);
}

static gboolean start_server(void) {
  if (sock >= 0)
    return TRUE;
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(DSU_PORT),
                           .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
    if (!bind_failed) /* e.g. another motion server owns the port */
      app_log(LOG_ERR, "Wii motion: can't open UDP port %d: %s", DSU_PORT, g_strerror(errno));
    bind_failed = TRUE;
    if (fd >= 0)
      close(fd);
    return FALSE;
  }
  bind_failed = FALSE;
  sock = fd;
  sock_watch = g_unix_fd_add(fd, G_IO_IN, on_request, NULL);
  app_log(LOG_OK, "Wii motion: serving on 127.0.0.1:%d", DSU_PORT);
  return TRUE;
}

/* slot of a Remote or its Nunchuk, allocated while its first source exists */
static int ensure_slot(const char *addr, const char *hid, gboolean nunchuk) {
  int idx = dsu_slot(addr, nunchuk);
  if (idx < 0) {
    g_autofree char *node = gamepad_find_node(hid, src_names[nunchuk][SRC_ACCEL]);
    for (int k = 0; k < N_SLOTS && idx < 0; k++)
      if (!slots[k])
        idx = k;
    if (!node || idx < 0) /* no Remote (Balance Board), no Nunchuk or all 4 slots taken */
      return -1;
    Slot *s = g_new0(Slot, 1);
    s->idx = idx;
    s->nunchuk = nunchuk;
    s->addr = g_strdup(addr);
    s->fd[SRC_ACCEL] = s->fd[SRC_MP] = -1;
    unsigned int m[6];
    if (sscanf(addr, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6)
      for (int k = 0; k < 6; k++)
        s->mac[k] = m[k];
    if (nunchuk) /* its own MAC for clients that subscribe by MAC: flip the locally administered bit */
      s->mac[0] ^= 0x02;
    slots[idx] = s;
    app_log(LOG_OK, "Wii motion: %s%s on slot %d", nunchuk ? "Nunchuk of " : "", addr, idx);
  }
  Slot *s = slots[idx];
  for (int src = 0; src < N_SRC; src++)
    if (s->fd[src] < 0)
      open_src(s, hid, src);
  if (nunchuk && s->fd[SRC_ACCEL] < 0) { /* unplugged */
    app_log(LOG_INFO, "Wii motion: Nunchuk of %s gone from slot %d", addr, idx);
    slot_free(idx);
    return -1;
  }
  return idx;
}

static gboolean scan(gpointer data) {
  (void)data;
  if (!cfg.wii_dsu || !start_server()) {
    stop_server();
    return G_SOURCE_CONTINUE;
  }
  gboolean live[N_SLOTS] = {FALSE};
  g_autoptr(GPtrArray) devs = bz_devices();
  for (guint i = 0; i < devs->len; i++) {
    BtDevice *d = devs->pdata[i];
    if (!bz_bool(d->dev, "Connected") || !bz_is_wii(d))
      continue;
    g_autofree char *hid = bz_hid_dir(d->address);
    if (!hid)
      continue;
    for (int nunchuk = 0; nunchuk < 2; nunchuk++) {
      int idx = ensure_slot(d->address, hid, nunchuk);
      if (idx >= 0)
        live[idx] = TRUE;
    }
  }
  for (int k = 0; k < N_SLOTS; k++)
    if (slots[k] && !live[k]) {
      app_log(LOG_INFO, "Wii motion: %s%s gone from slot %d", slots[k]->nunchuk ? "Nunchuk of " : "",
              slots[k]->addr, k);
      slot_free(k);
    }
  return G_SOURCE_CONTINUE;
}

int dsu_slot(const char *addr, gboolean nunchuk) {
  for (int k = 0; k < N_SLOTS; k++)
    if (slots[k] && slots[k]->nunchuk == nunchuk && g_str_equal(slots[k]->addr, addr))
      return k;
  return -1;
}

DsuState dsu_state(void) {
  if (!cfg.wii_dsu)
    return DSU_OFF;
  if (bind_failed)
    return DSU_PORT_BUSY;
  if (sock < 0)
    return DSU_STARTING;
  gint64 now = g_get_monotonic_time();
  for (guint i = 0; clients && i < clients->len; i++)
    if (now - g_array_index(clients, Client, i).seen <= CLIENT_TIMEOUT)
      return DSU_READING;
  return DSU_SERVING;
}

void dsu_set_active(gboolean on) {
  if (!clients) {
    clients = g_array_new(FALSE, TRUE, sizeof(Client));
    server_id = g_random_int();
  }
  if (on && !scan_id) {
    scan_id = g_timeout_add_seconds(1, scan, NULL);
  } else if (!on && scan_id) {
    g_source_remove(scan_id);
    scan_id = 0;
    stop_server(); /* free the port for the other instance */
  }
}
