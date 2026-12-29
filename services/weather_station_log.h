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
#define WX_STORE_VER    2             // 2: wind and freeze rules (an older file starts fresh and re-pairs)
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
	// Pause watering while it's windy or near freezing (a rain delay that is kept going while it lasts).
	uint8_t  wind_on, freeze_on;
	uint8_t  wind_mph;       // average wind at or above this -> pause (5..60)
	int8_t   freeze_f;       // temperature at or below this (degF) -> pause (25..50)
	uint32_t last_wind_set;  // controller time a windy pause was last set or lengthened
	uint32_t last_freeze_set;
};

#define WX_WIND_HOLD_S    3600u        // a windy reading pauses watering for an hour from now
#define WX_FREEZE_HOLD_S  7200u        // a near-freezing reading pauses it for two hours
#define WX_EXTEND_S       1800u        // lengthen a running pause only when it gains 30 min (spares the flash)

enum WxHoldReason : uint8_t { WX_HOLD_NONE = 0, WX_HOLD_WIND = 1, WX_HOLD_FREEZE = 2 };

/** Defaults: off, unpaired, skip after 0.25 in in 24 h (off). */
void wx_store_init(WeatherStationStore& s);

/** Applies a reading's rain counter; returns the new counts it adds (and records them in the hourly ring).
 *  The first reading after pairing, a new sensor ID, or a jump over WX_MAX_STEP only sets the starting point. */
uint32_t wx_apply_rain(WeatherStationStore& s, uint32_t now, uint16_t count, uint16_t rain_um, uint8_t sensor_id);

/** Rain in hundredths of an inch: today (since local midnight), last 24 h, last 7 days. */
uint32_t wx_rain_today_x100(const WeatherStationStore& s, uint32_t now);
uint32_t wx_rain_24h_x100(const WeatherStationStore& s, uint32_t now);
uint32_t wx_rain_7d_x100(const WeatherStationStore& s, uint32_t now);

/** Should this reading pause watering? Returns the new rain-delay end (0 = leave it) and why.
 *  have_temp / have_wind: the sensor sent them. Only lengthens the current delay (rd_stop), by WX_EXTEND_S or more. */
uint32_t wx_hold_until(const WeatherStationStore& s, uint32_t now, bool have_temp, int16_t temp_c100,
                       bool have_wind, uint16_t wind_cms, uint32_t rd_stop, WxHoldReason& why);

/** Forget the bridge (the rain history is kept). */
void wx_unpair(WeatherStationStore& s);
