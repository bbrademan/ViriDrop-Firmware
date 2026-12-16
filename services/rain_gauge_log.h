#pragma once

/* ViriDrop: bookkeeping for an optional wireless rain gauge (see services/rain_gauge.h).
 * Pure logic with no hardware or OS calls, so it is unit-tested natively (tests/rain_gauge_test.cpp).
 *
 * The gauge reports a running tip total. Rain is kept as tips per local hour for the last 7 days,
 * in a ring indexed by (hour % RG_HOURS). All times are controller-local seconds (os.now_tz()).
 */
#include <stdint.h>

#define RG_HOURS        168     // 7 days of hourly totals
#define RG_STORE_MAGIC  0x53474456u   // "VDGS"
#define RG_STORE_VER    1
#define RG_MAX_DELTA    2000    // more tips than this in one report is treated as a counter glitch

struct RainGaugeStore {
	uint32_t magic;
	uint16_t version;
	uint8_t  enabled;        // owner turned the rain gauge option on
	uint8_t  paired;         // a gauge is paired (mac is valid)
	uint8_t  mac[6];
	uint16_t interval_s;     // dry-weather report interval asked of the gauge
	uint8_t  skip_on;        // use measured rain to set a rain delay
	uint8_t  skip_hours;     // rain delay length (hours)
	uint16_t skip_x100;      // rain in the last 24 h that triggers it (1/100 in)
	uint16_t tip_um;         // rain per tip reported by the gauge (um)
	uint16_t gauge_boot;     // gauge's boot count at its last report
	uint32_t gauge_total;    // gauge's tip total at its last report
	uint32_t newest_hour;    // local hour number (time / 3600) of the newest ring slot
	uint16_t hourly[RG_HOURS];
	uint32_t last_seen;      // local time of the last report (0 = never)
	int16_t  temp_c100;      // last temperature, or VDRG_TEMP_NONE
	uint16_t vbat_mv;
	int8_t   rssi;           // signal of the last report (dBm)
	uint8_t  flags;          // VDRG_F_* from the last report
	uint16_t fw;             // gauge firmware build
	uint32_t lifetime_tips;
	uint32_t last_delay_set; // local time the gauge last set a rain delay (0 = never)
	uint16_t reports;        // reports received since pairing
	uint16_t reserved;
};

/** Defaults for a new store: off, unpaired, 15 min reports, skip at 0.25 in for 24 h (off). */
void rg_store_init(RainGaugeStore& s);

/** Moves the ring forward to the hour containing `now`, clearing hours with no reports. */
void rg_advance(RainGaugeStore& s, uint32_t now);

/** Applies a report's tip total and boot count; returns the new tips it adds (and records them). */
uint32_t rg_apply_report(RainGaugeStore& s, uint32_t now, uint32_t tips_total, uint16_t boot_count, bool cold_boot);

/** Tips in the last `hours` hours (including the current hour). */
uint32_t rg_tips_last_hours(const RainGaugeStore& s, uint32_t now, uint32_t hours);

/** Tips since local midnight. */
uint32_t rg_tips_today(const RainGaugeStore& s, uint32_t now);

/** Converts tips to hundredths of an inch (rounded). */
uint32_t rg_x100(const RainGaugeStore& s, uint32_t tips);

/** Should measured rain set (or extend) a rain delay? Returns the delay's end time, or 0 for no change.
 *  `rd_stop` is the current rain-delay end time (0 = none). */
uint32_t rg_rain_delay_until(const RainGaugeStore& s, uint32_t now, uint32_t rd_stop);
