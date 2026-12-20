#include "services/rain_gauge_diag.h"
#include "services/vdrg_protocol.h"
#include <string.h>

void rg_diag_init(RgDiag& d) { memset(&d, 0, sizeof d); }

void rg_diag_clear(RgDiag& d) {
	const uint32_t until = d.debug_until, asked = d.debug_asked;
	rg_diag_init(d);
	d.debug_until = until; d.debug_asked = asked;
}

const RgLogEntry& rg_diag_get(const RgDiag& d, uint8_t i) {
	return d.log[(uint8_t)((d.head + RG_LOG_LEN - 1 - i) % RG_LOG_LEN)];
}

bool rg_diag_add(RgDiag& d, const RgLogEntry& e) {
	if (d.count) {
		const RgLogEntry& last = rg_diag_get(d, 0);
		if (last.seq == e.seq && last.tips == e.tips) { d.repeats++; return false; }
		// A check-in is missed when nothing arrives for well over the expected time.
		// Rain makes reports come sooner, never later, so only long gaps count.
		uint32_t expected_s = (last.xflags & VDRG_X_DEBUG) ? RG_DEBUG_EVERY_S : last.interval_s;
		if (expected_s < 30) expected_s = 30;
		if (e.t > last.t) {
			const uint32_t gap = e.t - last.t;
			const uint32_t limit = expected_s + expected_s / 2 + 60;
			if (gap > limit) d.missed += (gap + expected_s / 2) / expected_s - 1;
		}
	}
	d.log[d.head] = e;
	d.head = (uint8_t)((d.head + 1) % RG_LOG_LEN);
	if (d.count < RG_LOG_LEN) d.count++;
	d.received++;
	if (e.rssi) {
		if (!d.rssi_n || e.rssi < d.rssi_min) d.rssi_min = e.rssi;
		if (!d.rssi_n || e.rssi > d.rssi_max) d.rssi_max = e.rssi;
		d.rssi_sum += e.rssi;
		d.rssi_n++;
	}
	return true;
}

void rg_diag_set_debug(RgDiag& d, uint32_t now, uint32_t minutes) {
	if (!minutes) { d.debug_until = 0; d.debug_asked = 0; return; }
	uint32_t s = minutes * 60;
	if (s > RG_DEBUG_MAX_S) s = RG_DEBUG_MAX_S;
	d.debug_until = now + s;
	d.debug_asked = now;
}

uint32_t rg_diag_debug_left(const RgDiag& d, uint32_t now) {
	return (d.debug_until && d.debug_until > now) ? d.debug_until - now : 0;
}
