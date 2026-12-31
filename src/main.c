#include "agent.h"
#include "app.h"
#include "audio.h"
#include "bluez.h"
#include "config.h"
#include "dsu.h"
#include "identify.h"
#include "info.h"
#include "smart.h"
#include "tray.h"
#include "ui.h"
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <unistd.h>

#define MAX_LOG 300

static GMainLoop *loop;
static GQueue logs = G_QUEUE_INIT;
static gboolean dirty = TRUE;
static FILE *log_file;

/* events.log next to other user state; rotated once it exceeds 1 MiB */
static const char *log_tag = "";

void log_open(const char *mode) {
  if (g_str_equal(mode, "tray"))
    log_tag = "tray: ";
  g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "bluetooth-manager", NULL);
  g_autofree char *path = g_build_filename(dir, "events.log", NULL);
  g_autofree char *old = g_strconcat(path, ".1", NULL);
  GStatBuf st;
  if (g_mkdir_with_parents(dir, 0700) != 0)
    return;
  if (g_stat(path, &st) == 0 && st.st_size > (1 << 20))
    g_rename(path, old);
  log_file = g_fopen(path, "a");
  if (log_file) {
    setvbuf(log_file, NULL, _IOLBF, 0);
    fprintf(log_file, "---- session start (pid %d, %s) ----\n", (int)getpid(), mode);
  }
}

/* ---------- app services ---------- */

void app_log(LogLevel level, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  LogEntry *e = g_new0(LogEntry, 1);
  e->time = g_get_real_time();
  e->level = level;
  e->msg = g_strdup_vprintf(fmt, ap);
  va_end(ap);
  if (log_file) {
    static const char *names[] = {"INFO", "OK", "WARN", "ERROR"};
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(e->time / G_USEC_PER_SEC);
    g_autofree char *ts = g_date_time_format(t, "%F %T");
    fprintf(log_file, "%s %-5s %s%s\n", ts, names[level], log_tag, e->msg);
  }
  g_queue_push_tail(&logs, e);
  while (logs.length > MAX_LOG) {
    LogEntry *old = g_queue_pop_head(&logs);
    g_free(old->msg);
    g_free(old);
  }
  dirty = TRUE;
}

GQueue *app_logs(void) { return &logs; }
void app_dirty(void) { dirty = TRUE; }
void app_quit(void) { g_main_loop_quit(app_main_loop()); }

GMainLoop *app_main_loop(void) {
  if (!loop)
    loop = g_main_loop_new(NULL, FALSE);
  return loop;
}

static BtDevice *dev_by_path(const char *path) {
  g_autoptr(GPtrArray) all = bz_devices();
  for (guint i = 0; path && i < all->len; i++)
    if (g_str_equal(((BtDevice *)all->pdata[i])->path, path))
      return all->pdata[i];
  return NULL;
}

/* ---------- generic action menu context ---------- */

typedef struct {
  char *addr;      /* device path or address, see bz_find() */
  GArray *acts;    /* int action ids, parallel to the menu items */
  GPtrArray *args; /* optional string per item (profile name, uuid, ...) */
} MenuCtx;

static MenuCtx *ctx_new(const char *addr) {
  MenuCtx *c = g_new0(MenuCtx, 1);
  c->addr = g_strdup(addr);
  c->acts = g_array_new(FALSE, FALSE, sizeof(int));
  c->args = g_ptr_array_new_with_free_func(g_free);
  return c;
}

static void ctx_free(MenuCtx *c) {
  g_free(c->addr);
  g_array_unref(c->acts);
  g_ptr_array_unref(c->args);
  g_free(c);
}

static void ctx_add(MenuCtx *c, GPtrArray *labels, int act, const char *arg, const char *fmt, ...) G_GNUC_PRINTF(5, 6);
static void ctx_add(MenuCtx *c, GPtrArray *labels, int act, const char *arg, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  g_ptr_array_add(labels, g_strdup_vprintf(fmt, ap));
  va_end(ap);
  g_array_append_val(c->acts, act);
  g_ptr_array_add(c->args, g_strdup(arg));
}

