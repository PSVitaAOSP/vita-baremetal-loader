#ifndef ANDROID_H
#define ANDROID_H

#include "handoff.h"

void loader_log(const char *fmt, ...);

/*
 * Fills h (at most max_size bytes) with the card extents of <dir>/emmc.img
 * and, if present, <dir>/sdcard. dir is a ux0 path, e.g. "ux0:data/android".
 */
int android_handoff(const char *dir, struct vita_handoff *h, unsigned max_size);

/* The room android_firmware() needs from VITA_HANDOFF_FIRMWARE_OFFSET on */
unsigned android_firmware_space(void);

/*
 * After android_handoff(): Sony's firmware for Venezia, the VIP and the WLAN/BT module
 * from VITA_HANDOFF_FIRMWARE_OFFSET on, h->size grown to cover it.
 */
int android_firmware(const char *dir, struct vita_handoff *h);

#endif
