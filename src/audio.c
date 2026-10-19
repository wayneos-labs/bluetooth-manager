#include "audio.h"
#include <gio/gio.h>
#include <string.h>

static char *run(const char *const argv[], GError **err) {
  char *out = NULL;
  int status = 0;
  char **env = g_environ_setenv(g_get_environ(), "LC_ALL", "C", TRUE);
  gboolean ok = g_spawn_sync(NULL, (char **)argv, env, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                             NULL, NULL, &out, NULL, &status, err);
  g_strfreev(env);
  if (!ok)
    return NULL;
  if (!g_spawn_check_wait_status(status, err)) {
    g_free(out);
    return NULL;
  }
  return out;
}

static char *mac_id(const char *addr) {
  return g_strdelimit(g_ascii_strup(addr, -1), ":", '_');
}

static void profile_free(AudioProfile *p) {
  g_free(p->name);
  g_free(p->desc);
  g_free(p);
}

void audio_info_free(AudioInfo *info) {
  if (!info)
    return;
  g_free(info->card);
  g_free(info->active);
  g_ptr_array_unref(info->profiles);
  g_free(info->sink);
  g_free(info);
}

static void parse_card(AudioInfo *info, const char *card, const char *text) {
  g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
  gboolean in_card = FALSE, in_prof = FALSE;
  for (char **l = lines; *l; l++) {
    const char *s = *l;
    if (g_str_has_prefix(s, "Card #")) {
      if (in_card)
        break;
      continue;
    }
    if (!in_card) {
      if (g_str_has_prefix(s, "\tName: ") && g_str_equal(s + 7, card)) {
        in_card = TRUE;
        info->card = g_strdup(card);
      }
      continue;
    }
    if (g_str_has_prefix(s, "\tProfiles:")) {
      in_prof = TRUE;
    } else if (g_str_has_prefix(s, "\tActive Profile: ")) {
      info->active = g_strdup(s + strlen("\tActive Profile: "));
      in_prof = FALSE;
    } else if (in_prof && g_str_has_prefix(s, "\t\t")) {
      const char *c = s + 2;
      const char *sep = strstr(c, ": ");
      if (!sep)
        continue;
      AudioProfile *p = g_new0(AudioProfile, 1);
      p->name = g_strndup(c, sep - c);
      const char *d = sep + 2;
      const char *end = strstr(d, " (sinks:");
      p->desc = end ? g_strndup(d, end - d) : g_strdup(d);
      p->available = strstr(s, "available: no") == NULL;
      g_ptr_array_add(info->profiles, p);
    } else if (s[0] == '\t' && s[1] != '\t') {
      in_prof = FALSE;
    }
  }
}

static char *find_sink(const char *mac) {
  const char *argv[] = {"pactl", "list", "short", "sinks", NULL};
  g_autofree char *out = run(argv, NULL);
  if (!out)
    return NULL;
  g_autofree char *prefix = g_strconcat("bluez_output.", mac, NULL);
  g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
  for (char **l = lines; *l; l++) {
    g_auto(GStrv) f = g_strsplit(*l, "\t", 3);
    if (f[0] && f[1] && g_str_has_prefix(f[1], prefix))
      return g_strdup(f[1]);
  }
  return NULL;
}

AudioInfo *audio_query(const char *addr) {
  AudioInfo *info = g_new0(AudioInfo, 1);
  info->profiles = g_ptr_array_new_with_free_func((GDestroyNotify)profile_free);
  g_autofree char *mac = mac_id(addr);
  g_autofree char *card = g_strconcat("bluez_card.", mac, NULL);

  const char *argv[] = {"pactl", "list", "cards", NULL};
  g_autofree char *out = run(argv, NULL);
  if (out)
    parse_card(info, card, out);
  info->sink = find_sink(mac);
  if (info->sink) {
    const char *dargv[] = {"pactl", "get-default-sink", NULL};
    g_autofree char *def = run(dargv, NULL);
    info->is_default = def && g_str_equal(g_strstrip(def), info->sink);
  }
  return info;
}

typedef struct {
  AudioInfo *info;
  gint64 time;
} CacheEntry;

static GHashTable *cache;

static void cache_free(CacheEntry *e) {
  audio_info_free(e->info);
  g_free(e);
}

const AudioInfo *audio_cached(const char *addr) {
  if (!cache)
    cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)cache_free);
  CacheEntry *e = g_hash_table_lookup(cache, addr);
  gint64 now = g_get_monotonic_time();
  if (!e || now - e->time > 2 * G_USEC_PER_SEC) {
    e = g_new0(CacheEntry, 1);
    e->info = audio_query(addr);
    e->time = now;
    g_hash_table_replace(cache, g_strdup(addr), e);
  }
  return e->info;
}

void audio_invalidate(const char *addr) {
  if (cache)
    g_hash_table_remove(cache, addr);
}

const AudioProfile *audio_find_profile(const AudioInfo *info, const char *prefix) {
  for (guint i = 0; i < info->profiles->len; i++) {
    const AudioProfile *p = info->profiles->pdata[i];
    if (p->available && g_str_has_prefix(p->name, prefix))
      return p;
  }
  return NULL;
}

const char *audio_profile_desc(const AudioInfo *info, const char *name) {
  for (guint i = 0; name && i < info->profiles->len; i++) {
    const AudioProfile *p = info->profiles->pdata[i];
    if (g_str_equal(p->name, name))
      return p->desc;
  }
  return name;
}

gboolean audio_set_profile(const char *addr, const char *profile, GError **err) {
  g_autofree char *mac = mac_id(addr);
  g_autofree char *card = g_strconcat("bluez_card.", mac, NULL);
  const char *argv[] = {"pactl", "set-card-profile", card, profile, NULL};
  g_autofree char *out = run(argv, err);
  audio_invalidate(addr);
  return out != NULL;
}

gboolean audio_make_default(const char *addr, GError **err) {
  g_autofree char *mac = mac_id(addr);
  g_autofree char *sink = find_sink(mac);
  if (!sink) {
    g_set_error(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no audio sink for this device");
    return FALSE;
  }
  const char *argv[] = {"pactl", "set-default-sink", sink, NULL};
  g_autofree char *out = run(argv, err);
  if (!out)
    return FALSE;

  /* move already playing streams over as well */
  const char *largv[] = {"pactl", "list", "short", "sink-inputs", NULL};
  g_autofree char *list = run(largv, NULL);
  g_auto(GStrv) lines = list ? g_strsplit(list, "\n", -1) : NULL;
  for (char **l = lines; l && *l; l++) {
    g_auto(GStrv) f = g_strsplit(*l, "\t", 2);
    if (f[0] && *f[0]) {
      const char *margv[] = {"pactl", "move-sink-input", f[0], sink, NULL};
      g_free(run(margv, NULL));
    }
  }
  audio_invalidate(addr);
  return TRUE;
}

char *audio_toggle_profile(const char *addr, GError **err) {
  AudioInfo *info = audio_query(addr);
  const AudioProfile *target = NULL;
  if (!info->card) {
    g_set_error(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no audio card for this device");
  } else {
    gboolean hq = info->active && g_str_has_prefix(info->active, "a2dp");
    target = hq ? audio_find_profile(info, "headset") : audio_find_profile(info, "a2dp");
    if (!target)
      g_set_error(err, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no %s profile available",
                  hq ? "headset" : "A2DP");
  }
  char *name = target ? g_strdup(target->name) : NULL;
  audio_info_free(info);
  if (name && !audio_set_profile(addr, name, err))
    g_clear_pointer(&name, g_free);
  return name;
}
