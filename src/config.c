#include "config.h"
#include "app.h"

Config cfg;

const ConfigOpt config_opts[] = {
  {"auto_power",     "Auto power-on adapter (unblock rfkill)",       &cfg.auto_power,     TRUE},
  {"scan_on_start",  "Start scanning on launch",                     &cfg.scan_on_start,  TRUE},
  {"auto_trust",     "Auto-trust devices after pairing",             &cfg.auto_trust,     TRUE},
  {"auto_reconnect", "Auto-reconnect favorites (link loss, in range)", &cfg.auto_reconnect, TRUE},
  {"pause_scan",     "Pause scanning while pairing/connecting",      &cfg.pause_scan,     TRUE},
  {"auto_repair",    "Auto re-pair on stale bond / auth failure",    &cfg.auto_repair,    TRUE},
  {"auto_accept",    "Auto-accept confirmation for my own pairings", &cfg.auto_accept,    TRUE},
  {"auto_audio",     "Switch audio output to device on connect",     &cfg.auto_audio,     TRUE},
  {"prefer_a2dp",    "Force high-quality A2DP profile on connect",   &cfg.prefer_a2dp,    TRUE},
  {"hide_unnamed",   "Hide devices without a name",                  &cfg.hide_unnamed,   FALSE},
  {"wii_gamepad",    "Merge Wii Remote + Nunchuk into a virtual pad", &cfg.wii_gamepad,    TRUE},
  {"wii_dsu",        "Wii motion for emulators (DSU, UDP 26760)",   &cfg.wii_dsu,        FALSE},
};
const int config_nopts = G_N_ELEMENTS(config_opts);

static char *config_path(void) {
  return g_build_filename(g_get_user_config_dir(), "bluetooth-manager", "config.ini", NULL);
}

void config_load(void) {
  g_autofree char *path = config_path();
  g_autoptr(GKeyFile) kf = g_key_file_new();
  gboolean have = g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);

  for (int i = 0; i < config_nopts; i++) {
    const ConfigOpt *o = &config_opts[i];
    g_autoptr(GError) err = NULL;
    gboolean v = have ? g_key_file_get_boolean(kf, "settings", o->key, &err) : o->def;
    *o->value = err ? o->def : v;
  }
  g_free(cfg.transport);
  cfg.transport = have ? g_key_file_get_string(kf, "settings", "transport", NULL) : NULL;
  if (!cfg.transport)
    cfg.transport = g_strdup("auto");

  if (!cfg.favorites)
    cfg.favorites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_remove_all(cfg.favorites); /* reload replaces them */
  g_auto(GStrv) favs = have ? g_key_file_get_string_list(kf, "devices", "favorites", NULL, NULL) : NULL;
  for (char **f = favs; f && *f; f++)
    g_hash_table_add(cfg.favorites, g_ascii_strup(*f, -1));
}

void config_save(void) {
  g_autofree char *path = config_path();
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GKeyFile) kf = g_key_file_new();

  for (int i = 0; i < config_nopts; i++)
    g_key_file_set_boolean(kf, "settings", config_opts[i].key, *config_opts[i].value);
  g_key_file_set_string(kf, "settings", "transport", cfg.transport);

  guint n = 0;
  g_autofree const char **favs = (const char **)g_hash_table_get_keys_as_array(cfg.favorites, &n);
  g_key_file_set_string_list(kf, "devices", "favorites", favs, n);

  g_autoptr(GError) err = NULL;
  if (g_mkdir_with_parents(dir, 0700) != 0 || !g_key_file_save_to_file(kf, path, &err))
    app_log(LOG_ERR, "Saving config failed: %s", err ? err->message : dir);
}

gboolean config_is_fav(const char *addr) {
  return addr && g_hash_table_contains(cfg.favorites, addr);
}

void config_toggle_fav(const char *addr) {
  if (!g_hash_table_remove(cfg.favorites, addr))
    g_hash_table_add(cfg.favorites, g_strdup(addr));
  config_save();
}
