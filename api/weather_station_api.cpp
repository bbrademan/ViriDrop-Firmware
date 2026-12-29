/* ViriDrop: optional weather station (see services/weather_station.h).
 *
 *   /jwx?pw=x  -> {"en":1,"listen":1,"paired":1,"mac":"AA:BB:..","now":T,"seen":T,"online":1,"age":3,
 *                  "model":1,"id":28,"flags":0,"have":255,
 *                  "temp":1590|null,"hum":42|null,"wind":134|null,"gust":210|null,"dir":337|null,     (1/100 degC, %, cm/s, deg)
 *                  "uv":2|null,"lux":12345|null,"hpa":10132|null,                                    (UV index, lux, 1/10 hPa)
 *                  "rain":{"today":12,"h24":30,"d7":145},"hourly":[...48 values, oldest first...],  (1/100 in)
 *                  "skip":{"on":1,"in":25,"h":24,"last":T},
 *                  "link":{"srssi":-88,"rssi":-52,"fw":2,"good":1234,"bad":56,"reports":40}}
 *                  online = a reading in the last 2 minutes; bseen/bonline = the bridge heard at all (it checks in
 *                  every minute before it hears its sensor); readings are null until the first report since
 *                  the controller started (they are not saved), or when the sensor doesn't send them.
 *   /cwx?pw=x&en=1          turn the weather station option on (0 = off; pairing and history are kept)
 *        &unpair=1          forget the bridge (the next one heard while the option is on is taken)
 *        &skon=1&skin=25&skh=24   measured rain -> rain delay: on/off, amount in 1/100 in (5..500), hours (1..96)
 *        &clear=1           clear the rain history
 * Reading is allowed for guests with view access; changing is the owner's.
 */
#include "handler_context.h"
#include "handlers.h"
#include "../services/weather_station.h"
#include "../services/rain_gauge.h"
#include "../services/vdrg_protocol.h"

#include <cstdlib>
#include <cstring>

namespace {
bool get_long(const OTF::Request& req, const char* key, long& out) {
	if (!findKeyVal(req, tmp_buffer, TMP_BUFFER_SIZE, key, false)) return false;
	char* end = nullptr;
	out = strtol(tmp_buffer, &end, 10);
	return tmp_buffer[0] && !*end;
}

void field(const char* key, bool have, long v) {
	if (have) bfill.emit_p(PSTR("\"$S\":$L,"), key, (uint32_t)v);   // $L prints unsigned; negatives below
	else bfill.emit_p(PSTR("\"$S\":null,"), key);
}
void field_signed(const char* key, bool have, int v) {
	if (have) bfill.emit_p(PSTR("\"$S\":$D,"), key, v);
	else bfill.emit_p(PSTR("\"$S\":null,"), key);
}
} // namespace

void server_json_weather_station(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	const WeatherStationStore& s = weather_station_store();
	const WxReading& r = weather_station_reading();
	const uint32_t now = (uint32_t)os.now_tz();
	const bool got = r.seen != 0;
	const bool online = got && now - r.seen <= 120;
	const bool bonline = r.bridge_seen && now - r.bridge_seen <= 150;
	const uint16_t h = got ? r.have : 0;
	begin_response(res);
	print_header(OTF_PARAMS);
	bfill.emit_p(PSTR("{\"en\":$D,\"listen\":$D,\"paired\":$D,\"mac\":\"$X:$X:$X:$X:$X:$X\",\"now\":$L,\"seen\":$L,\"bseen\":$L,\"online\":$D,\"bonline\":$D,\"age\":$D,"),
		s.enabled, rain_gauge_listening() ? 1 : 0, s.paired, s.mac[0], s.mac[1], s.mac[2], s.mac[3], s.mac[4], s.mac[5],
		now, r.seen, r.bridge_seen, online ? 1 : 0, bonline ? 1 : 0, r.age_s);
	bfill.emit_p(PSTR("\"model\":$D,\"id\":$D,\"flags\":$D,\"have\":$D,"), r.model, s.sensor_id, r.flags, h);
	field_signed("temp", h & VDRG_WXH_TEMP, r.temp_c100);
	field("hum", h & VDRG_WXH_HUM, r.humidity);
	field("wind", h & VDRG_WXH_WIND, r.wind_cms);
	field("gust", h & VDRG_WXH_GUST, r.gust_cms);
	field("dir", h & VDRG_WXH_DIR, r.wind_dir);
	field("uv", h & VDRG_WXH_UV, r.uvi);
	field("lux", h & VDRG_WXH_LIGHT, (long)r.light_lux);
	field("hpa", h & VDRG_WXH_PRESSURE, r.pressure_hpa10);
	bfill.emit_p(PSTR("\"rain\":{\"today\":$L,\"h24\":$L,\"d7\":$L},\"hourly\":["),
		wx_rain_today_x100(s, now), wx_rain_24h_x100(s, now), wx_rain_7d_x100(s, now));
	for (int i = 47; i >= 0; i--) {
		const uint32_t t = now >= (uint32_t)i * 3600 ? now - (uint32_t)i * 3600 : 0;
		const uint32_t x100 = t ? rg_x100(s.rain, rg_tips_last_hours(s.rain, t, 1)) : 0;
		bfill.emit_p(i ? PSTR("$L,") : PSTR("$L"), x100);
	}
	bfill.emit_p(PSTR("],\"skip\":{\"on\":$D,\"in\":$D,\"h\":$D,\"last\":$L},"),
		s.rain.skip_on, s.rain.skip_x100, s.rain.skip_hours, s.rain.last_delay_set);
	bfill.emit_p(PSTR("\"link\":{\"srssi\":$D,\"rssi\":$D,\"fw\":$D,\"good\":$D,\"bad\":$D,\"reports\":$D}}"),
		(int)r.sensor_rssi, (int)r.bridge_rssi, r.fw, r.good, r.bad, r.reports);
	handle_return(HTML_OK);
}

void server_change_weather_station(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	long v;
	bool any = false;
	if (get_long(req, "en", v)) { weather_station_set_enabled(v != 0); any = true; }
	if (get_long(req, "unpair", v) && v) { weather_station_unpair(); any = true; }
	long on, amount, hours;
	const WeatherStationStore& s = weather_station_store();
	const bool has_on = get_long(req, "skon", on), has_in = get_long(req, "skin", amount), has_h = get_long(req, "skh", hours);
	if (has_on || has_in || has_h) {
		if (!weather_station_set_skip(has_on ? on != 0 : s.rain.skip_on, has_in ? (uint32_t)amount : s.rain.skip_x100,
		                              has_h ? (uint32_t)hours : s.rain.skip_hours))
			handle_return(HTML_DATA_OUTOFBOUND);
		any = true;
	}
	if (get_long(req, "clear", v) && v) { weather_station_clear_history(); any = true; }
	if (!any) handle_return(HTML_DATA_MISSING);
	handle_return(HTML_SUCCESS);
}
