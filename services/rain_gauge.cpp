#include "services/rain_gauge.h"
#include "services/weather_station.h"
#include "services/vdrg_protocol.h"
#include "storage/files.h"
#include "OpenSprinkler.h"
#include "platform/clock.h"

#include <string.h>

extern OpenSprinkler os;

#if defined(ESP32)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#endif

namespace {

RainGaugeStore g;
RgDiag d;
bool g_loaded = false;
bool g_dirty = false;
uint32_t g_last_save_ms = 0;
uint32_t g_pair_until_ms = 0;       // 0 = pairing closed
uint8_t g_event = RG_EVENT_NONE;     // for the display: paired, or the pairing window ran out
RgCharger g_chg[RG_MAX_CHARGERS];

void load() {
	rg_store_init(g);
	rg_diag_init(d);
	RainGaugeStore t;
	if (file_exists(RAIN_GAUGE_FILENAME) && file_read_block(RAIN_GAUGE_FILENAME, &t, 0, sizeof t) &&
	    t.magic == RG_STORE_MAGIC && t.version == RG_STORE_VER) {
		g = t;
	}
	g_loaded = true;
}

void save_now() {
	if (!file_exists(RAIN_GAUGE_FILENAME)) {
		os_file_type f = file_open(RAIN_GAUGE_FILENAME, FileOpenMode::WriteTruncate);
		if (f) file_close(f);
	}
	if (file_write_block(RAIN_GAUGE_FILENAME, &g, 0, sizeof g)) g_dirty = false;
	g_last_save_ms = monotonic_millis();
}

void ensure_loaded() { if (!g_loaded) load(); }

bool pairing_open() {
	return g_pair_until_ms && (int32_t)(g_pair_until_ms - monotonic_millis()) > 0;
}

#if defined(ESP32)
// ---- ESP-NOW: messages arrive on the Wi-Fi task; queue them for the main loop ----
struct RxMsg { uint8_t mac[6]; int8_t rssi; uint8_t len; uint8_t data[48]; };
RxMsg q[4];
volatile uint8_t q_head = 0, q_tail = 0;
portMUX_TYPE q_mux = portMUX_INITIALIZER_UNLOCKED;
bool now_up = false;
uint16_t g_seq = 0;

void on_recv(const esp_now_recv_info_t* info, const uint8_t* d, int n) {
	if (n < (int)sizeof(vdrg_hdr_t) || n > (int)sizeof(RxMsg::data)) return;
	const vdrg_hdr_t* h = (const vdrg_hdr_t*)d;
	if (h->magic != VDRG_MAGIC || h->version != VDRG_VERSION) return;
	portENTER_CRITICAL(&q_mux);
	uint8_t next = (uint8_t)((q_head + 1) % 4);
	if (next != q_tail) {
		RxMsg& m = q[q_head];
		memcpy(m.mac, info->src_addr, 6);
		m.rssi = info->rx_ctrl ? (int8_t)info->rx_ctrl->rssi : 0;
		m.len = (uint8_t)n;
		memcpy(m.data, d, n);
		q_head = next;
	}
	portEXIT_CRITICAL(&q_mux);
}

bool pop(RxMsg& out) {
	bool got = false;
	portENTER_CRITICAL(&q_mux);
	if (q_tail != q_head) { out = q[q_tail]; q_tail = (uint8_t)((q_tail + 1) % 4); got = true; }
	portEXIT_CRITICAL(&q_mux);
	return got;
}

void radio_up() {
	if (esp_now_init() != ESP_OK) return;
	esp_now_register_recv_cb(on_recv);
	now_up = true;
}

void radio_down() {
	esp_now_unregister_recv_cb();
	esp_now_deinit();
	now_up = false;
}

void send_to(const uint8_t* mac, const void* d, size_t n) {
	if (!esp_now_is_peer_exist(mac)) {
		esp_now_peer_info_t p = {};
		memcpy(p.peer_addr, mac, 6);
		p.channel = 0;              // the channel Wi-Fi is on
		p.ifidx = WIFI_IF_STA;
		p.encrypt = false;
		if (esp_now_add_peer(&p) != ESP_OK) return;
	}
	esp_now_send(mac, (const uint8_t*)d, n);
}

void fill_hdr(vdrg_hdr_t& h, uint8_t type) { h.magic = VDRG_MAGIC; h.version = VDRG_VERSION; h.type = type; h.seq = ++g_seq; }

// Take this gauge as ours (from its HELLO, or from a report while pairing is open).
void pair_with(const RxMsg& m, uint8_t fw, uint16_t tip_um) {
	memcpy(g.mac, m.mac, 6);
	g.paired = 1;
	g.reports = 0;
	g.gauge_total = 0;
	g.gauge_boot = 0;
	if (tip_um >= 100 && tip_um <= 2000) g.tip_um = tip_um;
	g.fw = fw;
	g.rssi = m.rssi;
	rg_diag_clear(d);                                // a new gauge: start its log afresh
	g_pair_until_ms = 0;                             // one gauge per pairing
	g_event = RG_EVENT_PAIRED;
	g_dirty = true;
	save_now();
}

static_assert(sizeof(vdrg_chg_status_t) <= sizeof(RxMsg::data), "charger status must fit the receive queue");
static_assert(sizeof(vdrg_wx_report_t) <= sizeof(RxMsg::data), "weather report must fit the receive queue");

// A smart charger's status: remember it (by MAC; the oldest slot is reused) and say we heard it.
void handle_charger(const RxMsg& m) {
	const vdrg_chg_status_t* c = (const vdrg_chg_status_t*)m.data;
	RgCharger* slot = nullptr;
	for (auto& x : g_chg) if (x.used && memcmp(x.mac, m.mac, 6) == 0) { slot = &x; break; }
	if (!slot) for (auto& x : g_chg) if (!x.used) { slot = &x; break; }
	if (!slot) { slot = &g_chg[0]; for (auto& x : g_chg) if (x.seen < slot->seen) slot = &x; }
	memcpy(slot->mac, m.mac, 6);
	slot->used = 1;
	slot->rssi = m.rssi;
	slot->seen = (uint32_t)os.now_tz();
	slot->fw = c->fw; slot->state = c->state; slot->flags = c->flags;
	slot->vbat_mv = c->vbat_mv; slot->ichg_ma = c->ichg_ma; slot->mah = c->mah; slot->rest_mv = c->rest_mv;
	slot->elapsed_s = c->elapsed_s; slot->temp_c100 = c->temp_c100; slot->ip = c->ip;
	memcpy(slot->name, c->name, 12); slot->name[12] = 0;
	for (int i = 0; i < 12 && slot->name[i]; i++)                      // keep it JSON-safe
		if (slot->name[i] < 32 || slot->name[i] == '"' || slot->name[i] == '\\' || (uint8_t)slot->name[i] > 126) slot->name[i] = '_';
	vdrg_chg_ack_t a = {};
	fill_hdr(a.h, VDRG_CHG_ACK);
	a.channel = (uint8_t)WiFi.channel();
	send_to(m.mac, &a, sizeof a);
}

void handle(const RxMsg& m) {
	const vdrg_hdr_t* h = (const vdrg_hdr_t*)m.data;
	if (h->type == VDRG_CHG_STATUS) {
		if (m.len >= sizeof(vdrg_chg_status_t)) handle_charger(m);
		return;
	}
	if (h->type == VDRG_WX_REPORT) {                   // weather bridge (services/weather_station.cpp)
		if (weather_station_on_report(m.mac, m.rssi, m.data, m.len)) {
			vdrg_wx_ack_t a = {};
			fill_hdr(a.h, VDRG_WX_ACK);
			a.channel = (uint8_t)WiFi.channel();
			send_to(m.mac, &a, sizeof a);
		}
		return;
	}
	const bool is_paired_gauge = g.paired && memcmp(m.mac, g.mac, 6) == 0;
	if (h->type == VDRG_HELLO && m.len >= sizeof(vdrg_hello_t)) {
		if (!is_paired_gauge) {
			if (!pairing_open()) return;                    // a stranger, and pairing is closed: stay quiet
			const vdrg_hello_t* hello = (const vdrg_hello_t*)m.data;
			pair_with(m, hello->fw, hello->tip_um);
		}
		vdrg_hello_reply_t r = {};
		fill_hdr(r.h, VDRG_HELLO_REPLY);
		r.accepted = 1;
		r.channel = (uint8_t)WiFi.channel();
		send_to(m.mac, &r, sizeof r);
		return;
	}
	if (h->type == VDRG_REPORT && m.len >= sizeof(vdrg_report_t) && !is_paired_gauge && pairing_open()) {
		// A gauge that still thinks it is paired (to this controller, which forgot it) only sends
		// reports, never HELLO. While pairing is open, take it from its report.
		const vdrg_report_t* rp = (const vdrg_report_t*)m.data;
		pair_with(m, rp->fw, rp->tip_um);
	}
	if (h->type == VDRG_REPORT && m.len >= sizeof(vdrg_report_t) && g.paired && memcmp(m.mac, g.mac, 6) == 0) {
		const vdrg_report_t* rp = (const vdrg_report_t*)m.data;
		const uint32_t now = (uint32_t)os.now_tz();
		if (rp->tip_um >= 100 && rp->tip_um <= 2000) g.tip_um = rp->tip_um;
		rg_apply_report(g, now, rp->tips_total, rp->boot_count, (rp->flags & VDRG_F_COLD_BOOT) != 0);
		g.temp_c100 = rp->temp_c100;
		g.vbat_mv = rp->vbat_mv;
		g.rssi = m.rssi;
		g.flags = rp->flags;
		g.fw = rp->fw;
		g_dirty = true;
		// diagnostics log (the extension comes from gauge firmware 2 and later)
		RgLogEntry e = {};
		e.t = now; e.tips = rp->tips_total; e.seq = rp->h.seq; e.vbat_mv = rp->vbat_mv; e.temp_c100 = rp->temp_c100;
		e.rssi = m.rssi; e.tx_dbm = rp->tx_dbm; e.flags = rp->flags; e.interval_s = rp->interval_s;
		if (m.len >= sizeof(vdrg_report2_t)) {
			const vdrg_report2_t* r2 = (const vdrg_report2_t*)m.data;
			e.ext = 1; e.wake = r2->x.wake; e.tries = r2->x.tries; e.ack_rssi = r2->x.ack_rssi; e.xflags = r2->x.xflags;
			e.awake_ms = r2->x.awake_ms; e.fails = r2->x.fails; e.rescans = r2->x.rescans;
		}
		rg_diag_add(d, e);
		// measured rain -> rain delay (only when the owner turned that on)
		const uint32_t until = rg_rain_delay_until(g, now, os.nvdata.rd_stop_time);
		if (until) {
			os.nvdata.rd_stop_time = until;               // the main loop starts the delay and logs it
			if (os.status.rain_delayed) os.nvdata_save();
			g.last_delay_set = now;
		}
		vdrg_report_ack2_t a = {};
		fill_hdr(a.a.h, VDRG_REPORT_ACK);
		a.a.interval_s = (rp->interval_s != g.interval_s) ? g.interval_s : 0;
		a.x.debug_s = (uint16_t)rg_diag_debug_left(d, now);   // 0 = off; old gauges ignore the extension
		a.x.dflags = VDRG_D_VALID;
		send_to(m.mac, &a, sizeof a);
	}
}
#endif

} // namespace

