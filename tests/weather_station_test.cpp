// ViriDrop weather station bookkeeping (services/weather_station_log.*). make test-weather-station
#include "services/weather_station_log.h"
#include <cstdio>

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main() {
	WeatherStationStore s;
	wx_store_init(s);
	CHECK(s.magic == WX_STORE_MAGIC && !s.enabled && !s.paired && s.rain.tip_um == 254 && !s.rain.skip_on);
	const uint32_t day = 20000u * 86400u;               // a local midnight
	uint32_t t = day + 8 * 3600;                        // 08:00

	// First reading: only the starting point (the lifetime counter must not count as rain).
	CHECK(wx_apply_rain(s, t, 13194, 254, 0x1c) == 0);
	CHECK(wx_rain_24h_x100(s, t) == 0);
	// 12 counts = 0.12 in
	CHECK(wx_apply_rain(s, t + 16, 13206, 254, 0x1c) == 12);
	CHECK(wx_rain_today_x100(s, t + 16) == 12 && wx_rain_24h_x100(s, t + 16) == 12);
	// a repeat of the same reading adds nothing
	CHECK(wx_apply_rain(s, t + 32, 13206, 254, 0x1c) == 0);
	// wrap at 65536
	WeatherStationStore w; wx_store_init(w);
	wx_apply_rain(w, t, 65530, 254, 1);
	CHECK(wx_apply_rain(w, t + 16, 4, 254, 1) == 10);
	// battery change: counter back to 0 (a big backwards step) only resets the starting point
	CHECK(wx_apply_rain(s, t + 3600, 0, 254, 0x1c) == 0);
	CHECK(wx_apply_rain(s, t + 3616, 5, 254, 0x1c) == 5);
	CHECK(wx_rain_24h_x100(s, t + 3616) == 17);
	// a new sensor ID: starting point again, even with a small step
	CHECK(wx_apply_rain(s, t + 3632, 9, 254, 0x2a) == 0);
	CHECK(wx_apply_rain(s, t + 3648, 10, 254, 0x2a) == 1);
	// next day: today restarts, 24 h still holds yesterday evening's rain
	const uint32_t t2 = day + 86400 + 2 * 3600;          // 02:00 next day
	CHECK(wx_rain_today_x100(s, t2) == 0);
	CHECK(wx_rain_24h_x100(s, t2) == 18);                // it fell 08:00-09:00 yesterday: within 24 h
	CHECK(wx_rain_24h_x100(s, day + 86400 + 10 * 3600) == 0);   // 10:00: over 24 h ago
	CHECK(wx_rain_7d_x100(s, t2) == 18);
	// skip-after-rain rule comes from the rain gauge code
	s.enabled = 1; s.paired = 1; s.rain.enabled = 1; s.rain.paired = 1; s.rain.skip_on = 1; s.rain.skip_x100 = 25; s.rain.skip_hours = 24;
	CHECK(rg_rain_delay_until(s.rain, t + 3648, 0) == 0);           // 0.18 in < 0.25 in
	wx_apply_rain(s, t + 3700, 20, 254, 0x2a);                         // +0.10 in -> 0.28 in in 24 h
	CHECK(rg_rain_delay_until(s.rain, t + 3700, 0) == t + 3700 + 24 * 3600);
	// unpair keeps history, forgets the counter
	wx_unpair(s);
	CHECK(!s.paired && !s.have_count && wx_rain_7d_x100(s, t + 3700) == 28);
	CHECK(wx_apply_rain(s, t + 3800, 500, 254, 0x2a) == 0);
	// ---- wind and freeze rules ----
	WeatherStationStore q; wx_store_init(q);
	CHECK(q.wind_mph == 15 && q.freeze_f == 37 && !q.wind_on && !q.freeze_on);
	WxHoldReason why;
	const uint32_t n = day + 6 * 3600;
	q.enabled = 1; q.paired = 1;
	CHECK(wx_hold_until(q, n, true, 0, true, 2000, 0, why) == 0 && why == WX_HOLD_NONE);        // rules off
	q.wind_on = 1; q.freeze_on = 1;
	CHECK(wx_hold_until(q, n, true, 1500, true, 670, 0, why) == 0);                             // 15 mph is 670.6 cm/s: 669.. below
	CHECK(wx_hold_until(q, n, true, 1500, true, 671, 0, why) == n + WX_WIND_HOLD_S && why == WX_HOLD_WIND);
	CHECK(wx_hold_until(q, n, false, 0, false, 0, 0, why) == 0);                                // nothing measured
	CHECK(wx_hold_until(q, n, true, 277, true, 0, 0, why) == n + WX_FREEZE_HOLD_S && why == WX_HOLD_FREEZE);   // 2.77 C = 36.99 F
	CHECK(wx_hold_until(q, n, true, 278, true, 0, 0, why) == 0);                                // 2.78 C = 37.004 F: above
	CHECK(wx_hold_until(q, n, true, -500, true, 900, 0, why) == n + WX_FREEZE_HOLD_S && why == WX_HOLD_FREEZE);  // both: the longer
	// a pause already running is only lengthened by 30 min or more
	CHECK(wx_hold_until(q, n, true, 1500, true, 900, n + 3000, why) == 0 && why == WX_HOLD_NONE);
	CHECK(wx_hold_until(q, n + 1800, true, 1500, true, 900, n + 3000, why) == n + 1800 + WX_WIND_HOLD_S);
	// an older, longer rain delay is left alone
	CHECK(wx_hold_until(q, n, true, 1500, true, 900, n + 86400, why) == 0);
	// not paired: nothing
	q.paired = 0; CHECK(wx_hold_until(q, n, true, -500, true, 900, 0, why) == 0);
	printf("weather station: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
