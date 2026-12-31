#include "smart.h"
#include "app.h"
#include "audio.h"
#include "config.h"
#include "gamepad.h"
#include "dsu.h"
#include "switchctl.h"
#include "ui.h"
#include <string.h>

typedef enum { ST_START, ST_WAIT_SEEN, ST_WAIT_NAME, ST_PAIR, ST_TRUST, ST_WAIT_HID, ST_CONNECT } Stage;
typedef enum { OP_FULL, OP_PAIR, OP_CONNECT } OpKind;

typedef struct {
  char *path;           /* survives re-pairing; the address may exist on several adapters */
  char *name;
  OpKind kind;
  Stage st;
  int tries;
  gboolean waited;      /* already waited for the device to show up */
  gboolean repaired;    /* re-pair attempted once */
  gboolean skip_trust;
  gboolean connect_ok;  /* Connect() succeeded in this operation */
  gboolean hid_waited;  /* waited for the kernel to register the input device */
  gboolean name_waited; /* waited for the remote name before pairing */
  int hid_ticks;
  gboolean quiet;       /* automatic operation, less log noise */
  guint timer;
} Op;

typedef struct {
  int attempts;
  gint64 last;
  guint timer;
} Recon;

static GHashTable *ops;       /* device path -> Op */
static GHashTable *recon;     /* device path -> Recon */
static GHashTable *low_batt;  /* addr set, warned once */
static gboolean scan_wanted;
static gboolean started;
static gboolean start_scan;
static gboolean paused;

static void step(Op *op);

static char *addr_name(const char *addr) {
  BtDevice *d = bz_find(addr);
  return d ? bz_label(d) : g_strdup(addr);
}

static void op_free(Op *op) {
  if (op->timer)
    g_source_remove(op->timer);
  g_free(op->path);
  g_free(op->name);
  g_free(op);
}

static void recon_free(Recon *r) {
  if (r->timer)
    g_source_remove(r->timer);
  g_free(r);
}

void smart_init(void) {
  ops = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)op_free);
  recon = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)recon_free);
  low_batt = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  gamepad_set_active(!paused);
  dsu_set_active(!paused);
  switchctl_set_active(!paused);
}

static void simple_done(const char *addr, GError *e, gpointer what) {
  if (!e)
    return;
  g_autofree char *name = addr_name(addr);
  app_log(LOG_ERR, "%s %s failed: %s", (const char *)what, name, bz_err_msg(e));
}

/* ---------- scanning ---------- */

static gboolean discovering(void) { return bz_discovering(); }

static void pause_scan(void) {
  if (cfg.pause_scan && discovering())
    bz_discovery(FALSE, cfg.transport);
}

static void restore_scan(void) {
  if (g_hash_table_size(ops) == 0 && discovering() != scan_wanted)
    bz_discovery(scan_wanted, cfg.transport);
}

void smart_set_scan(gboolean on) {
  scan_wanted = on;
  bz_discovery(on, cfg.transport);
  app_log(LOG_INFO, on ? "Scanning for devices…" : "Scanning stopped");
}

void smart_toggle_scan(void) {
  smart_set_scan(!discovering());
}

/* ---------- adapter power ---------- */

static int rfkill_state(void) { /* 0 free, 1 soft blocked, 2 hard blocked */
  int state = 0;
  g_autoptr(GDir) dir = g_dir_open("/sys/class/rfkill", 0, NULL);
  const char *e;
  while (dir && (e = g_dir_read_name(dir))) {
    g_autofree char *type = NULL, *soft = NULL, *hard = NULL;
    g_autofree char *tp = g_build_filename("/sys/class/rfkill", e, "type", NULL);
    g_autofree char *sp = g_build_filename("/sys/class/rfkill", e, "soft", NULL);
    g_autofree char *hp = g_build_filename("/sys/class/rfkill", e, "hard", NULL);
    if (!g_file_get_contents(tp, &type, NULL, NULL) || !g_str_has_prefix(type, "bluetooth"))
      continue;
    if (g_file_get_contents(hp, &hard, NULL, NULL) && hard[0] == '1')
      state = 2;
    else if (g_file_get_contents(sp, &soft, NULL, NULL) && soft[0] == '1' && state < 1)
      state = 1;
  }
  return state;
}