static void ctx_show(MenuCtx *c, GPtrArray *labels, const char *title, const char *text, int sel, MenuCb cb) {
  g_ptr_array_add(labels, NULL);
  ui_menu(title, text, (char **)labels->pdata, sel, NULL, cb, c, (GDestroyNotify)ctx_free);
  g_ptr_array_unref(labels);
}

/* ---------- device menus ---------- */

enum { A_SMART, A_CONNECT, A_DISCONNECT, A_PAIR, A_TRUST, A_BLOCK, A_FAV, A_RENAME,
       A_PROFILE, A_OUTPUT, A_WIIPAD, A_WIIMOTION, A_SERVICE, A_REPAIR, A_IDENTIFY, A_REMOVE };

static void confirm_remove(BtDevice *d);
static void rename_device(BtDevice *d);
static void profile_menu(BtDevice *d);
static void service_menu(BtDevice *d);

static void toggle_fav(BtDevice *d) {
  config_toggle_fav(d->address);
  g_autofree char *name = bz_label(d);
  gboolean fav = config_is_fav(d->address);
  app_log(LOG_INFO, "%s %s favorites%s", name, fav ? "added to" : "removed from",
          fav ? " (auto-reconnect enabled)" : "");
}

static void toggle_wii_pad(void) {
  cfg.wii_gamepad = !cfg.wii_gamepad;
  config_save();
  app_log(LOG_INFO, cfg.wii_gamepad ? "Wii virtual pad on: Remote + Nunchuk merged for games"
                                    : "Wii virtual pad off: Dolphin can use it as \"Real Wii Remote\"");
}

static void toggle_wii_motion(void) {
  cfg.wii_dsu = !cfg.wii_dsu;
  config_save();
  app_log(LOG_INFO, cfg.wii_dsu ? "Wii motion on: emulators can read it from UDP 127.0.0.1:%d"
                                : "Wii motion off", DSU_PORT);
}

static void use_as_output(BtDevice *d) {
  g_autoptr(GError) err = NULL;
  g_autofree char *name = bz_label(d);
  if (audio_make_default(d->address, &err))
    app_log(LOG_OK, "Audio output → %s", name);
  else
    app_log(LOG_ERR, "%s: %s", name, err->message);
}

static void toggle_profile(BtDevice *d) {
  g_autoptr(GError) err = NULL;
  g_autofree char *name = bz_label(d);
  g_autofree char *p = audio_toggle_profile(d->address, &err);
  if (p)
    app_log(LOG_OK, "%s: profile → %s", name, p);
  else
    app_log(LOG_ERR, "%s: %s", name, err->message);
}

static void device_menu_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  BtDevice *d = bz_find(c->addr);
  if (idx < 0 || !d)
    return;
  switch (g_array_index(c->acts, int, idx)) {
  case A_SMART: smart_connect(d); break;
  case A_CONNECT: smart_connect_only(d); break;
  case A_DISCONNECT: smart_disconnect(d); break;
  case A_PAIR: smart_pair(d); break;
  case A_TRUST: smart_toggle_trust(d); break;
  case A_BLOCK: smart_toggle_block(d); break;
  case A_FAV: toggle_fav(d); break;
  case A_RENAME: rename_device(d); break;
  case A_PROFILE: profile_menu(d); break;
  case A_OUTPUT: use_as_output(d); break;
  case A_WIIPAD: toggle_wii_pad(); break;
  case A_WIIMOTION: toggle_wii_motion(); break;
  case A_SERVICE: service_menu(d); break;
  case A_REPAIR: smart_repair(d); break;
  case A_IDENTIFY: identify_device(d); break;
  case A_REMOVE: confirm_remove(d); break;
  }
}

