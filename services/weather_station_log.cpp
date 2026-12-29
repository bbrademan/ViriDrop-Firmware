#include "services/weather_station_log.h"

#include <string.h>

void wx_store_init(WeatherStationStore& s) {
	memset(&s, 0, sizeof s);
	s.magic = WX_STORE_MAGIC;
	s.version = WX_STORE_VER;
	rg_store_init(s.rain);
	s.rain.tip_um = 254;                 // 0.01 in per count
	s.wind_mph = 15;                     // off by default; these are the starting values
	s.freeze_f = 37;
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

uint32_t wx_hold_until(const WeatherStationStore& s, uint32_t now, bool have_temp, int16_t temp_c100,
                       bool have_wind, uint16_t wind_cms, uint32_t rd_stop, WxHoldReason& why) {
	why = WX_HOLD_NONE;
	if (!s.enabled || !s.paired) return 0;
	uint32_t until = 0;
	// mph = cm/s x 0.0223694; compare in cm/s to stay in integers (1 mph = 44.704 cm/s)
	if (s.wind_on && have_wind && (uint32_t)wind_cms * 1000u >= (uint32_t)s.wind_mph * 44704u) {
		until = now + WX_WIND_HOLD_S; why = WX_HOLD_WIND;
	}
	// degF = degC x 9/5 + 32  ->  degC x 100 <= (F - 32) x 500 / 9
	if (s.freeze_on && have_temp && (int32_t)temp_c100 * 9 <= ((int32_t)s.freeze_f - 32) * 500) {
		if (now + WX_FREEZE_HOLD_S > until) { until = now + WX_FREEZE_HOLD_S; why = WX_HOLD_FREEZE; }
	}
	if (!until) return 0;
	if (rd_stop > now && until < rd_stop + WX_EXTEND_S) { why = WX_HOLD_NONE; return 0; }  // already paused long enough
	return until;
}

void wx_unpair(WeatherStationStore& s) {
	s.paired = 0;
	memset(s.mac, 0, sizeof s.mac);
	s.have_count = 0;                    // the next bridge's first reading only sets the starting point
}