static void power_done(const char *addr, GError *e, gpointer ud) {
  (void)addr; (void)ud;
  if (e)
    app_log(LOG_ERR, "Powering adapter failed: %s", bz_err_msg(e));
}

void smart_power(gboolean on) {
  BtAdapter *a = bz_adapter();
  if (!a)
    return;
  if (on) {
    int rf = rfkill_state();
    if (rf == 2) {
      app_log(LOG_ERR, "Bluetooth is hard-blocked (hardware switch / BIOS)");
      return;
    }
    if (rf == 1) {
      app_log(LOG_WARN, "Bluetooth is rfkill soft-blocked, unblocking…");
      const char *argv[] = {"rfkill", "unblock", "bluetooth", NULL};
      g_autoptr(GError) err = NULL;
      int status;
      if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                        G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL, &status, &err) ||
          !g_spawn_check_wait_status(status, &err))
        app_log(LOG_ERR, "rfkill unblock failed: %s", err->message);
    }
  }
  bz_set(a->path, BZ_ADAPTER, "Powered", g_variant_new_boolean(on), NULL, power_done, NULL);
}

/* ---------- auto reconnect ---------- */

void smart_set_paused(gboolean p) {
  paused = p;
  gamepad_set_active(!p);
  dsu_set_active(!p);
  switchctl_set_active(!p);
}

/* the same device on another adapter is connected, busy or was disconnected by the user */
static gboolean used_elsewhere(BtDevice *d) {
  g_autoptr(GPtrArray) list = bz_devices();
  for (guint i = 0; i < list->len; i++) {
    BtDevice *o = list->pdata[i];
    if (o != d && g_str_equal(o->address, d->address) &&
        (bz_bool(o->dev, "Connected") || o->user_disconnect || g_hash_table_contains(ops, o->path)))
      return TRUE;
  }
  return FALSE;
}

static gboolean can_auto(BtDevice *d) {
  return !paused && cfg.auto_reconnect && config_is_fav(d->address) && !d->user_disconnect &&
         bz_bool(d->dev, "Paired") && !bz_bool(d->dev, "Connected") && !bz_bool(d->dev, "Blocked") &&
         !g_hash_table_contains(ops, d->path) && !used_elsewhere(d);
}

static Recon *recon_get(const char *addr) {
  Recon *r = g_hash_table_lookup(recon, addr);
  if (!r) {
    r = g_new0(Recon, 1);
    g_hash_table_insert(recon, g_strdup(addr), r);
  }
  return r;
}

static void recon_reset(const char *addr) {
  g_hash_table_remove(recon, addr);
}

static void auto_connect(BtDevice *d);

static gboolean recon_fire(gpointer data) {
  const char *addr = data;
  Recon *r = g_hash_table_lookup(recon, addr);
  if (r)
    r->timer = 0;
  BtDevice *d = bz_find(addr);
  if (d && can_auto(d))
    auto_connect(d);
  return G_SOURCE_REMOVE;
}

static void recon_schedule(const char *addr, guint seconds) {
  Recon *r = recon_get(addr);
  if (r->timer)
    g_source_remove(r->timer);
  r->timer = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, seconds, recon_fire, g_strdup(addr), g_free);
}

static void recon_next(const char *addr) {
  Recon *r = recon_get(addr);
  if (++r->attempts > 5) {
    g_autofree char *name = addr_name(addr);
    app_log(LOG_INFO, "%s: auto-reconnect paused until the device is seen again", name);
    return;
  }
  recon_schedule(addr, 5u << r->attempts); /* 10, 20, 40, 80, 160 s */
}

static void reconnect_favorites(void) {
  g_autoptr(GPtrArray) list = bz_devices();
  guint delay = 1;
  for (guint i = 0; i < list->len; i++) {
    BtDevice *d = list->pdata[i];
    if (can_auto(d))
      recon_schedule(d->path, delay++);
  }
}

/* ---------- audio ---------- */

gboolean smart_is_audio(BtDevice *d) {
  g_autofree char *icon = bz_str(d->dev, "Icon");
  return bz_has_uuid(d, "110b") || bz_has_uuid(d, "111e") || bz_has_uuid(d, "1108") ||
         (icon && g_str_has_prefix(icon, "audio"));
}

typedef struct {
  char *path;
  int tries;
  gboolean profile_done;
} AudioJob;