static void device_menu(BtDevice *d) {
  gboolean conn = bz_bool(d->dev, "Connected"), paired = bz_bool(d->dev, "Paired");
  MenuCtx *c = ctx_new(d->path);
  GPtrArray *l = g_ptr_array_new();
  if (!conn) {
    ctx_add(c, l, A_SMART, NULL, "Smart connect  (pair → trust → connect)");
    ctx_add(c, l, A_CONNECT, NULL, "Connect only");
  } else {
    ctx_add(c, l, A_DISCONNECT, NULL, "Disconnect");
  }
  if (!paired)
    ctx_add(c, l, A_PAIR, NULL, "Pair (+ trust)");
  ctx_add(c, l, A_TRUST, NULL, bz_bool(d->dev, "Trusted") ? "Untrust" : "Trust");
  ctx_add(c, l, A_BLOCK, NULL, bz_bool(d->dev, "Blocked") ? "Unblock" : "Block");
  ctx_add(c, l, A_FAV, NULL, config_is_fav(d->address) ? "Remove from favorites"
                                                        : "Add to favorites  (auto-reconnect)");
  ctx_add(c, l, A_RENAME, NULL, "Rename…");
  ctx_add(c, l, A_IDENTIFY, NULL, "Identify…  (searches its model on Wikipedia)");
  if (conn && smart_is_audio(d)) {
    ctx_add(c, l, A_PROFILE, NULL, "Audio profile…");
    ctx_add(c, l, A_OUTPUT, NULL, "Use as audio output");
  }
  if (bz_is_wii(d))
    ctx_add(c, l, A_WIIPAD, NULL, cfg.wii_gamepad ? "Turn virtual pad off  (for Dolphin)" : "Turn virtual pad on");
  if (bz_is_wii(d))
    ctx_add(c, l, A_WIIMOTION, NULL, cfg.wii_dsu ? "Turn motion server off" : "Turn motion server on  (for emulators)");
  g_auto(GStrv) uuids = bz_strv(d->dev, "UUIDs");
  if (paired && uuids && *uuids)
    ctx_add(c, l, A_SERVICE, NULL, "Connect single profile…");
  if (paired)
    ctx_add(c, l, A_REPAIR, NULL, "Re-pair  (fix broken pairing)");
  ctx_add(c, l, A_REMOVE, NULL, "Remove device");
  g_autofree char *name = bz_label(d);
  ctx_show(c, l, name, NULL, 0, device_menu_cb);
}

static void remove_cb(int idx, gpointer ud) {
  BtDevice *d = bz_find(ud);
  if (idx == 0 && d)
    smart_remove(d);
}

static void confirm_remove(BtDevice *d) {
  g_autofree char *name = bz_label(d);
  g_autofree char *text = g_strdup_printf("%s will be unpaired and forgotten.", name);
  char *items[] = {"Remove", "Cancel", NULL};
  ui_menu("Remove device?", text, items, 1, NULL, remove_cb, g_strdup(d->path), g_free);
}

static void rename_cb(const char *text, gpointer ud) {
  BtDevice *d = bz_find(ud);
  if (!text || !d)
    return;
  bz_set(d->path, BZ_DEVICE, "Alias", g_variant_new_string(g_strstrip((char *)text)), d->address, NULL, NULL);
}

static void rename_device(BtDevice *d) {
  g_autofree char *alias = bz_name(d);
  ui_prompt("Rename device", "New name (empty = reset to the device's own name):", alias, FALSE, NULL,
            rename_cb, g_strdup(d->path), g_free);
}

static void profile_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  g_autoptr(GError) err = NULL;
  const char *p = c->args->pdata[idx];
  if (audio_set_profile(c->addr, p, &err))
    app_log(LOG_OK, "Audio profile → %s", p);
  else
    app_log(LOG_ERR, "Profile switch failed: %s", err->message);
}

static void profile_menu(BtDevice *d) {
  AudioInfo *info = audio_query(d->address);
  if (!info->card || !info->profiles->len) {
    app_log(LOG_WARN, "No PipeWire audio card for this device");
    audio_info_free(info);
    return;
  }
  MenuCtx *c = ctx_new(d->address);
  GPtrArray *l = g_ptr_array_new();
  int sel = 0;
  for (guint i = 0; i < info->profiles->len; i++) {
    AudioProfile *p = info->profiles->pdata[i];
    gboolean active = info->active && g_str_equal(p->name, info->active);
    if (active)
      sel = i;
    ctx_add(c, l, 0, p->name, "%s %s%s", active ? "●" : "○", p->desc, p->available ? "" : "  (unavailable)");
  }
  audio_info_free(info);
  ctx_show(c, l, "Audio profile", "A2DP = high quality playback, HFP/HSP = headset with microphone",
           sel, profile_cb);
}

