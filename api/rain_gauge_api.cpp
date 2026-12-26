/* ViriDrop: optional rain gauge (see services/rain_gauge.h).
 *
 *   /jrg?pw=x  -> {"en":1,"listen":1,"paired":1,"mac":"AA:BB:..","pairing":0,"now":T,"seen":T,"online":1,
 *                  "temp":2275|null,"vbat":4012,"rssi":-61,"flags":0,"fw":1,"tip_um":508,"int":900,
 *                  "rain":{"today":12,"h24":30,"d7":145},           (hundredths of an inch)
 *                  "hourly":[...48 tip counts, oldest first...],
 *                  "skip":{"on":1,"in":25,"h":24,"last":T},"lifetime":1234,"reports":56,
 *                  "link":{"tx":19,"ack":-58,"wake":2,"awake":180,"tries":1,"ext":1,      (last report; 122+)
 *                          "n":40,"rep":1,"miss":0,"rmin":-72,"ravg":-63,"rmax":-58,"fails":0,"rescans":1},
 *                  "dbg":{"left":840,"on":1,"asked":T}}       left = s of debug mode the controller asks for;
 *                                                             on = the gauge's last report said it is in debug mode
 *   /jrl?pw=x  -> {"now":T,"log":[[t,seq,tips,rssi,ack,tx,wake,tries,awake_ms,vbat,temp|null,flags,xflags,fails,rescans],...]}
 *                  newest first, up to 50 reports since the controller started (RAM only; 122+)
 *   /crg?pw=x&en=1          turn the rain gauge option on (0 = off; history and pairing are kept)
 *        &pair=1            open pairing for 3 minutes (0 = close)
 *        &unpair=1          forget the paired gauge
 *        &int=900           gauge's dry-weather report interval, 60..3600 s
 *        &skon=1&skin=25&skh=24   measured rain -> rain delay: on/off, amount in 1/100 in (5..500), hours (1..96)
 *        &clear=1           clear the rain history
 *        &dbg=15            debug mode for 15 minutes (1..60; 0 = off): the gauge reports every 30 s (122+)
 *        &dclr=1            clear the report log and link counters (122+)
 *   /jcg?pw=x  -> {"now":T,"chg":[{"mac":"AA:..","name":"Bench","seen":T,"online":1,"state":1,"flags":0,"vbat":3920,
 *                  "ma":980,"mah":1240,"el":4560,"rest":0,"temp":2450|null,"ip":"192.168.1.50","rssi":-48,"fw":1},...]}
 *                  smart chargers heard since the controller started (state: 0 no battery, 1 charging, 2 full,
 *                  3 idle, 4 too hot; online = heard in the last 60 s; RAM only; 122+)
 * Reading is allowed for guests with view access; changing is the owner's.
 */
#include "handler_context.h"
#include "handlers.h"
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
} // namespace

void server_json_rain_gauge(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	const RainGaugeStore& s = rain_gauge_store();
	const uint32_t now = (uint32_t)os.now_tz();
	const bool online = s.paired && s.last_seen && now - s.last_seen <= (uint32_t)s.interval_s * 3 + 120;
	begin_response(res);
	print_header(OTF_PARAMS);
	bfill.emit_p(PSTR("{\"en\":$D,\"listen\":$D,\"paired\":$D,\"mac\":\"$X:$X:$X:$X:$X:$X\",\"pairing\":$L,\"now\":$L,\"seen\":$L,\"online\":$D,"),
		s.enabled, rain_gauge_listening() ? 1 : 0, s.paired, s.mac[0], s.mac[1], s.mac[2], s.mac[3], s.mac[4], s.mac[5],
		rain_gauge_pairing_left(), now, s.last_seen, online ? 1 : 0);
	if (s.temp_c100 == VDRG_TEMP_NONE || !s.last_seen) bfill.emit_p(PSTR("\"temp\":null,"));
	else bfill.emit_p(PSTR("\"temp\":$D,"), (int)s.temp_c100);
	bfill.emit_p(PSTR("\"vbat\":$D,\"rssi\":$D,\"flags\":$D,\"fw\":$D,\"tip_um\":$D,\"int\":$D,"),
		s.vbat_mv, (int)s.rssi, s.flags, s.fw, s.tip_um, s.interval_s);
	bfill.emit_p(PSTR("\"rain\":{\"today\":$L,\"h24\":$L,\"d7\":$L},\"hourly\":["),
		rg_x100(s, rg_tips_today(s, now)), rg_x100(s, rg_tips_last_hours(s, now, 24)), rg_x100(s, rg_tips_last_hours(s, now, 168)));
	for (int i = 47; i >= 0; i--) {
		const uint32_t t = now >= (uint32_t)i * 3600 ? now - (uint32_t)i * 3600 : 0;
		const uint32_t tips = t ? rg_tips_last_hours(s, t, 1) : 0;
		bfill.emit_p(i ? PSTR("$L,") : PSTR("$L"), tips);
	}
	bfill.emit_p(PSTR("],\"skip\":{\"on\":$D,\"in\":$D,\"h\":$D,\"last\":$L},\"lifetime\":$L,\"reports\":$D,"),
		s.skip_on, s.skip_x100, s.skip_hours, s.last_delay_set, s.lifetime_tips, s.reports);
	const RgDiag& d = rain_gauge_diag();
	RgLogEntry z = {};
	const RgLogEntry& e = d.count ? rg_diag_get(d, 0) : z;
	const int ravg = d.rssi_n ? (int)((d.rssi_sum - (int32_t)d.rssi_n / 2) / (int32_t)d.rssi_n) : 0;
	bfill.emit_p(PSTR("\"link\":{\"tx\":$D,\"ack\":$D,\"wake\":$D,\"awake\":$D,\"tries\":$D,\"ext\":$D,"),
		(int)e.tx_dbm, (int)e.ack_rssi, e.wake, e.awake_ms, e.tries, e.ext);
	bfill.emit_p(PSTR("\"n\":$L,\"rep\":$L,\"miss\":$L,\"rmin\":$D,\"ravg\":$D,\"rmax\":$D,\"fails\":$D,\"rescans\":$D},"),
		d.received, d.repeats, d.missed, (int)d.rssi_min, ravg, (int)d.rssi_max, e.fails, e.rescans);
	bfill.emit_p(PSTR("\"dbg\":{\"left\":$L,\"on\":$D,\"asked\":$L}}"),
		rg_diag_debug_left(d, now), (d.count && (e.xflags & VDRG_X_DEBUG)) ? 1 : 0, d.debug_asked);
	handle_return(HTML_OK);
}

