#pragma once
#include <glib.h>

/* Merge connected Wii Remotes + Nunchuks into virtual gamepads (uinput).
 * Only one process may be active: the grabs are exclusive. */
void gamepad_set_active(gboolean on);
guint gamepad_count(void); /* virtual pads currently created */
gboolean gamepad_has(const char *addr);
