// Native tests for services/rain_gauge_log (ViriDrop rain gauge bookkeeping).
#include "services/rain_gauge_log.h"
#include "services/rain_gauge_diag.h"
#include "services/vdrg_protocol.h"
#include <cstdio>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main() {
	RainGaugeStore s;
	rg_store_init(s);
	s.enabled = 1; s.paired = 1; s.tip_um = 508;          // 2 in gauge: 0.02 in per tip
	const uint32_t day = 20000;                            // some day number
	uint32_t t = day * 86400 + 8 * 3600;                  // 08:00

	// first report after pairing only learns the total
	CHECK(rg_apply_report(s, t, 40, 3, false) == 0);
	CHECK(rg_tips_today(s, t) == 0);
	// 5 more tips at 08:30
	CHECK(rg_apply_report(s, t + 1800, 45, 3, false) == 5);
	CHECK(rg_tips_today(s, t + 1800) == 5);
	CHECK(rg_x100(s, 5) == 10);                            // 5 x 0.02 in = 0.10 in
	// lost reports lose nothing: total jumps 45 -> 60 at 10:15
	CHECK(rg_apply_report(s, t + 8100, 60, 3, false) == 15);
	CHECK(rg_tips_last_hours(s, t + 8100, 24) == 20);
	CHECK(rg_tips_last_hours(s, t + 8100, 1) == 15);
	// battery change: boot count changes and the total restarts
	CHECK(rg_apply_report(s, t + 9000, 2, 4, true) == 2);
	CHECK(rg_tips_today(s, t + 9000) == 22);
	// a glitch (huge jump) is ignored
	CHECK(rg_apply_report(s, t + 9600, 50000, 4, false) == 0);
	CHECK(rg_apply_report(s, t + 9700, 50003, 4, false) == 3);
	// next day: "today" restarts at midnight, 24 h still sees yesterday's rain
	const uint32_t t2 = (day + 1) * 86400 + 2 * 3600;      // 02:00 next day
	rg_advance(s, t2);
	CHECK(rg_tips_today(s, t2) == 0);
	CHECK(rg_tips_last_hours(s, t2, 24) == 25);
	CHECK(rg_tips_last_hours(s, t2, 168) == 25);
	// more than a week later everything has aged out
	rg_advance(s, t2 + 8 * 86400);
	CHECK(rg_tips_last_hours(s, t2 + 8 * 86400, 168) == 0);
	CHECK(s.lifetime_tips == 25);

	// rain delay rule: 0.25 in in 24 h -> 24 h delay
	RainGaugeStore r; rg_store_init(r);
	r.enabled = 1; r.paired = 1; r.skip_on = 1; r.skip_x100 = 25; r.skip_hours = 24; r.tip_um = 508;
	uint32_t n = day * 86400 + 12 * 3600;
	rg_apply_report(r, n, 0, 1, false);
	rg_apply_report(r, n + 60, 12, 1, false);              // 0.24 in: not yet
	CHECK(rg_rain_delay_until(r, n + 60, 0) == 0);
	rg_apply_report(r, n + 120, 13, 1, false);             // 0.26 in: delay until +24 h
	CHECK(rg_rain_delay_until(r, n + 120, 0) == n + 120 + 24 * 3600);
	CHECK(rg_rain_delay_until(r, n + 120, n + 120 + 24 * 3600) == 0);      // already that long
	CHECK(rg_rain_delay_until(r, n + 120, n + 48 * 3600) == 0);             // owner set a longer one
	r.skip_on = 0;
	CHECK(rg_rain_delay_until(r, n + 120, 0) == 0);                          // option off
	r.skip_on = 1; r.enabled = 0;
	CHECK(rg_rain_delay_until(r, n + 120, 0) == 0);                          // gauge option off
	// 3 in gauge: 0.01 in per tip
	r.tip_um = 254;
	CHECK(rg_x100(r, 25) == 25);

	// clock moving back does not lose or misplace rain
	RainGaugeStore c; rg_store_init(c); c.enabled = c.paired = 1;
	rg_apply_report(c, n, 0, 1, false);
	rg_apply_report(c, n + 3600, 4, 1, false);
	CHECK(rg_apply_report(c, n + 100, 6, 1, false) == 2);
	CHECK(rg_tips_last_hours(c, n + 3600, 24) == 6);

	CHECK(sizeof(vdrg_report_t) == 26);
	CHECK(sizeof(vdrg_report2_t) == 36);
	CHECK(sizeof(vdrg_report_ack2_t) == 14);

	// ---- link diagnostics ----
	static RgDiag dg; rg_diag_init(dg);
	RgLogEntry e = {}; e.interval_s = 900; e.rssi = -60; e.seq = 10; e.tips = 5; e.t = 1000;
	CHECK(rg_diag_add(dg, e));
	CHECK(!rg_diag_add(dg, e));                                  // the same report twice
	CHECK(dg.repeats == 1 && dg.received == 1);
	e.seq = 11; e.t = 1900; e.rssi = -70; CHECK(rg_diag_add(dg, e));   // on time
	CHECK(dg.missed == 0);
	e.seq = 12; e.t = 1900 + 1800; e.rssi = -50; CHECK(rg_diag_add(dg, e));   // one check-in missing
	CHECK(dg.missed == 1);
	e.seq = 13; e.t = 3700 + 2700; CHECK(rg_diag_add(dg, e));     // two more missing
	CHECK(dg.missed == 3);
	CHECK(dg.rssi_min == -70 && dg.rssi_max == -50 && dg.rssi_n == 4);
	CHECK(rg_diag_get(dg, 0).seq == 13 && rg_diag_get(dg, 3).seq == 10);
	// debug mode: reports every 30 s are not "missed"; a 5-minute gap after a debug report is
	e.xflags = VDRG_X_DEBUG; e.seq = 14; e.t = 6400 + 30; CHECK(rg_diag_add(dg, e));
	e.seq = 15; e.t = 6430 + 30; CHECK(rg_diag_add(dg, e)); CHECK(dg.missed == 3);
	e.seq = 16; e.t = 6460 + 300; CHECK(rg_diag_add(dg, e)); CHECK(dg.missed == 3 + 9);
	// rain makes reports come early: never counted as missed
	e.xflags = 0; e.seq = 17; e.t = 6760 + 60; CHECK(rg_diag_add(dg, e)); CHECK(dg.missed == 12);
	// the log keeps the newest 50
	for (int i = 0; i < 60; i++) { e.seq = (uint16_t)(100 + i); e.t += 900; rg_diag_add(dg, e); }
	CHECK(dg.count == RG_LOG_LEN && rg_diag_get(dg, 0).seq == 159 && rg_diag_get(dg, RG_LOG_LEN - 1).seq == 110);
	// debug mode timing and limits
	rg_diag_set_debug(dg, 5000, 15); CHECK(rg_diag_debug_left(dg, 5000) == 900); CHECK(rg_diag_debug_left(dg, 5900) == 0);
	rg_diag_set_debug(dg, 5000, 600); CHECK(rg_diag_debug_left(dg, 5000) == RG_DEBUG_MAX_S);
	rg_diag_set_debug(dg, 5000, 0); CHECK(rg_diag_debug_left(dg, 5000) == 0);
	rg_diag_set_debug(dg, 5000, 10); rg_diag_clear(dg);
	CHECK(dg.count == 0 && dg.received == 0 && rg_diag_debug_left(dg, 5000) == 600);   // clearing keeps debug mode
	std::printf(fails ? "rain gauge: %d of %d checks FAILED\n" : "rain gauge: all %d checks passed\n", fails ? fails : checks, checks);
	return fails ? 1 : 0;
}
