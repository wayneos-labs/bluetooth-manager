#pragma once
#include <glib.h>

typedef struct {
  char *name;
  char *desc;
  gboolean available;
} AudioProfile;

typedef struct {
  char *card;       /* NULL if PipeWire has no card for this device */
  char *active;     /* active profile name */
  GPtrArray *profiles; /* AudioProfile* */
  char *sink;       /* NULL if no sink (e.g. profile off / headset only source) */
  gboolean is_default;
} AudioInfo;

AudioInfo *audio_query(const char *addr);
const AudioInfo *audio_cached(const char *addr); /* refreshed at most every 2 s */
void audio_invalidate(const char *addr);
void audio_info_free(AudioInfo *info);

const AudioProfile *audio_find_profile(const AudioInfo *info, const char *prefix);
const char *audio_profile_desc(const AudioInfo *info, const char *name);
gboolean audio_set_profile(const char *addr, const char *profile, GError **err);
gboolean audio_make_default(const char *addr, GError **err);
char *audio_toggle_profile(const char *addr, GError **err); /* returns new profile name */
