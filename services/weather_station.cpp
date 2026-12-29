#include "services/weather_station.h"
#include "services/vdrg_protocol.h"
#include "storage/files.h"
#include "OpenSprinkler.h"
#include "platform/clock.h"

#include <string.h>

extern OpenSprinkler os;

namespace {

WeatherStationStore s;
WxReading r;
bool loaded = false, dirty = false;
uint32_t last_save_ms = 0;

void load() {
	wx_store_init(s);
	memset(&r, 0, sizeof r);
	WeatherStationStore t;
	if (file_exists(WEATHER_STATION_FILENAME) && file_read_block(WEATHER_STATION_FILENAME, &t, 0, sizeof t) &&
	    t.magic == WX_STORE_MAGIC && t.version == WX_STORE_VER) {
		s = t;
	}
	loaded = true;
}

void ensure_loaded() { if (!loaded) load(); }

void save_now() {
	if (!file_exists(WEATHER_STATION_FILENAME)) {
		os_file_type f = file_open(WEATHER_STATION_FILENAME, FileOpenMode::WriteTruncate);
		if (f) file_close(f);
	}
	if (file_write_block(WEATHER_STATION_FILENAME, &s, 0, sizeof s)) dirty = false;
	last_save_ms = monotonic_millis();
}

} // namespace

const WeatherStationStore& weather_station_store() { ensure_loaded(); return s; }
const WxReading& weather_station_reading() { ensure_loaded(); return r; }
bool weather_station_enabled() { ensure_loaded(); return s.enabled != 0; }

bool weather_station_on_report(const uint8_t mac[6], int8_t rssi, const uint8_t* data, uint8_t len) {
	ensure_loaded();
	if (!s.enabled || len < sizeof(vdrg_wx_report_t)) return false;
	const vdrg_wx_report_t* m = (const vdrg_wx_report_t*)data;
	if (!s.paired) {                                   // the first bridge heard while the option is on
		memcpy(s.mac, mac, 6);
		s.paired = 1;
		s.have_count = 0;
		save_now();
	} else if (memcmp(s.mac, mac, 6) != 0) {
		return false;                                  // someone else's bridge: stay quiet
	}
	const uint32_t now = (uint32_t)os.now_tz();
	if (m->flags & VDRG_WXF_NO_SENSOR) {               // a check-in: the bridge is here but has no reading yet
		r.bridge_seen = now; r.bridge_rssi = rssi; r.fw = m->fw; r.good = m->good; r.bad = m->bad;
		if (r.reports < 0xFFFF) r.reports++;
		return true;
	}
	r.seen = now;
	r.bridge_seen = now;
	r.age_s = m->age_s; r.have = m->have; r.model = m->model; r.flags = m->flags;
	r.temp_c100 = m->temp_c100; r.humidity = m->humidity; r.uvi = m->uvi;
	r.wind_cms = m->wind_cms; r.gust_cms = m->gust_cms; r.wind_dir = m->wind_dir;
	r.light_lux = m->light_lux; r.pressure_hpa10 = m->pressure_hpa10;
	r.sensor_rssi = m->sensor_rssi; r.bridge_rssi = rssi; r.fw = m->fw; r.good = m->good; r.bad = m->bad;
	if (r.reports < 0xFFFF) r.reports++;
	if (!(m->flags & VDRG_WXF_STALE)) {
		const bool changed = !s.have_count || s.last_count != m->rain_count || s.sensor_id != m->sensor_id;
		wx_apply_rain(s, now, m->rain_count, m->rain_um, m->sensor_id);
		if (changed) dirty = true;                     // save only when the counter moved (spares the flash)
		// measured rain -> rain delay (only when the owner turned that on); the rain gauge code decides
		s.rain.enabled = s.enabled; s.rain.paired = s.paired;
		const uint32_t until = rg_rain_delay_until(s.rain, now, os.nvdata.rd_stop_time);
		if (until) {
			os.nvdata.rd_stop_time = until;            // the main loop starts the delay and logs it
			if (os.status.rain_delayed) os.nvdata_save();
			s.rain.last_delay_set = now;
			dirty = true;
		}
		// windy or near freezing -> pause watering (kept going while it lasts)
		WxHoldReason why;
		const uint32_t hold = wx_hold_until(s, now, m->have & VDRG_WXH_TEMP, m->temp_c100,
		                                    m->have & VDRG_WXH_WIND, m->wind_cms, os.nvdata.rd_stop_time, why);
		if (hold) {
			os.nvdata.rd_stop_time = hold;
			if (os.status.rain_delayed) os.nvdata_save();
			if (why == WX_HOLD_WIND) s.last_wind_set = now; else s.last_freeze_set = now;
			dirty = true;
		}
	}
	return true;
}

void weather_station_loop() {
	ensure_loaded();
	if (dirty && monotonic_millis() - last_save_ms > 60000UL) save_now();   // rain saved within a minute
}

bool weather_station_set_enabled(bool on) {
	ensure_loaded();
	s.enabled = on ? 1 : 0;
	save_now();
	return true;
}

void weather_station_unpair() {
	ensure_loaded();
	wx_unpair(s);
	memset(&r, 0, sizeof r);
	save_now();
}

bool weather_station_set_skip(bool on, uint32_t x100, uint32_t hours) {
	if (x100 < 5 || x100 > 500 || hours < 1 || hours > 96) return false;
	ensure_loaded();
	s.rain.skip_on = on ? 1 : 0;
	s.rain.skip_x100 = (uint16_t)x100;
	s.rain.skip_hours = (uint8_t)hours;
	save_now();
	return true;
}

bool weather_station_set_rules(bool wind_on, uint32_t wind_mph, bool freeze_on, int32_t freeze_f) {
	if (wind_mph < 5 || wind_mph > 60 || freeze_f < 25 || freeze_f > 50) return false;
	ensure_loaded();
	s.wind_on = wind_on ? 1 : 0; s.wind_mph = (uint8_t)wind_mph;
	s.freeze_on = freeze_on ? 1 : 0; s.freeze_f = (int8_t)freeze_f;
	save_now();
	return true;
}

void weather_station_clear_history() {
	ensure_loaded();
	memset(s.rain.hourly, 0, sizeof s.rain.hourly);
	s.rain.newest_hour = 0;
	s.rain.lifetime_tips = 0;
	save_now();
}
