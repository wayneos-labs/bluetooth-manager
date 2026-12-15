#pragma once
#include <glib.h>
#include <linux/input.h>

/* DSU ("cemuhook") motion server for emulators: serves the accelerometer and
 * MotionPlus gyro of connected Wii Remotes, and their Nunchuks' accelerometer
 * on a slot of their own, on UDP 127.0.0.1:26760.
 * Only one process may be active: the port is exclusive. */
#define DSU_PORT 26760

typedef enum { DSU_OFF, DSU_STARTING, DSU_PORT_BUSY, DSU_SERVING, DSU_READING } DsuState;

void dsu_set_active(gboolean on);
DsuState dsu_state(void);                          /* DSU_READING: an emulator subscribed */
int dsu_slot(const char *addr, gboolean nunchuk); /* protocol slot, or -1 */
/* Nunchuk events read by the virtual pad, whose grab hides them from the server */
void dsu_nunchuk_input(const char *addr, const struct input_event *ev);
