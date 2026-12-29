#include "services/weather_station_log.h"

#include <string.h>

void wx_store_init(WeatherStationStore& s) {
	memset(&s, 0, sizeof s);
	s.magic = WX_STORE_MAGIC;
	s.version = WX_STORE_VER;
	rg_store_init(s.rain);
	s.rain.tip_um = 254;                 // 0.01 in per count
}

uint32_t wx_apply_rain(WeatherStationStore& s, uint32_t now, uint16_t count, uint16_t rain_um, uint8_t sensor_id) {
	if (rain_um >= 100 && rain_um <= 2000) s.rain.tip_um = rain_um;
	uint32_t step = 0;
	const bool fresh = !s.have_count || sensor_id != s.sensor_id;
	if (!fresh) {
		step = (uint16_t)(count - s.last_count);            // wraps at 65536 the way the sensor does
		if (step > WX_MAX_STEP) step = 0;                    // counter restarted (battery change) or a glitch
	}
	s.have_count = 1;
	s.last_count = count;
	s.sensor_id = sensor_id;
	s.rain_total += step;
	// The rain gauge bookkeeping takes a running total; "reports" > 0 so it counts the difference.
	if (s.rain.reports == 0) { s.rain.reports = 1; s.rain.gauge_total = s.rain_total; }
	return rg_apply_report(s.rain, now, s.rain_total, 0, false);
}

uint32_t wx_rain_today_x100(const WeatherStationStore& s, uint32_t now) { return rg_x100(s.rain, rg_tips_today(s.rain, now)); }
uint32_t wx_rain_24h_x100(const WeatherStationStore& s, uint32_t now) { return rg_x100(s.rain, rg_tips_last_hours(s.rain, now, 24)); }
uint32_t wx_rain_7d_x100(const WeatherStationStore& s, uint32_t now) { return rg_x100(s.rain, rg_tips_last_hours(s.rain, now, RG_HOURS)); }

void wx_unpair(WeatherStationStore& s) {
	s.paired = 0;
	memset(s.mac, 0, sizeof s.mac);
	s.have_count = 0;                    // the next bridge's first reading only sets the starting point
}
