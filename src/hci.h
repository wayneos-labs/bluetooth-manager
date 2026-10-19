#pragma once
#include <glib.h>

/* Reads the RSSI of an existing connection via the HCI "Read RSSI" command,
 * which the kernel allows without privileges. For LE links the value is in
 * dBm; for BR/EDR it is relative to the controller's golden receive range
 * (0 = inside, negative = below). */
gboolean hci_read_rssi(int dev_id, const char *addr, int *rssi, gboolean *le);