static void audio_job_free(AudioJob *j) {
  g_free(j->path);
  g_free(j);
}

static gboolean audio_tick(gpointer data) {
  AudioJob *j = data;
  BtDevice *d = bz_find(j->path);
  if (!d || !bz_bool(d->dev, "Connected"))
    return G_SOURCE_REMOVE;

  AudioInfo *info = audio_query(d->address);
  gboolean again = FALSE;
  g_autofree char *name = bz_label(d);

  if (!info->card) {
    again = ++j->tries < 15;
  } else if (cfg.prefer_a2dp && !j->profile_done) {
    j->profile_done = TRUE;
    const AudioProfile *p = audio_find_profile(info, "a2dp");
    if (p && !(info->active && g_str_has_prefix(info->active, "a2dp"))) {
      g_autoptr(GError) err = NULL;
      if (audio_set_profile(d->address, p->name, &err))
        app_log(LOG_OK, "%s: switched to %s", name, p->desc);
      else
        app_log(LOG_WARN, "%s: profile switch failed: %s", name, err->message);
    }
    again = TRUE; /* sink gets recreated after a profile change */
  } else if (!info->sink) {
    again = ++j->tries < 15;
  } else if (cfg.auto_audio && !info->is_default) {
    g_autoptr(GError) err = NULL;
    if (audio_make_default(d->address, &err))
      app_log(LOG_OK, "Audio output → %s (%s)", name, audio_profile_desc(info, info->active));
    else
      app_log(LOG_WARN, "%s: could not set as output: %s", name, err->message);
  }
  audio_info_free(info);
  app_dirty();
  return again ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void audio_setup(const char *path) {
  if (!cfg.auto_audio && !cfg.prefer_a2dp)
    return;
  AudioJob *j = g_new0(AudioJob, 1);
  j->path = g_strdup(path);
  g_timeout_add_full(G_PRIORITY_DEFAULT, 700, audio_tick, j, (GDestroyNotify)audio_job_free);
}

/* ---------- operations ---------- */

static Op *op_new(BtDevice *d, OpKind kind, gboolean quiet) {
  Op *op = g_new0(Op, 1);
  op->path = g_strdup(d->path);
  op->name = bz_label(d);
  op->kind = kind;
  op->quiet = quiet;
  g_hash_table_insert(ops, op->path, op);
  return op;
}

static void op_finish(Op *op, gboolean ok, const char *msg) {
  BtDevice *d = bz_find(op->path);
  if (d)
    bz_set_busy(d, NULL);
  if (msg)
    app_log(ok ? LOG_OK : op->quiet ? LOG_INFO : LOG_ERR, "%s: %s", op->name, msg);
  g_autofree char *addr = g_strdup(op->path);
  gboolean quiet = op->quiet;
  g_hash_table_remove(ops, addr);
  if (ok)
    recon_reset(addr);
  else if (quiet)
    recon_next(addr);
  restore_scan();
}

static gboolean op_timer(gpointer data) {
  Op *op = data;
  op->timer = 0;
  step(op);
  return G_SOURCE_REMOVE;
}

static void op_later(Op *op, guint ms) {
  if (op->timer)
    g_source_remove(op->timer);
  op->timer = g_timeout_add(ms, op_timer, op);
}

static gboolean wait_timeout(gpointer data) {
  Op *op = data;
  op->timer = 0;
  if (!bz_find(op->path)) {
    op_finish(op, FALSE, "device not found — put it in pairing mode and try again");
    return G_SOURCE_REMOVE;
  }
  op->st = ST_START;
  step(op);
  return G_SOURCE_REMOVE;
}

static void wait_for_device(Op *op, guint seconds) {
  op->st = ST_WAIT_SEEN;
  op->waited = TRUE;
  if (!discovering())
    bz_discovery(TRUE, cfg.transport);
  if (op->timer)
    g_source_remove(op->timer);
  op->timer = g_timeout_add_seconds(seconds, wait_timeout, op);
}

static gboolean seen_recently(BtDevice *d) {
  g_autoptr(GVariant) rssi = bz_prop(d->dev, "RSSI");
  return rssi || (d->last_seen && g_get_monotonic_time() - d->last_seen < 15 * G_USEC_PER_SEC);
}

static void removed_done(const char *addr, GError *e, gpointer ud) {
  (void)ud;
  Op *op = g_hash_table_lookup(ops, addr);
  if (!op)
    return;
  if (e) {
    g_autofree char *m = g_strdup_printf("remove failed: %s", bz_err_msg(e));
    op_finish(op, FALSE, m);
    return;
  }
  app_log(LOG_INFO, "%s: removed, waiting for it to reappear (pairing mode!)…", op->name);
  wait_for_device(op, 30);
}

static void do_repair(Op *op, const char *why) {
  BtDevice *d = bz_find(op->path);
  if (!d) {
    op_finish(op, FALSE, "device vanished");
    return;
  }
  op->repaired = TRUE;
  op->waited = TRUE;
  op->tries = 0;
  if (op->kind == OP_CONNECT)
    op->kind = OP_FULL;
  app_log(LOG_WARN, "%s: %s — removing and re-pairing", op->name, why);
  bz_set_busy(d, "Re-pairing");
  bz_remove(d, removed_done, NULL);
}

static void pair_done(const char *addr, GError *e, gpointer ud) {
  (void)ud;
  Op *op = g_hash_table_lookup(ops, addr);
  if (!op)
    return;
  if (!e || bz_err_is(e, "AlreadyExists")) {
    app_log(LOG_OK, "%s: paired", op->name);
    op->tries = 0;
    step(op);
    return;
  }
  if (bz_err_is(e, "InProgress") && op->tries++ < 3) {
    op_later(op, 2000);
    return;
  }
  BtDevice *d = bz_find(addr);
  if (d && bz_is_wii(d)) { /* discoverable only ~20 s: a re-pair round can't catch it */
    g_autofree char *m = g_strdup_printf("pairing failed: %s — press the red SYNC button "
                                         "(not 1+2) and pair again while the LEDs blink", bz_err_msg(e));
    op_finish(op, FALSE, m);
    return;
  }
  if ((bz_err_is(e, "AuthenticationFailed") || bz_err_is(e, "ConnectionAttemptFailed")) &&
      cfg.auto_repair && !op->repaired) {
    do_repair(op, bz_err_msg(e));
    return;
  }
  const char *hint = "";
  if (bz_err_is(e, "AuthenticationTimeout") || bz_err_is(e, "ConnectionAttemptFailed") ||
      g_error_matches(e, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
    hint = " — is the device in pairing mode?";
  else if (bz_err_is(e, "AuthenticationCanceled") || bz_err_is(e, "AuthenticationRejected"))
    hint = " — rejected or cancelled";
  g_autofree char *m = g_strdup_printf("pairing failed: %s%s", bz_err_msg(e), hint);
  op_finish(op, FALSE, m);
}

static void trust_done(const char *addr, GError *e, gpointer ud) {
  (void)ud;
  Op *op = g_hash_table_lookup(ops, addr);
  if (!op)
    return;
  if (e) {
    app_log(LOG_WARN, "%s: trust failed: %s", op->name, bz_err_msg(e));
    op->skip_trust = TRUE;
  } else {
    app_log(LOG_OK, "%s: trusted", op->name);
  }
  step(op);
}

static gboolean is_input(BtDevice *d) {
  g_autofree char *icon = bz_str(d->dev, "Icon");
  return bz_has_uuid(d, "1124") || bz_has_uuid(d, "1812") || (icon && g_str_has_prefix(icon, "input-"));
}

/* BlueZ "Connected" only means the radio link is up. An input device really
 * works once the kernel has registered it as a Bluetooth HID device. */
static gboolean hid_ready(const char *addr) {
  g_autofree char *dir = bz_hid_dir(addr);
  return dir != NULL;
}

static gboolean hid_poll(gpointer data) {
  Op *op = data;
  BtDevice *d = bz_find(op->path);
  if (d && hid_ready(d->address)) {
    op->timer = 0;
    op_finish(op, TRUE, "connected · input ready");
    return G_SOURCE_REMOVE;
  }
  if (++op->hid_ticks < 40) /* 40 × 500 ms */
    return G_SOURCE_CONTINUE;
  op->timer = 0;
  step(op);
  return G_SOURCE_REMOVE;
}

static void connect_done(const char *addr, GError *e, gpointer ud) {
  (void)ud;
  Op *op = g_hash_table_lookup(ops, addr);
  if (!op)
    return;
  if (!e || bz_err_is(e, "AlreadyConnected")) {
    BtDevice *d = bz_find(addr);
    op->tries = 0;
    op->connect_ok = TRUE;
    if (d && is_input(d))
      step(op); /* wait for the input channel */
    else
      op_finish(op, TRUE, "connected");
    return;
  }
  if (bz_err_is(e, "InProgress") && op->tries++ < 4) {
    op_later(op, 2000);
    return;
  }
  const char *m = bz_err_msg(e);
  gboolean auth = bz_err_is(e, "AuthenticationFailed") || strstr(m, "key-missing") || strstr(m, "uthentication");
  if (auth && cfg.auto_repair && !op->repaired) {
    do_repair(op, m);
    return;
  }
  if (op->tries < 2) {
    op->tries++;
    if (!op->quiet)
      app_log(LOG_WARN, "%s: connect failed (%s), retry %d/2", op->name, m, op->tries);
    op_later(op, 2000 * op->tries);
    return;
  }
  const char *hint = "";
  if (strstr(m, "Host is down") || strstr(m, "page-timeout") || strstr(m, "Page Timeout"))
    hint = " — device off or out of range?";
  else if (strstr(m, "profile-unavailable"))
    hint = " — no usable profile (connected to another host?)";
  g_autofree char *msg = g_strdup_printf("connect failed: %s%s", m, hint);
  op_finish(op, FALSE, msg);
}

static void step(Op *op) {
  BtDevice *d = bz_find(op->path);
  BtAdapter *a = d ? bz_dev_adapter(d) : bz_adapter();
  if (!a) {
    op_finish(op, FALSE, "no Bluetooth adapter");
    return;
  }
  if (!bz_bool(a->proxy, "Powered")) {
    if (a != bz_adapter()) {
      g_autofree char *base = g_path_get_basename(a->path);
      g_autofree char *msg = g_strdup_printf("adapter %s is powered off", base);
      op_finish(op, FALSE, msg);
      return;
    }
    if (op->tries++ >= 3) {
      op_finish(op, FALSE, "adapter won't power on");
      return;
    }
    if (d)
      bz_set_busy(d, "Powering on");
    smart_power(TRUE);
    op_later(op, 1500);
    return;
  }
  if (!d) {
    if (op->st != ST_WAIT_SEEN)
      op_finish(op, FALSE, "device vanished");
    return;
  }

  gboolean paired = bz_bool(d->dev, "Paired");
  if (!paired && op->kind != OP_CONNECT) {
    if (!op->waited && !seen_recently(d)) {
      bz_set_busy(d, "Searching");
      if (bz_is_wii(d))
        app_log(LOG_INFO, "%s: press the red SYNC button under the battery cover, scanning…", op->name);
      else
        app_log(LOG_INFO, "%s: not in range yet, scanning…", op->name);
      wait_for_device(op, 20);
      return;
    }
    /* Legacy-PIN devices like the Wii Remote get their PIN from a BlueZ
     * plugin that matches the remote name: resolve it before pairing. */
    if (!bz_has_name(d) && bz_bool(d->dev, "LegacyPairing") && !op->name_waited) {
      op->name_waited = TRUE;
      op->st = ST_WAIT_NAME;
      bz_set_busy(d, "Resolving name");
      if (!discovering())
        bz_discovery(TRUE, cfg.transport);
      op_later(op, 6000);
      return;
    }
    pause_scan();
    op->st = ST_PAIR;
    bz_set_busy(d, "Pairing");
    app_log(LOG_INFO, "%s: pairing…", op->name);
    bz_dev_call(d, "Pair", NULL, 90000, pair_done, NULL);
    return;
  }
  if (paired && cfg.auto_trust && !op->skip_trust && !bz_bool(d->dev, "Trusted")) {
    op->st = ST_TRUST;
    bz_set_busy(d, "Trusting");
    bz_set(d->path, BZ_DEVICE, "Trusted", g_variant_new_boolean(TRUE), d->path, trust_done, NULL);
    return;
  }
  if (op->kind == OP_PAIR) {
    op_finish(op, TRUE, NULL);
    return;
  }
  gboolean connected = bz_bool(d->dev, "Connected");
  gboolean input = is_input(d);
  if (input && hid_ready(d->address)) {
    op_finish(op, TRUE, "connected · input ready");
    return;
  }
  /* "Connected" only means the radio link is up; for input devices wait
   * until the kernel has registered them after our Connect succeeded. */
  if (input && op->connect_ok) {
    if (!op->hid_waited) {
      op->hid_waited = TRUE;
      op->st = ST_WAIT_HID;
      op->hid_ticks = 0;
      bz_set_busy(d, "Waiting for input");
      app_log(LOG_INFO, "%s: waiting up to 20 s for the input channel…", op->name);
      if (op->timer)
        g_source_remove(op->timer);
      op->timer = g_timeout_add(500, hid_poll, op);
      return;
    }
    op_finish(op, FALSE, "input channel never opened — re-pair (R) with the device in pairing mode");
    return;
  }
  /* Connect right away, even if the link is already up: after pairing the
   * kernel drops the idle link within ~2 s, and devices like the DualShock 4
   * only keep the new key once the host has opened their HID channels. */
  if (!connected || input) {
    pause_scan();
    op->st = ST_CONNECT;
    bz_set_busy(d, "Connecting");
    if (!op->quiet)
      app_log(LOG_INFO, "%s: connecting…", op->name);
    bz_dev_call(d, "Connect", NULL, 30000, connect_done, NULL);
    return;
  }
  op_finish(op, TRUE, "connected");
}

static void start(BtDevice *d, OpKind kind) {
  if (g_hash_table_contains(ops, d->path)) {
    g_autofree char *name = bz_label(d);
    app_log(LOG_WARN, "%s is busy (%s)", name, d->busy ? d->busy : "…");
    return;
  }
  d->user_disconnect = FALSE;
  recon_reset(d->path);
  step(op_new(d, kind, FALSE));
}

static void auto_connect(BtDevice *d) {
  Recon *r = recon_get(d->path);
  r->last = g_get_monotonic_time();
  g_autofree char *name = bz_label(d);
  app_log(LOG_INFO, "Auto-reconnecting %s…", name);
  step(op_new(d, OP_CONNECT, TRUE));
}

void smart_connect(BtDevice *d) { start(d, OP_FULL); }
void smart_connect_only(BtDevice *d) { start(d, OP_CONNECT); }
void smart_pair(BtDevice *d) { start(d, OP_PAIR); }

void smart_repair(BtDevice *d) {
  if (g_hash_table_contains(ops, d->path)) {
    app_log(LOG_WARN, "Device is busy");
    return;
  }
  d->user_disconnect = FALSE;
  recon_reset(d->path);
  do_repair(op_new(d, OP_FULL, FALSE), "re-pair requested");
}

void smart_disconnect(BtDevice *d) {
  g_autofree char *name = bz_label(d);
  d->user_disconnect = TRUE;
  recon_reset(d->path);
  app_log(LOG_INFO, "Disconnecting %s…", name);
  bz_dev_call(d, "Disconnect", NULL, 10000, simple_done, "Disconnect");
}

void smart_remove(BtDevice *d) {
  g_autofree char *name = bz_label(d);
  d->user_disconnect = TRUE;
  recon_reset(d->path);
  app_log(LOG_INFO, "Removing %s…", name);
  bz_remove(d, simple_done, "Remove");
}

void smart_toggle_trust(BtDevice *d) {
  bz_set(d->path, BZ_DEVICE, "Trusted", g_variant_new_boolean(!bz_bool(d->dev, "Trusted")),
         d->path, simple_done, "Trust toggle for");
}

void smart_toggle_block(BtDevice *d) {
  bz_set(d->path, BZ_DEVICE, "Blocked", g_variant_new_boolean(!bz_bool(d->dev, "Blocked")),
         d->path, simple_done, "Block toggle for");
}

gboolean smart_is_busy(const char *path) {
  return g_hash_table_contains(ops, path);
}

gboolean smart_is_pairing(const char *path) {
  Op *op = g_hash_table_lookup(ops, path);
  return op && op->st == ST_PAIR;
}

/* ---------- startup & events ---------- */

void smart_startup(gboolean scan) {
  started = TRUE;
  start_scan = scan;
  BtAdapter *a = bz_adapter();
  if (!a) {
    app_log(LOG_ERR, "No Bluetooth adapter found — dongle plugged in, bluetooth.service running?");
    return;
  }
  scan_wanted = scan;
  if (!bz_bool(a->proxy, "Powered")) {
    if (cfg.auto_power) {
      app_log(LOG_INFO, "Adapter is off, powering on…");
      smart_power(TRUE);
    } else {
      app_log(LOG_WARN, "Adapter is powered off (press a → power)");
    }
    return; /* scan + reconnect run on the Powered event */
  }
  if (scan_wanted)
    smart_set_scan(TRUE);
  reconnect_favorites();
}

static void on_adapter_event(const char *prop, GVariant *val) {
  if (g_str_equal(prop, "+added")) {
    if (started && bz_adapters()->len == 1)
      smart_startup(start_scan);
    return;
  }
  if (paused)
    return;
  if (!val || !g_str_equal(prop, "Powered"))
    return;
  if (g_variant_get_boolean(val)) {
    app_log(LOG_OK, "Adapter powered on");
    if (scan_wanted)
      bz_discovery(TRUE, cfg.transport);
    reconnect_favorites();
  } else {
    app_log(LOG_WARN, "Adapter powered off");
  }
}

void smart_event(BtDevice *d, const char *prop, GVariant *val) {
  if (!d) {
    on_adapter_event(prop, val);
    return;
  }
  Op *op = g_hash_table_lookup(ops, d->path);
  gboolean added = g_str_equal(prop, "+added");
  gboolean rssi = g_str_equal(prop, "RSSI") && val;

  if (op && op->st == ST_WAIT_NAME && g_str_equal(prop, "Name") && val) {
    op->st = ST_START;
    op_later(op, 200);
    return;
  }
  if ((added || rssi) && op && op->st == ST_WAIT_SEEN) {
    op->st = ST_START;
    op_later(op, 400); /* let properties settle */
    return;
  }
  if (paused)
    return;
  if (rssi && !op && can_auto(d)) {
    Recon *r = recon_get(d->path);
    if (!r->timer && g_get_monotonic_time() - r->last > 30 * G_USEC_PER_SEC) {
      r->attempts = 0; /* seen again: fresh backoff */
      auto_connect(d);
    }
    return;
  }
  if (!val)
    return;

  g_autofree char *name = bz_label(d);
  if (g_str_equal(prop, "Paired")) {
    if (g_variant_get_boolean(val)) {
      ui_close_tag("agent");
      if (!op) {
        app_log(LOG_OK, "%s paired", name);
        if (cfg.auto_trust && !bz_bool(d->dev, "Trusted")) {
          app_log(LOG_INFO, "%s: auto-trusting", name);
          bz_set(d->path, BZ_DEVICE, "Trusted", g_variant_new_boolean(TRUE), d->path, simple_done, "Trust");
        }
      }
    } else {
      app_log(LOG_INFO, "%s unpaired", name);
    }
  } else if (g_str_equal(prop, "Connected")) {
    audio_invalidate(d->address);
    if (g_variant_get_boolean(val)) {
      if (op)
        app_log(LOG_INFO, "%s: link up", name);
      else
        app_log(LOG_OK, "%s connected", name);
      d->user_disconnect = FALSE;
      recon_reset(d->path);
      if (smart_is_audio(d))
        audio_setup(d->path);
    } else {
      app_log(d->user_disconnect ? LOG_INFO : LOG_WARN, "%s disconnected", name);
      if (can_auto(d)) {
        app_log(LOG_INFO, "%s: link lost, auto-reconnect in 3 s", name);
        recon_schedule(d->path, 3);
      }
    }
  } else if (g_str_equal(prop, "Blocked")) {
    app_log(LOG_INFO, "%s %s", name, g_variant_get_boolean(val) ? "blocked" : "unblocked");
  } else if (g_str_equal(prop, "Trusted") && !op) {
    app_log(LOG_INFO, "%s %s", name, g_variant_get_boolean(val) ? "trusted" : "untrusted");
  } else if (g_str_equal(prop, "Percentage") && g_variant_is_of_type(val, G_VARIANT_TYPE_BYTE)) {
    guint8 pct = g_variant_get_byte(val);
    if (pct <= 15 && !g_hash_table_contains(low_batt, d->address)) {
      g_hash_table_add(low_batt, g_strdup(d->address));
      app_log(LOG_WARN, "%s: battery low (%u%%)", name, pct);
    } else if (pct > 20) {
      g_hash_table_remove(low_batt, d->address);
    }
  }
}