void server_json_rain_gauge_log(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	const RgDiag& d = rain_gauge_diag();
	begin_response(res);
	print_header(OTF_PARAMS);
	bfill.emit_p(PSTR("{\"now\":$L,\"log\":["), (uint32_t)os.now_tz());
	for (uint8_t i = 0; i < d.count; i++) {
		const RgLogEntry& e = rg_diag_get(d, i);
		bfill.emit_p(PSTR("$S[$L,$D,$L,$D,$D,$D,$D,$D,$D,$D,"), i ? "," : "", e.t, e.seq, e.tips, (int)e.rssi, (int)e.ack_rssi,
			(int)e.tx_dbm, e.wake, e.tries, e.awake_ms, e.vbat_mv);
		if (e.temp_c100 == VDRG_TEMP_NONE) bfill.emit_p(PSTR("null,"));
		else bfill.emit_p(PSTR("$D,"), (int)e.temp_c100);
		bfill.emit_p(PSTR("$D,$D,$D,$D]"), e.flags, e.xflags, e.fails, e.rescans);
	}
	bfill.emit_p(PSTR("]}"));
	handle_return(HTML_OK);
}

void server_change_rain_gauge(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	long v;
	bool any = false;
	if (get_long(req, "en", v)) { rain_gauge_set_enabled(v != 0); any = true; }
	if (get_long(req, "unpair", v) && v) { rain_gauge_unpair(); any = true; }
	if (get_long(req, "pair", v)) {
		if (v && !rain_gauge_store().enabled) handle_return(HTML_NOT_PERMITTED);   // turn the option on first
		rain_gauge_open_pairing(v != 0); any = true;
	}
	if (get_long(req, "int", v)) { if (!rain_gauge_set_interval((uint32_t)v)) handle_return(HTML_DATA_OUTOFBOUND); any = true; }
	long on, amount, hours;
	const RainGaugeStore& s = rain_gauge_store();
	const bool has_on = get_long(req, "skon", on), has_in = get_long(req, "skin", amount), has_h = get_long(req, "skh", hours);
	if (has_on || has_in || has_h) {
		if (!rain_gauge_set_skip(has_on ? on != 0 : s.skip_on, has_in ? (uint32_t)amount : s.skip_x100, has_h ? (uint32_t)hours : s.skip_hours))
			handle_return(HTML_DATA_OUTOFBOUND);
		any = true;
	}
	if (get_long(req, "clear", v) && v) { rain_gauge_clear_history(); any = true; }
	if (get_long(req, "dbg", v)) {
		if (v < 0 || v > 60) handle_return(HTML_DATA_OUTOFBOUND);
		if (v && !rain_gauge_store().paired) handle_return(HTML_NOT_PERMITTED);    // no gauge to put in debug mode
		rain_gauge_set_debug((uint32_t)v); any = true;
	}
	if (get_long(req, "dclr", v) && v) { rain_gauge_clear_diag(); any = true; }
	if (!any) handle_return(HTML_DATA_MISSING);
	handle_return(HTML_SUCCESS);
}

void server_json_chargers(OTF_PARAMS_DEF) {
	if (!process_password(OTF_PARAMS)) return;
	const uint32_t now = (uint32_t)os.now_tz();
	const RgCharger* c = rain_gauge_chargers();
	begin_response(res);
	print_header(OTF_PARAMS);
	bfill.emit_p(PSTR("{\"now\":$L,\"chg\":["), now);
	bool first = true;
	for (int i = 0; i < RG_MAX_CHARGERS; i++) {
		const RgCharger& x = c[i];
		if (!x.used) continue;
		const bool online = now - x.seen <= 60;
		const uint8_t* ip = (const uint8_t*)&x.ip;
		bfill.emit_p(PSTR("$S{\"mac\":\"$X:$X:$X:$X:$X:$X\",\"name\":\"$S\",\"seen\":$L,\"online\":$D,\"state\":$D,\"flags\":$D,"),
			first ? "" : ",", x.mac[0], x.mac[1], x.mac[2], x.mac[3], x.mac[4], x.mac[5], x.name, x.seen, online ? 1 : 0, x.state, x.flags);
		bfill.emit_p(PSTR("\"vbat\":$D,\"ma\":$D,\"mah\":$D,\"el\":$L,\"rest\":$D,"), x.vbat_mv, x.ichg_ma, x.mah, x.elapsed_s, x.rest_mv);
		if (x.temp_c100 == VDRG_TEMP_NONE) bfill.emit_p(PSTR("\"temp\":null,"));
		else bfill.emit_p(PSTR("\"temp\":$D,"), (int)x.temp_c100);
		bfill.emit_p(PSTR("\"ip\":\"$D.$D.$D.$D\",\"rssi\":$D,\"fw\":$D}"), ip[0], ip[1], ip[2], ip[3], (int)x.rssi, x.fw);
		first = false;
	}
	bfill.emit_p(PSTR("]}"));
	handle_return(HTML_OK);
}
