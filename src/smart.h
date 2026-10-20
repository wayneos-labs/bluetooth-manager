#pragma once
#include "bluez.h"

/* Automation layer: pair → trust → connect chains with retries, stale-bond
 * re-pairing, auto-reconnect of favorites and audio sink/profile switching. */

void smart_init(void);
void smart_startup(gboolean scan);
void smart_set_paused(gboolean paused); /* stop automatic reactions (another UI is in charge) */
void smart_event(BtDevice *d, const char *prop, GVariant *val);

void smart_connect(BtDevice *d);       /* pair (if needed) + trust + connect */
void smart_connect_only(BtDevice *d);
void smart_pair(BtDevice *d);          /* pair + trust, no connect */
void smart_repair(BtDevice *d);        /* remove, rediscover, pair, connect */
void smart_disconnect(BtDevice *d);
void smart_remove(BtDevice *d);
void smart_toggle_trust(BtDevice *d);
void smart_toggle_block(BtDevice *d);
void smart_power(gboolean on);
void smart_toggle_scan(void);
void smart_set_scan(gboolean on);

gboolean smart_is_pairing(const char *addr);
gboolean smart_is_busy(const char *addr);     /* an operation of ours is running */
gboolean smart_is_audio(BtDevice *d);