static void service_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  BtDevice *d = bz_find(c->addr);
  if (idx < 0 || !d)
    return;
  app_log(LOG_INFO, "Connecting profile %s…", (char *)c->args->pdata[idx]);
  bz_dev_call(d, "ConnectProfile", g_variant_new("(s)", (char *)c->args->pdata[idx]), 30000, NULL, NULL);
}

static void service_menu(BtDevice *d) {
  g_auto(GStrv) uuids = bz_strv(d->dev, "UUIDs");
  MenuCtx *c = ctx_new(d->path);
  GPtrArray *l = g_ptr_array_new();
  for (char **u = uuids; u && *u; u++) {
    const char *n = info_uuid_name(*u);
    ctx_add(c, l, 0, *u, "%s", n ? n : *u);
  }
  ctx_show(c, l, "Connect profile", NULL, 0, service_cb);
}

/* ---------- adapter & settings ---------- */

enum { AD_POWER, AD_DISCOVERABLE, AD_PAIRABLE, AD_RENAME, AD_RESET, AD_RESCAN, AD_SWITCH, AD_ALL };

static gboolean power_on_later(gpointer ud) {
  (void)ud;
  smart_power(TRUE);
  return G_SOURCE_REMOVE;
}

static void adapter_rename_cb(const char *text, gpointer ud) {
  (void)ud;
  BtAdapter *a = bz_adapter();
  if (text && a)
    bz_set(a->path, BZ_ADAPTER, "Alias", g_variant_new_string(text), NULL, NULL, NULL);
}

static void adapter_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  BtAdapter *a = bz_adapter();
  if (idx < 0 || !a)
    return;
  int act = g_array_index(c->acts, int, idx);
  const char *prop = act == AD_DISCOVERABLE ? "Discoverable" : "Pairable";
  switch (act) {
  case AD_POWER:
    smart_power(!bz_bool(a->proxy, "Powered"));
    break;
  case AD_DISCOVERABLE:
  case AD_PAIRABLE:
    bz_set(a->path, BZ_ADAPTER, prop, g_variant_new_boolean(!bz_bool(a->proxy, prop)), NULL, NULL, NULL);
    break;
  case AD_RENAME: {
    g_autofree char *alias = bz_str(a->proxy, "Alias");
    ui_prompt("Rename adapter", "Name other devices will see:", alias, FALSE, NULL, adapter_rename_cb, NULL, NULL);
    break;
  }
  case AD_RESET:
    app_log(LOG_INFO, "Power-cycling adapter…");
    smart_power(FALSE);
    g_timeout_add(1500, power_on_later, NULL);
    break;
  case AD_RESCAN:
    smart_set_scan(FALSE);
    smart_set_scan(TRUE);
    break;
  case AD_SWITCH:
  case AD_ALL: { /* move a running scan to the newly shown adapter(s) */
    gboolean scanning = bz_discovering();
    if (scanning)
      bz_discovery(FALSE, cfg.transport);
    if (act == AD_ALL)
      bz_show_all();
    else
      bz_select_adapter(atoi(c->args->pdata[idx]));
    if (scanning)
      bz_discovery(TRUE, cfg.transport);
    break;
  }
  }
}