void rain_gauge_loop() {
	ensure_loaded();
#if defined(ESP32)
	// The listener runs for the rain gauge or the weather station (chargers are heard whenever it runs).
	const bool want = (g.enabled || weather_station_enabled()) && !useEth && WiFi.status() == WL_CONNECTED;
	if (want && !now_up) radio_up();
	else if (!want && now_up) radio_down();
	RxMsg m;
	while (now_up && pop(m)) handle(m);
#endif
	if (g_pair_until_ms && !pairing_open()) { g_pair_until_ms = 0; g_event = RG_EVENT_PAIR_TIMEOUT; }
	// save rain promptly (a minute at most), other changes within ten minutes
	if (g_dirty && monotonic_millis() - g_last_save_ms > 60000UL) save_now();
}

const RainGaugeStore& rain_gauge_store() { ensure_loaded(); return g; }

const RgCharger* rain_gauge_chargers() { return g_chg; }

const RgDiag& rain_gauge_diag() { ensure_loaded(); return d; }

void rain_gauge_set_debug(uint32_t minutes) { ensure_loaded(); rg_diag_set_debug(d, (uint32_t)os.now_tz(), minutes); }

void rain_gauge_clear_diag() { ensure_loaded(); rg_diag_clear(d); }

uint8_t rain_gauge_take_event() {
	const uint8_t e = g_event;
	g_event = RG_EVENT_NONE;
	return e;
}

