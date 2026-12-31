#pragma once
#include "bluez.h"

/* Opens a dialog with what the device most likely is and why: evaluates its
 * advertised data, the local hardware database, its Device Information service
 * (if connected) and a Wikipedia search for the model. */
void identify_device(BtDevice *d);
