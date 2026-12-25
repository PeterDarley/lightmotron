#ifndef AUDIO_SCAN_H
#define AUDIO_SCAN_H

#include "cJSON.h"

/**
 * Look for YX5200/DFPlayer modules on GPIO pins not already in use, so the
 * user can find out where a module is wired without guessing pin numbers.
 *
 * Safe for whatever may be attached:
 *  - Pins that would crash or upset the chip are never touched (ESP32-S3
 *    flash/PSRAM 26-37, USB 19-20, console UART 43-44, strapping pins 0, 3,
 *    45, 46), nor any pin named in the system settings (LED strips, button,
 *    I2C, billboard, configured audio modules, onboard LED).
 *  - Every remaining pin is first only read, with the chip's weak (~45k)
 *    pull-down and then pull-up, to sort it into driven high (a module's TX
 *    idles high), held low, or floating.
 *  - Status queries (10 bytes at 9600 baud) are then sent on floating and
 *    driven-high pins at the weakest drive strength (~5 mA), listening for a
 *    valid reply on each driven-high pin. A reply frame (7E FF 06 42 00 ...
 *    EF) can't be produced by anything but a module, and the weak drive
 *    keeps any two outputs that end up connected from fighting hard.
 *  - Every touched pin is left floating (input and output disabled, no
 *    pulls) afterwards.
 *
 * Uses a UART the configured modules aren't using, so they keep working
 * during the scan. Blocks for a few seconds up to about a minute, depending
 * on how many pins are driven high. Only one scan runs at a time.
 *
 * Returns a cJSON object (caller frees):
 *   "error":       string, only on failure (no free UART, scan running, ...)
 *   "found":       [{"tx_pin": n, "rx_pin": n}]  ESP32 TX pin (to the
 *                  module's RX) and RX pin (from the module's TX), as
 *                  entered in System Settings
 *   "driven_high": [pins], "driven_low": [pins], "floating": [pins]
 *   "skipped":     [pins] in use by the system settings
 */
cJSON *audio_scan_run(void);

#endif /* AUDIO_SCAN_H */
