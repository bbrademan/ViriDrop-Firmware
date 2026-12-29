#pragma once

/* ViriDrop: bookkeeping for the optional weather station (an Ecowitt sensor heard by the ViriDrop weather
 * bridge; see services/weather_station.h). Pure logic, no hardware or OS calls, so it is unit-tested natively
 * (tests/weather_station_test.cpp).
 *
 * Rain: the sensor sends a 16-bit counter (0.01 in per count) that wraps and restarts at 0 after a battery
 * change. It is unwrapped here into a running total and fed to the rain gauge's hourly ring (RainGaugeStore),
 * so rain today / 24 h / 7 days and the "skip after rain" rule work exactly as for the rain gauge.
 * All times are controller-local seconds (os.now_tz()).
 */
#include <stdint.h>
#include "services/rain_gauge_log.h"

#define WX_STORE_MAGIC  0x58574456u   // "VDWX"
#define WX_STORE_VER    1
#define WX_MAX_STEP     500           // more than 5 in between two readings: a battery change or a new sensor

struct WeatherStationStore {
	uint32_t magic;
	uint16_t version;
	uint8_t  enabled;        // owner turned the weather station option on
	uint8_t  paired;         // a bridge is paired (mac is valid)
	uint8_t  mac[6];         // the bridge
	uint8_t  sensor_id;      // sensor ID in the last reading
	uint8_t  have_count;     // last_count is valid
	uint16_t last_count;     // sensor's rain counter in the last reading
	uint16_t reserved;
	uint32_t rain_total;     // unwrapped counts since pairing (feeds `rain`)
	RainGaugeStore rain;     // hourly rain ring and the skip-after-rain setting (tip_um = rain per count)
};

/** Defaults: off, unpaired, skip after 0.25 in in 24 h (off). */
void wx_store_init(WeatherStationStore& s);

/** Applies a reading's rain counter; returns the new counts it adds (and records them in the hourly ring).
 *  The first reading after pairing, a new sensor ID, or a jump over WX_MAX_STEP only sets the starting point. */
uint32_t wx_apply_rain(WeatherStationStore& s, uint32_t now, uint16_t count, uint16_t rain_um, uint8_t sensor_id);

/** Rain in hundredths of an inch: today (since local midnight), last 24 h, last 7 days. */
uint32_t wx_rain_today_x100(const WeatherStationStore& s, uint32_t now);
uint32_t wx_rain_24h_x100(const WeatherStationStore& s, uint32_t now);
uint32_t wx_rain_7d_x100(const WeatherStationStore& s, uint32_t now);

/** Forget the bridge (the rain history is kept). */
void wx_unpair(WeatherStationStore& s);
