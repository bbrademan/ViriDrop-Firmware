// ViriDrop board: fills the optional OLED from the controller's state (drawing is in viridrop_display.cpp).
#include "viridrop_screen.h"
#include "../OpenSprinkler.h"  // brings defines.h (USE_DISPLAY) on every platform

#if defined(ARDUINO) && defined(USE_DISPLAY)
#include <string.h>
#include <WiFi.h>
#include "../core/program.h"
#include "../api/handler_context.h"
#include "viridrop_display.h"
#include "rain_gauge.h"

extern ProgramData pd;
extern String get_ap_ssid();

static uint32_t hold_until = 0;  // millis() until which a message or the info page stays up
static bool holding = false;     // a message is up (until cleared, or until hold_until if set)
static bool hold_timed = false;

static const char DAYS[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char MONTHS[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static void show() { os.lcd.display(); }

static void restore_text_mode() {
	// The rest of the firmware draws with the fixed-width font, left-aligned.
	os.lcd.setFont(Monospaced_plain_13);
	os.lcd.setTextAlignment(TEXT_ALIGN_LEFT);
	os.lcd.setColor(WHITE);
}

static void fmt_clock(char *buf, size_t n, time_os_t t, bool with_ampm) {
	int h = hour(t) % 12;
	if (!h) h = 12;
	if (with_ampm) snprintf(buf, n, "%d:%02d %s", h, minute(t), hour(t) < 12 ? "AM" : "PM");
	else snprintf(buf, n, "%d:%02d", h, minute(t));
}

static void fmt_left(char *buf, size_t n, uint32_t secs) {
	if (secs >= 3600) snprintf(buf, n, "%lu:%02lu:%02lu", (unsigned long)(secs / 3600), (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60));
	else snprintf(buf, n, "%lu:%02lu", (unsigned long)(secs / 60), (unsigned long)(secs % 60));
}

static bool is_master(unsigned char sid) {
	for (unsigned char m = 0; m < NUM_MASTER_ZONES; m++)
		if (os.masters[m][MASOPT_SID] == sid + 1) return true;
	return false;
}

static bool is_default_name(const char *name) {
	// "S01" … "S017" as set at the factory: nothing worth repeating under "Zone 3".
	if (name[0] != 'S') return !name[0];
	for (const char *p = name + 1; *p; p++) if (*p < '0' || *p > '9') return false;
	return true;
}

static uint32_t seconds_left(unsigned char sid, time_os_t now) {
	const unsigned char qid = pd.station_qid[sid];
	if (qid >= pd.nqueue) return 0;
	const RuntimeQueueStruct *q = pd.queue + qid;
	const time_os_t end = q->st + q->dur;
	if (!q->st || now < q->st) return q->dur;
	return now < end ? (uint32_t)(end - now) : 0;
}

static bool sta_connected() {
	return useEth || (WiFi.status() == WL_CONNECTED && WiFi.localIP());
}

/** Why Wi-Fi isn't connected, in a few words (the footer and the info page). */
static void wifi_problem(char *buf, size_t n) {
	switch (WiFi.status()) {
	case WL_NO_SSID_AVAIL: snprintf(buf, n, "Can't find %s", os.wifi_ssid.c_str()); break;
	case WL_CONNECT_FAILED: snprintf(buf, n, "Wi-Fi password wrong?"); break;
	default: snprintf(buf, n, "Connecting to %s...", os.wifi_ssid.c_str()); break;
	}
}

static void fill(VdScreen &s, time_os_t now) {
	memset(&s, 0, sizeof(s));
	snprintf(s.date, sizeof(s.date), "%s, %s %d", DAYS[(weekday(now) + 6) % 7], MONTHS[(month(now) + 11) % 12], day(now));
	int h = hour(now) % 12;
	snprintf(s.clock, sizeof(s.clock), "%d:%02d", h ? h : 12, minute(now));
	strcpy(s.ampm, hour(now) < 12 ? "AM" : "PM");

	const bool setup = os.get_wifi_mode() == OS_WIFI_MODE_AP;
	const bool online = sta_connected();
	if (setup) s.bars = -1;
	else if (!online) s.bars = 0;
	else if (useEth) s.bars = 4;
	else {
		const int rssi = WiFi.RSSI();
		s.bars = rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1;
	}

	// Zone strip, and what is watering.
	const unsigned char n = os.nstations < VD_MAX_ZONES ? os.nstations : VD_MAX_ZONES;
	s.nzones = n;
	int running = -1;
	uint8_t others = 0;
	for (unsigned char sid = 0; sid < n; sid++) {
		const bool disabled = (os.attrib_dis[sid >> 3] >> (sid & 7)) & 1;
		const bool on = os.is_running(sid);
		const bool waiting = !on && pd.station_qid[sid] < pd.nqueue;
		if (is_master(sid)) { s.zone[sid] = on ? VD_ZONE_MASTER_ON : VD_ZONE_MASTER_OFF; continue; }
		s.zone[sid] = on ? VD_ZONE_ON : waiting ? VD_ZONE_WAITING : disabled ? VD_ZONE_HIDDEN : VD_ZONE_OFF;
		if (on && running < 0) running = sid;
		else if (on || waiting) others++;
	}
	// Zones past the strip (never on ViriDrop 16, but count them anyway).
	for (unsigned char sid = n; sid < os.nstations; sid++)
		if (!is_master(sid) && (os.is_running(sid) || pd.station_qid[sid] < pd.nqueue)) others++;

	// Footer defaults.
	if (setup) {
		snprintf(s.foot_left, sizeof(s.foot_left), "Then open %s", WiFi.softAPIP().toString().c_str());
	} else if (online) {
		snprintf(s.foot_left, sizeof(s.foot_left), "%s", (useEth ? String("wired") : WiFi.localIP().toString()).c_str());
		snprintf(s.foot_right, sizeof(s.foot_right), "Water %d%%", (int)os.iopts[IOPT_WATER_PERCENTAGE]);
	} else {
		wifi_problem(s.foot_left, sizeof(s.foot_left));
	}

	// Main area, most important first.
	if (setup) {
		strcpy(s.title, "Wi-Fi setup");
		snprintf(s.detail, sizeof(s.detail), "Join %s", get_ap_ssid().c_str());
	} else if (rain_gauge_pairing_left()) {
		// The owner pressed Pair in the app: say what to do at the gauge.
		strcpy(s.title, "Pairing");
		fmt_left(s.title_right, sizeof(s.title_right), rain_gauge_pairing_left());
		strcpy(s.detail, "Rain gauge: press its RST");
	} else if (os.status.overcurrent_sid) {
		s.alert = true;
		if (os.status.overcurrent_sid == 255) strcpy(s.title, "Power fault");
		else snprintf(s.title, sizeof(s.title), "Zone %d fault", (int)os.status.overcurrent_sid);
		strcpy(s.detail, os.status.overcurrent_sid == 255 ? "Too much current" : "Check valve and wiring");
		strcpy(s.foot_left, "Then clear it in the app");
		s.foot_right[0] = 0;
	} else if (!os.status.enabled) {
		strcpy(s.title, "Watering off");
		strcpy(s.detail, "Turn it on in the app");
	} else if (running >= 0) {
		snprintf(s.title, sizeof(s.title), "Zone %d", running + 1);
		fmt_left(s.title_right, sizeof(s.title_right), seconds_left(running, now));
		static char name[STATION_NAME_SIZE + 1];
		static int name_sid = -1;
		static uint32_t name_at = 0;
		if (running != name_sid || millis() - name_at > 30000) {
			os.get_station_name(running, name);
			name_sid = running;
			name_at = millis();
		}
		if (!is_default_name(name)) snprintf(s.detail, sizeof(s.detail), "%s", name);
		if (others) snprintf(s.detail_right, sizeof(s.detail_right), "+%d more", (int)others);
		if (os.status.has_curr_sense && online) snprintf(s.foot_left, sizeof(s.foot_left), "%u mA", (unsigned)os.read_current(true));
	} else if (os.status.pause_state) {
		strcpy(s.title, "Paused");
		if (others) snprintf(s.detail, sizeof(s.detail), "%d zone%s waiting", (int)others, others == 1 ? "" : "s");
	} else if (os.status.rain_delayed) {
		strcpy(s.title, "Rain delay");
		const time_os_t until = os.nvdata.rd_stop_time;
		char clock[12];
		fmt_clock(clock, sizeof(clock), until, true);
		if (until - now < 86400 && day(until) == day(now)) snprintf(s.detail, sizeof(s.detail), "Until %s", clock);
		else snprintf(s.detail, sizeof(s.detail), "Until %s %s", DAYS[(weekday(until) + 6) % 7], clock);
	} else if (others) {
		strcpy(s.title, "Starting soon");
		snprintf(s.detail, sizeof(s.detail), "%d zone%s waiting", (int)others, others == 1 ? "" : "s");
	} else {
		// Sensors that hold watering back (programs set to obey them skip while active).
		const unsigned char t1 = os.iopts[IOPT_SENSOR1_TYPE], t2 = os.iopts[IOPT_SENSOR2_TYPE];
		const bool rain = (t1 == SENSOR_TYPE_RAIN && os.sn_sensors[0].active) || (t2 == SENSOR_TYPE_RAIN && os.sn_sensors[1].active);
		const bool soil = (t1 == SENSOR_TYPE_SOIL && os.sn_sensors[0].active) || (t2 == SENSOR_TYPE_SOIL && os.sn_sensors[1].active);
		if (rain || soil) {
			strcpy(s.title, rain ? "Rain sensor wet" : "Soil is wet");
			strcpy(s.detail, "Watering on hold");
		}
	}
}

void viridrop_screen_update(time_os_t now) {
	if (!os.lcd.present) return;
	// Rain gauge pairing result: show it for 15 s (over anything else that is up).
	switch (rain_gauge_take_event()) {
		case RG_EVENT_PAIRED: {
			const RainGaugeStore &g = rain_gauge_store();
			char l1[32];
			snprintf(l1, sizeof(l1), "Rain gauge, signal %d dBm", (int)g.rssi);
			viridrop_screen_message(l1, "Paired", 15000);
			return;
		}
		case RG_EVENT_PAIR_TIMEOUT:
			viridrop_screen_message("No rain gauge heard", "Try again", 15000);
			return;
		default: break;
	}
	if (holding) {
		if (!hold_timed || (int32_t)(millis() - hold_until) < 0) return;
		holding = false;
	}
	VdScreen s;
	fill(s, now);
	vd_render(os.lcd, s);
	show();
	restore_text_mode();
}

void viridrop_screen_message(const char *line1, const char *line2, uint32_t ms) {
	if (!os.lcd.present) return;
	holding = true;
	hold_timed = ms > 0;
	hold_until = millis() + ms;
	vd_render_message(os.lcd, line1, line2);
	show();
	restore_text_mode();
}

void viridrop_screen_info(uint32_t ms) {
	if (!os.lcd.present) return;
	char l[5][40];
	snprintf(l[0], sizeof(l[0]), "ViriDrop %d.%d.%d(%d)", OS_FW_VERSION / 100, (OS_FW_VERSION / 10) % 10, OS_FW_VERSION % 10, OS_FW_MINOR);
	if (os.get_wifi_mode() == OS_WIFI_MODE_AP) {
		snprintf(l[1], sizeof(l[1]), "Setup: %s", get_ap_ssid().c_str());
		snprintf(l[2], sizeof(l[2]), "Open %s", WiFi.softAPIP().toString().c_str());
	} else if (sta_connected()) {
		snprintf(l[1], sizeof(l[1]), "IP %s", useEth ? "(wired)" : WiFi.localIP().toString().c_str());
		if (useEth) snprintf(l[2], sizeof(l[2]), "Wired network");
		else snprintf(l[2], sizeof(l[2]), "%s ch %d %d dBm", WiFi.SSID().c_str(), (int)WiFi.channel(), (int)WiFi.RSSI());
	} else {
		snprintf(l[1], sizeof(l[1]), "Not connected");
		wifi_problem(l[2], sizeof(l[2]));
	}
	const char *remote = "off";
	if (otf) switch (otf->getCloudStatus()) {
		case OTF::CONNECTED: remote = "on"; break;
		case OTF::NOT_ENABLED: remote = "off"; break;
		default: remote = "connecting"; break;
	}
	snprintf(l[3], sizeof(l[3]), "Remote access: %s", remote);
	unsigned char mac[6] = {0};
	os.load_hardware_mac(mac, useEth);
	snprintf(l[4], sizeof(l[4]), "ID %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	const char *lines[5] = {l[0], l[1], l[2], l[3], l[4]};
	holding = true;
	hold_timed = true;
	hold_until = millis() + ms;
	vd_render_lines(os.lcd, lines, 5);
	show();
	restore_text_mode();
}

void viridrop_screen_clear() {
	holding = false;
}

#else
void viridrop_screen_update(time_os_t) {}
void viridrop_screen_message(const char *, const char *, uint32_t) {}
void viridrop_screen_info(uint32_t) {}
void viridrop_screen_clear() {}
#endif
