#pragma once
#include <glib.h>

typedef struct {
  gboolean auto_power;
  gboolean scan_on_start;
  gboolean auto_trust;
  gboolean auto_reconnect;
  gboolean pause_scan;
  gboolean auto_repair;
  gboolean auto_accept;
  gboolean auto_audio;
  gboolean prefer_a2dp;
  gboolean hide_unnamed;
  gboolean wii_gamepad;
  gboolean wii_dsu;
  char *transport; /* "auto", "bredr", "le" */
  GHashTable *favorites; /* address set */
} Config;

typedef struct {
  const char *key;
  const char *label;
  gboolean *value;
  gboolean def;
} ConfigOpt;

extern Config cfg;
extern const ConfigOpt config_opts[];
extern const int config_nopts;

void config_load(void);
void config_save(void);
gboolean config_is_fav(const char *addr);
void config_toggle_fav(const char *addr);
