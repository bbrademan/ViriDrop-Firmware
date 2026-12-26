#pragma once

/* ViriDrop: optional wireless rain gauge (ESP32-C3 node, ESP-NOW). OFF by default: until the owner
 * turns it on in the app, the controller does not start ESP-NOW and nothing else changes.
 *
 * When on (and Wi-Fi is connected; a wired-only controller can't hear the gauge):
 *  - listens for the gauge on the controller's own Wi-Fi channel;
 *  - pairing: the app opens a 3-minute window; the first gauge that says HELLO is paired (or that sends
 *    a report: a gauge that still thinks it is paired never says HELLO). After that
 *    only that gauge is answered or counted;
 *  - keeps rain per hour for 7 days, plus the gauge's temperature, battery and signal;
 *  - optional: when the last 24 h of measured rain reaches a set amount, sets (or extends) a rain delay.
 *
 * Settings and history: RAIN_GAUGE_FILENAME (removed on factory reset). API: api/rain_gauge_api.cpp.
 * Message format: services/vdrg_protocol.h (shared with the gauge firmware).
 */
#include <stdint.h>
#include "services/rain_gauge_log.h"
#include "services/rain_gauge_diag.h"

/** Call from the main loop: starts/stops ESP-NOW as needed, handles gauge messages, saves. */
void rain_gauge_loop();

/** Current settings and history (loaded on first use). */
const RainGaugeStore& rain_gauge_store();

/** Link diagnostics: report log, counters, debug mode (RAM only). */
const RgDiag& rain_gauge_diag();

/** Debug mode for `minutes` (1..60; 0 = off). The gauge picks it up at its next report. */
void rain_gauge_set_debug(uint32_t minutes);

/** Clears the report log and counters. */
void rain_gauge_clear_diag();

enum { RG_EVENT_NONE = 0, RG_EVENT_PAIRED = 1, RG_EVENT_PAIR_TIMEOUT = 2 };
/** What happened since the last call (for the display), then forgets it. */
uint8_t rain_gauge_take_event();

/** Seconds left in the pairing window (0 = closed). */
uint32_t rain_gauge_pairing_left();

/** Is ESP-NOW listening right now? */
bool rain_gauge_listening();

/** Owner commands (from /crg). Each returns false on bad values. */
bool rain_gauge_set_enabled(bool on);
void rain_gauge_open_pairing(bool open);
void rain_gauge_unpair();
bool rain_gauge_set_interval(uint32_t seconds);
bool rain_gauge_set_skip(bool on, uint32_t x100, uint32_t hours);
void rain_gauge_clear_history();

/* ---- ViriDrop smart charger (heard over the same ESP-NOW radio; RAM only) ----
 * Chargers are listened to while the rain gauge option is on (that is what starts ESP-NOW).
 * Up to RG_MAX_CHARGERS are remembered, by MAC, until the controller restarts. */
#define RG_MAX_CHARGERS 2
struct RgCharger {
	uint8_t  mac[6];
	int8_t   rssi;
	uint8_t  used;
	uint32_t seen;          // controller time of the last status (os.now_tz)
	uint16_t fw;
	uint8_t  state, flags;
	uint16_t vbat_mv, ichg_ma, mah, rest_mv;
	uint32_t elapsed_s;
	int16_t  temp_c100;
	uint32_t ip;
	char     name[13];
};
const RgCharger* rain_gauge_chargers();   // array of RG_MAX_CHARGERS; skip entries with used == 0
