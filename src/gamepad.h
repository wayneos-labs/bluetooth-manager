#pragma once
#include <glib.h>

/* Merge connected Wii Remotes + Nunchuks into virtual gamepads (uinput).
 * Only one process may be active: the grabs are exclusive. */
/* distinct from the original "Nintendo Wii Remote", which the pad grabs */
#define GAMEPAD_NAME "Nintendo Wii Remote (virtual pad)"

void gamepad_set_active(gboolean on);
guint gamepad_count(void); /* virtual pads currently created */
gboolean gamepad_has(const char *addr);
/* evdev node of the named input device under a Remote's HID sysfs dir, or NULL */
char *gamepad_find_node(const char *hid, const char *name);
