#pragma once

/* ViriDrop: rain gauge link diagnostics (see services/rain_gauge.h). Pure logic, unit-tested natively
 * (tests/rain_gauge_test.cpp). Kept in RAM only: a restart clears the log and the counters.
 *
 *  - a log of the last RG_LOG_LEN reports (time, signal both ways, transmit power, battery, ...);
 *  - counters: reports received, repeats (the same report twice), missed check-ins, signal min/avg/max;
 *  - debug mode: the owner asks for it in the app; the controller passes "debug for N s" back to the gauge
 *    in its reply to the gauge's next report, and the gauge then reports every 30 s until the time runs out.
 */
#include <stdint.h>

#define RG_LOG_LEN       50
#define RG_DEBUG_MAX_S   3600
#define RG_DEBUG_EVERY_S 30          // the gauge's report interval in debug mode

struct RgLogEntry {
	uint32_t t;          // controller-local time the report arrived
	uint32_t tips;       // gauge's tip total
	uint16_t seq;
	uint16_t vbat_mv;
	int16_t  temp_c100;  // or VDRG_TEMP_NONE
	uint16_t awake_ms;   // the gauge's previous wake (0 = old gauge firmware)
	uint16_t fails;      // gauge: reports not delivered since power-up
	uint16_t rescans;    // gauge: channel searches since power-up
	int8_t   rssi;       // controller's reading of this report (dBm)
	int8_t   ack_rssi;   // gauge's reading of the controller's last reply (dBm; 0 = none / old firmware)
	int8_t   tx_dbm;
	uint8_t  wake;       // VDRG_WAKE_* (0 = old gauge firmware)
	uint8_t  tries;
	uint8_t  flags;      // VDRG_F_*
	uint8_t  xflags;     // VDRG_X_*
	uint8_t  ext;        // 1 = the report had the diagnostics extension
	uint16_t interval_s; // the gauge's dry-weather interval at the time
};

struct RgDiag {
	RgLogEntry log[RG_LOG_LEN];
	uint8_t  head;       // next slot to write
	uint8_t  count;
	uint32_t received;   // reports received (repeats not counted)
	uint32_t repeats;    // the same report arrived twice (the gauge resent it)
	uint32_t missed;     // check-ins that never arrived (gaps much longer than expected)
	int32_t  rssi_sum;
	uint32_t rssi_n;
	int8_t   rssi_min, rssi_max;
	uint32_t debug_until;   // controller-local time; 0 = debug mode off
	uint32_t debug_asked;   // when the owner asked (0 = not asked)
};

void rg_diag_init(RgDiag& d);

/** Records a report. Returns false (and records nothing) if it repeats the previous report.
 *  A check-in counts as missed when the gap since the previous report is well over what that report
 *  promised: its interval, or 30 s if the gauge was in debug mode. */
bool rg_diag_add(RgDiag& d, const RgLogEntry& e);

/** i = 0 is the newest entry. */
const RgLogEntry& rg_diag_get(const RgDiag& d, uint8_t i);

/** Debug mode: minutes = 0 turns it off. */
void rg_diag_set_debug(RgDiag& d, uint32_t now, uint32_t minutes);

/** Seconds of debug mode left (0 = off). */
uint32_t rg_diag_debug_left(const RgDiag& d, uint32_t now);

/** Clears the log and counters (keeps debug mode). */
void rg_diag_clear(RgDiag& d);
