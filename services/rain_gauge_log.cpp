#include "services/rain_gauge_log.h"
#include "services/vdrg_protocol.h"

#include <string.h>

void rg_store_init(RainGaugeStore& s) {
	memset(&s, 0, sizeof s);
	s.magic = RG_STORE_MAGIC;
	s.version = RG_STORE_VER;
	s.interval_s = 900;
	s.skip_hours = 24;
	s.skip_x100 = 25;
	s.tip_um = 508;
	s.temp_c100 = VDRG_TEMP_NONE;
}

void rg_advance(RainGaugeStore& s, uint32_t now) {
	const uint32_t hour = now / 3600;
	if (s.newest_hour == 0 || (hour > s.newest_hour && hour - s.newest_hour >= RG_HOURS)) {
		memset(s.hourly, 0, sizeof s.hourly);           // first use, or a week or more with nothing
		s.newest_hour = hour;
		return;
	}
	while (s.newest_hour < hour) {                       // clear the hours in between
		s.newest_hour++;
		s.hourly[s.newest_hour % RG_HOURS] = 0;
	}
	// hour < newest_hour (the clock moved back): keep adding to the newest hour
}

uint32_t rg_apply_report(RainGaugeStore& s, uint32_t now, uint32_t tips_total, uint16_t boot_count, bool cold_boot) {
	uint32_t delta;
	const bool restarted = cold_boot || boot_count != s.gauge_boot || tips_total < s.gauge_total || s.reports == 0;
	if (s.reports == 0) delta = 0;                      // first report after pairing: just learn its total
	else if (restarted) delta = tips_total;              // gauge restarted (battery change): its total began at 0
	else delta = tips_total - s.gauge_total;
	if (delta > RG_MAX_DELTA) delta = 0;
	s.gauge_total = tips_total;
	s.gauge_boot = boot_count;
	if (s.reports < 0xFFFF) s.reports++;
	rg_advance(s, now);
	if (delta) {
		uint16_t& slot = s.hourly[s.newest_hour % RG_HOURS];
		slot = (uint32_t)slot + delta > 0xFFFF ? 0xFFFF : (uint16_t)(slot + delta);
		s.lifetime_tips += delta;
	}
	s.last_seen = now;
	return delta;
}

uint32_t rg_tips_last_hours(const RainGaugeStore& s, uint32_t now, uint32_t hours) {
	const uint32_t hour = now / 3600;
	if (s.newest_hour == 0 || hours == 0) return 0;
	if (hours > RG_HOURS) hours = RG_HOURS;
	uint32_t sum = 0;
	for (uint32_t i = 0; i < hours; i++) {
		if (hour < i) break;
		const uint32_t h = hour - i;
		if (h > s.newest_hour || s.newest_hour - h >= RG_HOURS) continue;   // not recorded (future, or too old)
		sum += s.hourly[h % RG_HOURS];
	}
	return sum;
}

uint32_t rg_tips_today(const RainGaugeStore& s, uint32_t now) {
	const uint32_t hours_since_midnight = (now % 86400) / 3600 + 1;
	return rg_tips_last_hours(s, now, hours_since_midnight);
}

uint32_t rg_x100(const RainGaugeStore& s, uint32_t tips) {
	return (uint32_t)(((uint64_t)tips * s.tip_um * 100 + 12700) / 25400);
}

uint32_t rg_rain_delay_until(const RainGaugeStore& s, uint32_t now, uint32_t rd_stop) {
	if (!s.enabled || !s.paired || !s.skip_on || s.skip_x100 == 0 || s.skip_hours == 0) return 0;
	if (rg_x100(s, rg_tips_last_hours(s, now, 24)) < s.skip_x100) return 0;
	const uint32_t until = now + (uint32_t)s.skip_hours * 3600;
	return until > rd_stop + 60 ? until : 0;          // only when it lengthens the delay (by more than a minute)
}