uint32_t rain_gauge_pairing_left() {
	if (!pairing_open()) return 0;
	return (g_pair_until_ms - monotonic_millis() + 999) / 1000;
}

bool rain_gauge_listening() {
#if defined(ESP32)
	return now_up;
#else
	return false;
#endif
}

bool rain_gauge_set_enabled(bool on) {
	ensure_loaded();
	g.enabled = on ? 1 : 0;
	if (!on) g_pair_until_ms = 0;
	save_now();
	return true;
}

void rain_gauge_open_pairing(bool open) {
	ensure_loaded();
	g_pair_until_ms = open ? (monotonic_millis() + 180000UL) | 1 : 0;
}

void rain_gauge_unpair() {
	ensure_loaded();
	g.paired = 0;
	memset(g.mac, 0, sizeof g.mac);
	g.reports = 0;
	rg_diag_init(d);
	save_now();
}

bool rain_gauge_set_interval(uint32_t seconds) {
	if (seconds < 60 || seconds > 3600) return false;
	ensure_loaded();
	g.interval_s = (uint16_t)seconds;
	save_now();
	return true;
}

bool rain_gauge_set_skip(bool on, uint32_t x100, uint32_t hours) {
	if (x100 < 5 || x100 > 500 || hours < 1 || hours > 96) return false;
	ensure_loaded();
	g.skip_on = on ? 1 : 0;
	g.skip_x100 = (uint16_t)x100;
	g.skip_hours = (uint8_t)hours;
	save_now();
	return true;
}

void rain_gauge_clear_history() {
	ensure_loaded();
	memset(g.hourly, 0, sizeof g.hourly);
	g.newest_hour = 0;
	g.lifetime_tips = 0;
	save_now();
}