static void adapter_menu(void) {
  BtAdapter *a = bz_adapter();
  if (!a) {
    app_log(LOG_ERR, "No adapter");
    return;
  }
  MenuCtx *c = ctx_new(NULL);
  GPtrArray *l = g_ptr_array_new();
  ctx_add(c, l, AD_POWER, NULL, bz_bool(a->proxy, "Powered") ? "Power off" : "Power on");
  ctx_add(c, l, AD_DISCOVERABLE, NULL, bz_bool(a->proxy, "Discoverable")
          ? "Hide  (stop being discoverable)" : "Make discoverable  (visible to others)");
  ctx_add(c, l, AD_PAIRABLE, NULL, bz_bool(a->proxy, "Pairable") ? "Disable pairing" : "Enable pairing");
  ctx_add(c, l, AD_RENAME, NULL, "Rename adapter…");
  ctx_add(c, l, AD_RESET, NULL, "Reset adapter  (power cycle, fixes stuck states)");
  ctx_add(c, l, AD_RESCAN, NULL, "Restart scan");
  GPtrArray *ads = bz_adapters();
  gboolean all = bz_showing_all();
  if (ads->len > 1)
    ctx_add(c, l, AD_ALL, NULL, "%s Show devices of all adapters", all ? "●" : "○");
  for (guint i = 0; ads->len > 1 && i < ads->len; i++) {
    BtAdapter *o = ads->pdata[i];
    g_autofree char *idx = g_strdup_printf("%u", i);
    g_autofree char *alias = bz_str(o->proxy, "Alias");
    g_autofree char *base = g_path_get_basename(o->path);
    ctx_add(c, l, AD_SWITCH, idx, "%s Use only %s (%s)", !all && o == a ? "●" : "○", base, alias ? alias : "?");
  }
  g_autofree char *alias = bz_str(a->proxy, "Alias");
  g_autofree char *title = g_strdup_printf("Adapter · %s", alias ? alias : a->path);
  ctx_show(c, l, title, NULL, 0, adapter_cb);
}

static void settings_menu(int sel);

static void settings_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx < 0)
    return;
  if (idx < config_nopts) {
    *config_opts[idx].value = !*config_opts[idx].value;
  } else {
    static const char *t[] = {"auto", "bredr", "le"};
    int cur = 0;
    for (int i = 0; i < 3; i++)
      if (g_str_equal(cfg.transport, t[i]))
        cur = i;
    g_free(cfg.transport);
    cfg.transport = g_strdup(t[(cur + 1) % 3]);
    if (bz_discovering()) {
      smart_set_scan(FALSE);
      smart_set_scan(TRUE);
    }
  }
  config_save();
  settings_menu(idx);
}

static void settings_menu(int sel) {
  GPtrArray *l = g_ptr_array_new_with_free_func(g_free);
  for (int i = 0; i < config_nopts; i++)
    g_ptr_array_add(l, g_strdup_printf("%s  %s", *config_opts[i].value ? "[✓]" : "[ ]", config_opts[i].label));
  g_ptr_array_add(l, g_strdup_printf("⇄  Scan transport: %s", g_str_equal(cfg.transport, "bredr") ? "classic (BR/EDR)"
                                     : g_str_equal(cfg.transport, "le") ? "low energy (LE)" : "auto (both)"));
  g_ptr_array_add(l, NULL);
  ui_menu("Settings", "Saved to ~/.config/bluetooth-manager/config.ini", (char **)l->pdata, sel, NULL,
          settings_cb, NULL, NULL);
  g_ptr_array_unref(l);
}

static void search_cb(const char *text, gpointer ud) {
  (void)ud;
  if (text)
    ui_set_search(text);
}

static void show_help(void) {
  ui_info("Help",
          "⏎  smart connect: pair → trust → connect, with retries and stale-bond re-pair\n"
          "␣/m  device menu        c  connect only      d  disconnect\n"
          "p  pair + trust         t  trust toggle      b  block toggle\n"
          "x  remove               R  re-pair           n  rename\n"
          "f  favorite (auto-reconnect on link loss / when in range)\n"
          "h  toggle A2DP ↔ headset profile    u  use as audio output\n"
          "s  scan on/off    a  adapter    o  settings    ⇥  filter    /  search\n"
          "J/K  scroll the details · mouse wheel scrolls details and events · scrollbars can be dragged\n"
          "w  Wii virtual pad on/off (off for Dolphin's \"Real Wii Remote\")\n"
          "e  Wii motion server on/off (emulators: UDP 127.0.0.1:26760, cemuhook/DSU)\n"          "Mouse: click selects, double-click connects, right-click opens the menu,\n"
          "wheel scrolls; header, footer and list title are clickable.\n"
          "Shift+drag selects text.\n"
          "\n"
          "List columns: C connected · P paired · T trusted · battery · signal\n"
          "Tip: devices must be in pairing mode for the first pairing. If pairing\n"
          "fails repeatedly, use R (re-pair) and reset the device's pairing memory.",
          NULL);
}

