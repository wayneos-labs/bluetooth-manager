#pragma once
#include "bluez.h"

/* Nintendo Switch controllers (Joy-Con L/R, Pro Controller) */
gboolean switchctl_is(BtDevice *d);
/* Body and button colours (0xRRGGBB) from the controller's flash, read once in
 * the background over hidraw while it is connected; FALSE until known. */
gboolean switchctl_colors(BtDevice *d, guint32 *body, guint32 *buttons);
const char *switchctl_color_name(guint32 rgb); /* official colour name, or NULL */
const char *switchctl_glyph(BtDevice *d);      /* Ⓛ / Ⓡ / Ⓟ: which controller, drawn in its colour */
/* Send each newly connected controller what a Switch sends: without it,
 * pressing a button on a sleeping controller doesn't reconnect it. */
void switchctl_set_active(gboolean on);