/* ---------- pairing agent ---------- */

static void agent_menu_cb(int idx, gpointer ud) {
  AgentReq *req = ud;
  static const char *answers[] = {"allowed once", "allowed + trusted", "rejected"};
  app_log(idx >= 0 && idx < 2 ? LOG_OK : LOG_WARN, "Agent: service %s by user",
          answers[idx >= 0 && idx < 2 ? idx : 2]);
  if (idx == 0 || idx == 1) {
    if (idx == 1) {
      BtDevice *d = dev_by_path(req->device);
      if (d)
        bz_set(d->path, BZ_DEVICE, "Trusted", g_variant_new_boolean(TRUE), d->address, NULL, NULL);
    }
    agent_reply_ok(req);
  } else {
    agent_reject(req);
  }
}

static void agent_reject_cb(int idx, gpointer ud) {
  AgentReq *req = ud;
  app_log(idx == 0 ? LOG_OK : LOG_WARN, "Agent: request %s by user", idx == 0 ? "accepted" : "rejected");
  if (idx == 0)
    agent_reply_ok(req);
  else
    agent_reject(req);
}

static void agent_pin_cb(const char *text, gpointer ud) {
  if (text && *text)
    agent_reply_pin(ud, text);
  else
    agent_reject(ud);
}

static void agent_passkey_cb(const char *text, gpointer ud) {
  if (text && *text)
    agent_reply_passkey(ud, (guint32)g_ascii_strtoull(text, NULL, 10));
  else
    agent_reject(ud);
}

static void agent_handler(AgentReq *req) {
  BtDevice *d = dev_by_path(req->device);
  g_autofree char *name = d ? bz_label(d) : g_strdup(req->device ? req->device : "device");
  gboolean ours = d && smart_is_pairing(d->path);
  g_autofree char *text = NULL;
  static const char *kinds[] = {"PIN request", "passkey request", "passkey confirmation", "pairing authorization",
                                "service authorization", "display PIN", "display passkey", "cancel/release"};
  const char *svc = req->uuid ? info_uuid_name(req->uuid) : NULL;
  app_log(LOG_INFO, "Agent: %s from %s%s%s", kinds[req->kind], name, req->uuid ? " · " : "",
          req->uuid ? (svc ? svc : req->uuid) : "");

  switch (req->kind) {
  case AG_CANCEL:
    ui_close_tag("agent");
    agent_req_free(req);
    return;
  case AG_DISPLAY_PIN:
  case AG_DISPLAY_PASSKEY:
    text = req->kind == AG_DISPLAY_PIN
        ? g_strdup_printf("Type this PIN on %s and press Enter there:\n\n      %s", name, req->pin)
        : g_strdup_printf("Type this passkey on %s and press Enter there:\n\n      %06u   (%u typed)",
                          name, req->passkey, req->entered);
    if (!ui_set_text("agent", text)) {
      ui_info("Pairing", text, "agent");
      app_log(LOG_INFO, "%s: enter %s on the device", name, req->pin ? req->pin : "the passkey");
    }
    agent_req_free(req);
    return;
  case AG_CONFIRM:
    if (ours && cfg.auto_accept) {
      app_log(LOG_OK, "%s: passkey %06u confirmed automatically", name, req->passkey);
      agent_reply_ok(req);
      return;
    }
    text = g_strdup_printf("%s wants to pair.\nDoes it show this passkey?\n\n      %06u", name, req->passkey);
    ui_menu("Pairing request", text, (char *[]){"Yes, pair", "No, reject", NULL}, 0, "agent",
            agent_reject_cb, req, NULL);
    return;
  case AG_AUTHORIZE:
    if (ours && cfg.auto_accept) {
      app_log(LOG_OK, "Agent: pairing auto-accepted (own pairing)");
      agent_reply_ok(req);
      return;
    }
    text = g_strdup_printf("%s wants to pair with this computer.", name);
    ui_menu("Pairing request", text, (char *[]){"Allow", "Reject", NULL}, 0, "agent", agent_reject_cb, req, NULL);
    return;
  case AG_SERVICE:
    /* Input devices open their HID channel within milliseconds of pairing,
     * before trust is set, and give up if nobody answers. Accept it while
     * our own pair/connect operation for this device is running. */
    if (d && (bz_bool(d->dev, "Trusted") || (cfg.auto_accept && smart_is_busy(d->path)))) {
      app_log(LOG_OK, "Agent: %s auto-accepted (%s)", svc ? svc : req->uuid,
              bz_bool(d->dev, "Trusted") ? "trusted" : "own pairing in progress");
      agent_reply_ok(req);
      return;
    }
    text = g_strdup_printf("%s wants to use: %s", name, svc ? svc : req->uuid);
    ui_menu("Service authorization", text, (char *[]){"Allow once", "Allow & trust device", "Reject", NULL}, 0,
            "agent", agent_menu_cb, req, NULL);
    return;
  case AG_PIN:
    if (d && bz_is_wii(d)) { /* its PIN is binary; only BlueZ's wiimote plugin can send it */
      app_log(LOG_ERR, "%s: BlueZ asked us for the PIN — the Wii PIN can't be typed. "
              "Press the red SYNC button (not 1+2) and pair again", name);
      agent_reject(req);
      return;
    }
    text = g_strdup_printf("PIN code for %s\n(old devices often use 0000 or 1234):", name);
    ui_prompt("Pairing PIN", text, "0000", FALSE, "agent", agent_pin_cb, req, NULL);
    return;
  case AG_PASSKEY:
    text = g_strdup_printf("Enter the 6-digit passkey shown on %s:", name);
    ui_prompt("Pairing passkey", text, "", TRUE, "agent", agent_passkey_cb, req, NULL);
    return;
  }
}

/* ---------- input & loop ---------- */

static void handle_key(const ncinput *ni) {
  uint32_t k = ni->id;
  if (ncinput_ctrl_p(ni) && (k == 'c' || k == 'C' || k == 'q' || k == 'Q')) {
    app_quit();
    return;
  }
  switch (k) {
  case 'q': app_quit(); return;
  case NCKEY_UP: case 'k': ui_move(-1); return;
  case NCKEY_DOWN: case 'j': ui_move(1); return;
  case NCKEY_PGUP: ui_move(-10); return;
  case NCKEY_PGDOWN: ui_move(10); return;
  case NCKEY_HOME: case 'g': ui_move(-100000); return;
  case NCKEY_END: case 'G': ui_move(100000); return;
  case 's': smart_toggle_scan(); return;
  case 'a': adapter_menu(); return;
  case 'o': settings_menu(0); return;
  case 'w': toggle_wii_pad(); return;
  case 'e': toggle_wii_motion(); return;
  case 'J': ui_scroll_details(1); return;
  case 'K': ui_scroll_details(-1); return;
  case NCKEY_TAB: ui_cycle_filter(); return;
  case '/': ui_prompt("Search", "Filter by name or address:", "", FALSE, NULL, search_cb, NULL, NULL); return;
  case NCKEY_ESC: ui_set_search(NULL); return;
  case '?': show_help(); return;
  }

  BtDevice *d = ui_selected();
  if (!d)
    return;
  switch (k) {
  case NCKEY_ENTER: case '\n': case '\r':
    if (bz_bool(d->dev, "Connected"))
      device_menu(d);
    else
      smart_connect(d);
    break;
  case ' ': case 'm': case NCKEY_RIGHT: device_menu(d); break;
  case 'c': smart_connect_only(d); break;
  case 'd': smart_disconnect(d); break;
  case 'p': smart_pair(d); break;
  case 't': smart_toggle_trust(d); break;
  case 'b': smart_toggle_block(d); break;
  case 'x': case NCKEY_DEL: confirm_remove(d); break;
  case 'R': smart_repair(d); break;
  case 'f': toggle_fav(d); break;
  case 'n': rename_device(d); break;
  case 'h': toggle_profile(d); break;
  case 'u': use_as_output(d); break;
  }
}

static void dispatch(const ncinput *ni) {
  if (ui_modal_active())
    ui_modal_input(ni);
  else
    handle_key(ni);
}

static gboolean on_input(gint fd, GIOCondition cond, gpointer ud) {
  (void)fd; (void)cond; (void)ud;
  ncinput ni;
  while (ui_next_input(&ni)) {
    /* before the release filter: hover motion arrives as a "release" event */
    if (nckey_mouse_p(ni.id)) {
      uint32_t key = ui_mouse(&ni);
      if (key) {
        ncinput syn = {.id = key};
        dispatch(&syn);
      }
      continue;
    }
    if (ni.evtype == NCTYPE_RELEASE)
      continue;
    if (ni.id == NCKEY_EOF) { /* terminal went away */
      app_quit();
      break;
    }
    if (ni.id == NCKEY_RESIZE) {
      dirty = TRUE;
      continue;
    }
    /* notcurses 3.0.7 never delivers a lone Esc: it merges it into the next
     * key as Alt+key. Split it back into Esc followed by the key. */
    if (ni.alt && ni.id != NCKEY_ESC) {
      ncinput esc = {.id = NCKEY_ESC};
      dispatch(&esc);
      ni.alt = false;
    }
    dispatch(&ni);
  }
  if (dirty) {
    dirty = FALSE;
    ui_render();
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_tick(gpointer ud) {
  (void)ud;
  static int n;
  if (dirty || ui_animating() || ++n % 10 == 0) {
    dirty = FALSE;
    ui_render();
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_link_poll(gpointer ud) {
  (void)ud;
  bz_poll_link();
  return G_SOURCE_CONTINUE;
}

static gboolean on_signal(gpointer ud) {
  (void)ud;
  app_quit();
  return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv) {
  if (argc > 1 && g_str_equal(argv[1], "--tray"))
    return tray_main();
  if (argc > 1) {
    printf("Usage: %s [--tray]\n\nInteractive Bluetooth manager for BlueZ. Press ? inside for help.\n"
           "  --tray  run in the background with a top-bar indicator\n"
           "Config: ~/.config/bluetooth-manager/config.ini\n", argv[0]);
    return g_str_equal(argv[1], "-h") || g_str_equal(argv[1], "--help") ? 0 : 2;
  }

  log_open("tui");
  config_load();
  smart_init();
  g_autoptr(GError) err = NULL;
  if (!bz_init(smart_event, &err)) {
    fprintf(stderr, "Cannot talk to BlueZ: %s\nIs bluetooth.service running?  sudo systemctl start bluetooth\n",
            err->message);
    return 1;
  }
  g_autoptr(GError) agent_err = NULL;
  gboolean agent_ok = agent_register(bz_conn(), agent_handler, &agent_err);

  /* OSC 0: terminal window title */
  fputs("\033]0;" APP_WINDOW_TITLE "\007", stdout);
  fflush(stdout);
  if (!ui_init()) {
    fprintf(stderr, "Failed to initialize the terminal (notcurses)\n");
    agent_unregister();
    return 1;
  }
  app_log(LOG_OK, "Connected to BlueZ · %u adapter(s) · press ? for help", bz_adapters()->len);
  if (agent_ok)
    app_log(LOG_INFO, "Pairing agent registered as default");
  else
    app_log(LOG_WARN, "Pairing agent unavailable: %s", agent_err->message);
  smart_startup(cfg.scan_on_start);
  /* tells a running tray to pause its automation while we are open */
  guint ui_name = g_bus_own_name(G_BUS_TYPE_SESSION, APP_UI_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                 NULL, NULL, NULL, NULL, NULL);

  app_main_loop();
  g_unix_fd_add(ui_input_fd(), G_IO_IN, on_input, NULL);
  g_timeout_add(100, on_tick, NULL);
  g_timeout_add_seconds(2, on_link_poll, NULL);
  g_unix_signal_add(SIGTERM, on_signal, NULL);
  g_unix_signal_add(SIGHUP, on_signal, NULL);
  ui_render();
  g_main_loop_run(loop);

  g_bus_unown_name(ui_name);
  agent_unregister();
  ui_stop();
  g_main_loop_unref(loop);
  if (log_file)
    fclose(log_file);
  return 0;
}
