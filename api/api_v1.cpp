/* ViriDrop API v1 (see api/api_v1.h and docs/api-v1.md).
 *
 * Built in steps: step 1 (reading: /, status, zones, programs, devices), step 2 (actions: run and stop
 * zones, run several, run and enable programs, stop all, rain delay, pause, controller on/off) and
 * step 3 (integration tokens: their own 4 slots in the guest table, /tokens) and step 4 (/history, and
 * the status and device reports on MQTT).
 *
 * The actions reuse the same command code as the OpenSprinkler commands (api/commands.cpp), so the
 * two APIs always behave the same. */
#include "api/api_v1.h"
#include "api/api_v1_util.h"
#include "api/commands.h"
#include "api/handler_context.h"

#include "core/scheduler.h"
#include "platform/clock.h"
#include "services/guests.h"
#include "services/rain_gauge.h"
#include "services/weather_station.h"
#include "services/vdrg_protocol.h"
#include "services/weather.h"
#include "services/mqtt.h"
#include "storage/sprinkler_log.h"
#include "external/ArduinoJson.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using v1::Path;

enum Level : uint8_t { L_OPEN = 0, L_VIEW = GUEST_VIEW, L_RUN = GUEST_OPERATE, L_FULL = GUEST_FULL };

constexpr uint32_t MAX_RUN_SECONDS = 64800;      // 18 h
constexpr uint32_t MAX_DELAY_HOURS = 720;        // 30 days
constexpr uint32_t MAX_PAUSE_SECONDS = 12 * 3600;
constexpr uint32_t CONFIG_CACHE_MS = 10000;      // zone/program names are re-read at most every 10 s
constexpr uint32_t NEXT_RUN_DAYS = 7;

struct Ctx {
	const OTF::Request& req;
	OTF::Response& res;
	Path path;
	OTF::HTTPMethod method;
	int slot = -1;
	uint8_t level = 0;
	ArduinoJson::JsonDocument body;
	bool body_json = false;
	bool body_bad = false;   // looked like JSON but did not parse
	Ctx(const OTF::Request& r, OTF::Response& s) : req(r), res(s), method(r.getMethod()) {}
};

v1::Bucket read_buckets[MAX_GUESTS];
v1::Bucket action_buckets[MAX_GUESTS];
v1::RevCounter state_rev, config_rev;

// ---- replies ------------------------------------------------------------------------------

const char* reason_for(int status) {
	switch (status) {
	case 200: return "OK";
	case 204: return "No Content";
	case 400: return "Bad Request";
	case 401: return "Unauthorized";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 409: return "Conflict";
	case 429: return "Too Many Requests";
	case 501: return "Not Implemented";
	default: return "Internal Server Error";
	}
}

void head(Ctx& c, int status, uint32_t retry_after = 0) {
	c.res.writeStatus(status, reason_for(status));
	if (status != 204) c.res.writeHeader(F("Content-Type"), F("application/json"));
	c.res.writeHeader(F("Access-Control-Allow-Origin"), F("*"));
	c.res.writeHeader(F("Access-Control-Allow-Headers"), F("Authorization, Content-Type"));
	c.res.writeHeader(F("Access-Control-Allow-Methods"), F("GET, POST, OPTIONS"));
	c.res.writeHeader(F("Cache-Control"), F("no-store"));
	if (retry_after) c.res.writeHeader(F("Retry-After"), (int)retry_after);
	c.res.writeHeader(F("Connection"), F("close"));
	if (status != 204) begin_response(c.res);
}

void fail(Ctx& c, int status, const char* code, const char* message, uint32_t retry_after = 0) {
	char msg[160];
	v1::json_escape(message, msg, sizeof(msg));
	head(c, status, retry_after);
	bfill.emit_p(PSTR("{\"ok\":false,\"error\":{\"code\":\"$S\",\"message\":\"$S\"}}"), code, msg);
}

/** Maps an OpenSprinkler command result to a reply (the generic cases). */
void fail_command(Ctx& c, uint8_t result) {
	switch (result) {
	case HTML_DATA_MISSING: fail(c, 400, "bad_parameter", "A required value is missing."); break;
	case HTML_DATA_OUTOFBOUND: fail(c, 400, "bad_parameter", "A value is out of range."); break;
	case HTML_DATA_FORMATERROR: fail(c, 400, "bad_parameter", "A value is not in the right format."); break;
	case HTML_NOT_PERMITTED: fail(c, 409, "not_possible", "The controller can't do that right now (queue full?)."); break;
	default: fail(c, 500, "internal", "The controller could not do that."); break;
	}
}

// ---- parameters (JSON body, form body or query string; same names everywhere) --------------

void load_body(Ctx& c) {
	const char* body = c.req.getBody();
	const size_t len = c.req.getBodyLength();
	if (!body || !len) return;
	size_t i = 0;
	while (i < len && (body[i] == ' ' || body[i] == '\r' || body[i] == '\n' || body[i] == '\t')) i++;
	if (i < len && body[i] == '{') {
		c.body_json = !ArduinoJson::deserializeJson(c.body, body + i, len - i);
		c.body_bad = !c.body_json;
	}
}

/** Text value of a parameter; false when it is not given. Numbers and booleans in JSON are turned into text. */
bool param(Ctx& c, const char* key, char* out, size_t out_len) {
	out[0] = 0;
	if (c.body_json) {
		ArduinoJson::JsonVariantConst v = c.body[key];
		if (!v.isNull()) {
			if (v.is<bool>()) snprintf(out, out_len, "%s", v.as<bool>() ? "true" : "false");
			else if (v.is<long>()) snprintf(out, out_len, "%ld", v.as<long>());
			else if (v.is<double>()) snprintf(out, out_len, "%g", v.as<double>());
			else if (v.is<const char*>()) snprintf(out, out_len, "%s", v.as<const char*>());
			else return false;
			return true;
		}
	} else {
		const char* body = c.req.getBody();
		const size_t len = c.req.getBodyLength();
		if (body && len && findKeyVal(body, len, out, (uint16_t)out_len, key)) return true;
	}
	const char* q = c.req.getQueryParameter(key);
	if (q) { snprintf(out, out_len, "%s", q); return true; }
	return false;
}

enum class Got { None, Ok, Bad };

Got param_uint(Ctx& c, const char* key, uint32_t& out) {
	char buf[24];
	if (!param(c, key, buf, sizeof(buf))) return Got::None;
	return v1::parse_uint(buf, out) ? Got::Ok : Got::Bad;
}

Got param_bool(Ctx& c, const char* key, bool& out) {
	char buf[12];
	if (!param(c, key, buf, sizeof(buf))) return Got::None;
	return v1::parse_bool(buf, out) ? Got::Ok : Got::Bad;
}

/** Duration from "seconds" or "minutes". 0 = not given; returns false (and replied) when bad. */
bool param_duration(Ctx& c, uint32_t& seconds, uint32_t max_seconds) {
	uint32_t v = 0;
	seconds = 0;
	Got g = param_uint(c, "seconds", v);
	if (g == Got::Ok) seconds = v;
	else if (g == Got::None && (g = param_uint(c, "minutes", v)) == Got::Ok) seconds = v > max_seconds / 60 + 1 ? max_seconds + 1 : v * 60;
	if (g == Got::Bad) { fail(c, 400, "bad_parameter", "seconds or minutes must be a whole number."); return false; }
	if (seconds > max_seconds) {
		char m[80];
		snprintf(m, sizeof(m), "Longest allowed is %lu minutes.", (unsigned long)(max_seconds / 60));
		fail(c, 400, "bad_parameter", m);
		return false;
	}
	return true;
}

// ---- authorization and limits -------------------------------------------------------------

bool authorize(Ctx& c, uint8_t need) {
	char token[GUEST_CODE_LEN + 2] = {0};
	const char* header = c.req.getHeader("authorization");
	bool have = header && v1::bearer_token(header, token, sizeof(token));
	if (!have) {
		const char* q = c.req.getQueryParameter("token");
		if (q && *q) {
			if (strlen(q) >= sizeof(token)) { fail(c, 401, "bad_token", "That token is not valid."); return false; }
			strcpy(token, q);
			have = true;
		}
	}
	if (!have) { fail(c, 401, "no_token", "Send a token: Authorization: Bearer <token>."); return false; }
	const uint32_t now = (uint32_t)os.now_tz();
	const int slot = strlen(token) == GUEST_CODE_LEN ? guests_find(token, now) : -1;
	GuestRecord g;
	if (slot < 0 || !guests_get(slot, g)) { fail(c, 401, "bad_token", "That token is not valid (deleted or expired?)."); return false; }
	if (g.level < need) {
		fail(c, 403, "level_too_low", need >= L_FULL ? "This needs a token with Full access." : "This needs a token with Run access.");
		return false;
	}
	c.slot = slot;
	c.level = g.level;
	uint32_t retry = 0;
	if (!v1::bucket_take(read_buckets[slot], monotonic_millis(), v1::READ_BURST, v1::READ_MS_PER_TOKEN, &retry)) {
		fail(c, 429, "rate_limited", "Too many requests; slow down (2 per second).", retry);
		return false;
	}
	guests_touch(slot, now);
	return true;
}

bool take_action(Ctx& c) {
	uint32_t retry = 0;
	if (c.slot >= 0 && !v1::bucket_take(action_buckets[c.slot], monotonic_millis(), v1::ACTION_BURST, v1::ACTION_MS_PER_TOKEN, &retry)) {
		fail(c, 429, "rate_limited", "Too many watering commands; at most 10 a minute.", retry);
		return false;
	}
	return true;
}

// ---- controller facts ---------------------------------------------------------------------

int tz_minutes() { return v1::tz_offset_minutes(os.iopts[IOPT_TIMEZONE]); }

/** Writes "key":"<iso time>" or "key":null for 0. */
void emit_time(const char* key, uint32_t local) {
	if (!local) { bfill.emit_p(PSTR("\"$S\":null"), key); return; }
	char iso[26];
	v1::iso_time(local, tz_minutes(), iso);
	bfill.emit_p(PSTR("\"$S\":\"$S\""), key, iso);
}

void emit_temp(const char* key, int16_t c100) {
	if (c100 == VDRG_TEMP_NONE) { bfill.emit_p(PSTR("\"$S\":null"), key); return; }
	const double c = c100 / 100.0;
	bfill.emit_p(PSTR("\"$S\":{\"f\":$E,\"c\":$E}"), key, (double)((long)((c * 9 / 5 + 32) * 10 + (c >= -17.8 ? 0.5 : -0.5))) / 10,
		(double)((long)(c * 10 + (c >= 0 ? 0.5 : -0.5))) / 10);
}

/** Rain from hundredths of an inch. */
void emit_rain(const char* key, uint32_t x100) {
	bfill.emit_p(PSTR("\"$S\":{\"in\":$E,\"mm\":$E}"), key, x100 / 100.0, (double)((long)(x100 * 0.254 * 10 + 0.5)) / 10);
}

bool zone_in_use(int sid) {
	if (sid < 0 || sid >= os.nstations) return false;
	if (os.is_master_station((unsigned char)sid)) return false;
	return !((os.attrib_dis[sid >> 3] >> (sid & 7)) & 1);
}

/** Zone name as typed; default names ("S01") become "Zone 1". */
void zone_name_raw(int sid, char raw[STATION_NAME_SIZE + 1]) {
	os.get_station_name((unsigned char)sid, raw);
	raw[STATION_NAME_SIZE] = 0;
	bool generic = raw[0] == 'S' && raw[1];
	for (const char* p = raw + 1; generic && *p; p++) generic = *p >= '0' && *p <= '9';
	if (!raw[0] || generic) snprintf(raw, STATION_NAME_SIZE + 1, "Zone %d", sid + 1);
}

/** Zone name for JSON (escaped). */
void zone_name(int sid, char* out, size_t out_len) {
	char raw[STATION_NAME_SIZE + 1];
	zone_name_raw(sid, raw);
	v1::json_escape(raw, out, out_len);
}

void program_name(int index, char* out, size_t out_len) {
	ProgramStruct prog;
	pd.read((unsigned char)index, &prog);
	prog.name[PROGRAM_NAME_SIZE - 1] = 0;
	if (!prog.name[0]) snprintf(prog.name, PROGRAM_NAME_SIZE, "Program %d", index + 1);
	v1::json_escape(prog.name, out, out_len);
}

/** The live runtime-queue entry for a zone (the earliest if there are several), or nullptr. */
const RuntimeQueueStruct* queue_entry(int sid) {
	const unsigned char qid = pd.station_qid[sid];
	if (qid < pd.nqueue && pd.queue[qid].sid == sid && pd.queue[qid].dur) return pd.queue + qid;
	const RuntimeQueueStruct* best = nullptr;
	for (unsigned char i = 0; i < pd.nqueue; i++) {
		const RuntimeQueueStruct* q = pd.queue + i;
		if (q->sid != sid || !q->dur) continue;
		if (!best || q->st < best->st) best = q;
	}
	return best;
}

struct ZoneState {
	bool running = false, queued = false;
	uint32_t remaining = 0, total = 0, starts = 0;
	int program = 0;   // 1-based program number; 0 = manual, run several or API
};

ZoneState zone_state(int sid, uint32_t now) {
	ZoneState z;
	const RuntimeQueueStruct* q = queue_entry(sid);
	if (!q || !q->dur) return z;
	const uint32_t end = (uint32_t)(q->st + q->dur);
	z.total = q->dur;
	z.program = (q->pid >= 1 && q->pid <= pd.nprograms) ? q->pid : 0;
	if (os.get_applied_station_bit((unsigned char)sid)) {
		z.running = true;
		z.remaining = now < end ? end - now : 0;
		z.starts = (uint32_t)q->st;
	} else if (!q->st || now < (uint32_t)q->st || os.status.pause_state) {
		z.queued = true;
		z.remaining = q->dur;
		z.starts = (uint32_t)q->st;
	}
	return z;
}

int zones_in_use_count() {
	int n = 0;
	for (int sid = 0; sid < os.nstations; sid++) if (zone_in_use(sid)) n++;
	return n;
}

/** Zone number from a path segment -> sid, or -1 (and replied). */
int zone_from_segment(Ctx& c, const char* seg) {
	uint32_t n = 0;
	if (!v1::parse_uint(seg, n) || n < 1 || n > os.nstations || !zone_in_use((int)n - 1)) {
		char m[64];
		snprintf(m, sizeof(m), "There is no zone %s in use.", seg);
		fail(c, 404, "zone_not_found", m);
		return -1;
	}
	return (int)n - 1;
}

int program_from_segment(Ctx& c, const char* seg) {
	uint32_t n = 0;
	if (!v1::parse_uint(seg, n) || n < 1 || n > pd.nprograms) {
		char m[64];
		snprintf(m, sizeof(m), "There is no program %s.", seg);
		fail(c, 404, "program_not_found", m);
		return -1;
	}
	return (int)n - 1;
}

// ---- change counters and next start times -------------------------------------------------

struct ConfigCache {
	bool valid = false;
	uint32_t at_ms = 0;
	uint8_t nprograms = 0, nstations = 0;
	uint32_t hash = 0;
	uint32_t rev = 0;
	// next start of each program (local time; 0 = none in the next 7 days)
	bool next_valid = false;
	uint32_t next_hash = 0;
	uint32_t next_computed_minute = 0;
	uint32_t next_start[MAX_NUM_PROGRAMS] = {};
} cfg;

uint32_t device_list_hash() {
	uint32_t h = v1::FNV_START;
	const RainGaugeStore& s = rain_gauge_store();
	h = v1::fnv_u32(h, s.enabled && s.paired);
	if (s.paired) h = v1::fnv(h, s.mac, 6);
	const RgCharger* ch = rain_gauge_chargers();
	for (int i = 0; i < RG_MAX_CHARGERS; i++) if (ch[i].used) h = v1::fnv(h, ch[i].mac, 6);
	return h;
}

void refresh_config() {
	const uint32_t ms = monotonic_millis();
	if (cfg.valid && ms - cfg.at_ms < CONFIG_CACHE_MS && cfg.nprograms == pd.nprograms && cfg.nstations == os.nstations) return;
	uint32_t h = v1::FNV_START;
	char name[STATION_NAME_SIZE * 2 + 8];
	h = v1::fnv_u32(h, os.nstations);
	for (int sid = 0; sid < os.nstations; sid++) {
		h = v1::fnv_u32(h, zone_in_use(sid));
		if (!zone_in_use(sid)) continue;
		zone_name(sid, name, sizeof(name));
		h = v1::fnv(h, name, strlen(name));
	}
	h = v1::fnv_u32(h, pd.nprograms);
	ProgramStruct prog;
	for (int i = 0; i < pd.nprograms; i++) {
		pd.read((unsigned char)i, &prog);
		h = v1::fnv(h, &prog, sizeof(prog));   // names, on/off and schedule (schedule changes move next starts)
	}
	h = v1::fnv_u32(h, device_list_hash());
	cfg.hash = h;
	cfg.rev = config_rev.update(h);
	cfg.valid = true;
	cfg.at_ms = ms;
	cfg.nprograms = pd.nprograms;
	cfg.nstations = os.nstations;
}

/** Next start of every program within NEXT_RUN_DAYS (minute by minute, as the scheduler checks). */
void refresh_next_starts(uint32_t now) {
	refresh_config();
	const uint32_t minute = now / 60;
	bool stale = !cfg.next_valid || cfg.next_hash != cfg.hash || minute - cfg.next_computed_minute >= 10;
	for (int i = 0; !stale && i < pd.nprograms; i++) if (cfg.next_start[i] && cfg.next_start[i] <= now) stale = true;
	if (!stale) return;
	ProgramStruct prog;
	bool to_delete = false;
	for (int i = 0; i < pd.nprograms && i < MAX_NUM_PROGRAMS; i++) {
		cfg.next_start[i] = 0;
		pd.read((unsigned char)i, &prog);
		if (!prog.enabled) continue;
		for (uint32_t m = 1; m <= NEXT_RUN_DAYS * 1440; m++) {
			const uint32_t t = (minute + m) * 60;
			if (prog.check_match((time_os_t)t, &to_delete)) { cfg.next_start[i] = t; break; }
		}
	}
	cfg.next_hash = cfg.hash;
	cfg.next_computed_minute = minute;
	cfg.next_valid = true;
}

double flow_gpm() {
	const uint32_t per_pulse_x100 = ((uint32_t)os.iopts[IOPT_PULSE_RATE_1] << 8) + os.iopts[IOPT_PULSE_RATE_0];
	return os.flowcount_rt / 1000.0 * 60.0 * per_pulse_x100 / 100.0;
}

double round1(double v) { return (double)((long)(v * 10 + (v >= 0 ? 0.5 : -0.5))) / 10; }
double round2(double v) { return (double)((long)(v * 100 + (v >= 0 ? 0.5 : -0.5))) / 100; }

const char* sensor_type_name(uint8_t t) {
	switch (t) {
	case SENSOR_TYPE_RAIN: return "rain";
	case SENSOR_TYPE_FLOW: return "flow";
	case SENSOR_TYPE_SOIL: return "soil";
	case SENSOR_TYPE_PSWITCH: return "program_switch";
	default: return nullptr;
	}
}

uint8_t sensor_type(int i) { return os.iopts[i == 0 ? IOPT_SENSOR1_TYPE : IOPT_SENSOR2_TYPE]; }

const char* weather_method_name() {
	switch (os.iopts[IOPT_USE_WEATHER]) {
	case 0: return "manual";
	case 1: return "zimmerman";
	case 2: return "rain_delay";
	case 3: return "smart";
	case 4: return "seasonal";
	default: return "other";
	}
}

bool gauge_present() { const RainGaugeStore& s = rain_gauge_store(); return s.enabled && s.paired; }
bool station_present() { const WeatherStationStore& s = weather_station_store(); return s.enabled && s.paired; }
bool station_online(uint32_t now) { const WxReading& r = weather_station_reading(); return r.seen && now - r.seen <= 120; }
bool bridge_online(uint32_t now) { const WxReading& r = weather_station_reading(); return r.bridge_seen && now - r.bridge_seen <= 150; }
const char* compass16(uint16_t deg) {
	static const char* const d[] = {"N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE", "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW"};
	return d[((uint32_t)(deg % 360) * 10 + 112) / 225 % 16];
}

bool gauge_online(uint32_t now) {
	const RainGaugeStore& s = rain_gauge_store();
	return s.paired && s.last_seen && now - s.last_seen <= (uint32_t)s.interval_s * 3 + 120;
}

bool charger_online(const RgCharger& x, uint32_t now) { return now - x.seen <= 60; }

void charger_id(const RgCharger& x, char out[16]) {
	snprintf(out, 16, "chg-%02x%02x%02x", x.mac[3], x.mac[4], x.mac[5]);
}

const char* charger_state_name(uint8_t s) {
	switch (s) {
	case 0: return "no_cell";
	case 1: return "charging";
	case 2: return "full";
	case 3: return "idle";
	case 4: return "hot";
	default: return "unknown";
	}
}

constexpr uint16_t BATTERY_LOW_MV = 3500;

/** What a weather error means, in plain words (codes from the controller and the ViriDrop weather server). */
const char* weather_error_text(int code) {
	switch (code) {
	case -2: return "The controller couldn't reach the weather server. Check its internet connection.";
	case -3: return "The weather server took too long to answer. The controller will try again at the next check.";
	case -4: return "The weather server sent an empty answer. The controller will try again at the next check.";
	case 1: return "The weather data couldn't be used to work out a watering level.";
	case 10: return "There isn't a full day of weather data for this location yet.";
	case 11: return "The weather service left out a value the watering level needs.";
	case 12: return "The weather service (Xweather) didn't answer or refused the request. A common cause is the monthly lookup limit being used up.";
	case 2: case 20: case 21: case 22: return "The controller's location couldn't be found. Check it in More > Controller.";
	case 31: case 32: case 35: return "The Xweather key is missing or wasn't accepted. Check it in More > Weather.";
	case 33: case 34: case 30: case 3: return "The personal weather station settings aren't usable.";
	case 4: case 40: case 41: return "This weather method doesn't work with the chosen weather service.";
	case 5: case 50: case 51: return "The weather settings are incomplete. For Smart, set the normal daily water loss in More > Weather.";
	default: return "The weather server had an unexpected problem. Watering continues at the last level.";
	}
}

const char* level_name(uint8_t lv) { return lv >= L_FULL ? "full" : lv >= L_RUN ? "run" : "view"; }

// ---- step 1: reading ----------------------------------------------------------------------

void get_info(Ctx& c) {
	char name[MAX_SOPTS_SIZE * 2];
	char raw[MAX_SOPTS_SIZE + 1];
	os.sopt_load(SOPT_DEVICE_NAME, raw);
	v1::json_escape(raw, name, sizeof(name));
	unsigned char mac[6] = {0};
#if defined(ARDUINO)
	os.load_hardware_mac(mac, useEth);
#else
	os.load_hardware_mac(mac, true);
#endif
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"api\":1,\"product\":\"ViriDrop\",\"name\":\"$S\",\"firmware\":\"$D.$D.$D($D)\","),
		name, OS_FW_VERSION / 100, OS_FW_VERSION / 10 % 10, OS_FW_VERSION % 10, OS_FW_MINOR);
	bfill.emit_p(PSTR("\"device_id\":\"$X$X$X$X$X$X\",\"zones\":$D,\"outputs\":$D}"),
		mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], zones_in_use_count(), os.nstations);
}

/** One running/queued entry. */
void emit_queue_entry(int sid, const ZoneState& z, bool running) {
	char name[STATION_NAME_SIZE * 2 + 8];
	zone_name(sid, name, sizeof(name));
	bfill.emit_p(PSTR("{\"zone\":$D,\"name\":\"$S\","), sid + 1, name);
	if (running) bfill.emit_p(PSTR("\"remaining_s\":$L,\"total_s\":$L,"), z.remaining, z.total);
	else bfill.emit_p(PSTR("\"seconds\":$L,"), z.total);
	if (z.program) bfill.emit_p(PSTR("\"program\":$D}"), z.program);
	else bfill.emit_p(PSTR("\"program\":null}"));
}

/** Fingerprint of everything /status shows, except countdowns. */
uint32_t state_hash(uint32_t now) {
	uint32_t h = v1::FNV_START;
	h = v1::fnv_u32(h, os.status.enabled);
	h = v1::fnv_u32(h, os.status.pause_state);
	h = v1::fnv_u32(h, os.status.rain_delayed ? (uint32_t)os.nvdata.rd_stop_time : 0);
	h = v1::fnv_u32(h, os.iopts[IOPT_WATER_PERCENTAGE]);
	h = v1::fnv_u32(h, (uint32_t)os.checkwt_success_lasttime);
	h = v1::fnv_u32(h, os.status.overcurrent_sid);
	h = v1::fnv_u32(h, (uint32_t)wt_errCode);
	for (int sid = 0; sid < os.nstations; sid++) {
		const ZoneState z = zone_state(sid, now);
		if (!z.running && !z.queued) continue;
		h = v1::fnv_u32(h, (uint32_t)sid | (z.running ? 0x100u : 0) | ((uint32_t)z.program << 16));
		h = v1::fnv_u32(h, z.total);
	}
	for (int i = 0; i < 2; i++) {
		h = v1::fnv_u32(h, sensor_type(i));
		h = v1::fnv_u32(h, sensor_type(i) == SENSOR_TYPE_FLOW ? (os.flowcount_rt > 0) : os.sn_sensors[i].active);
	}
	const RainGaugeStore& g = rain_gauge_store();
	if (gauge_present()) h = v1::fnv_u32(v1::fnv_u32(h, g.last_seen), gauge_online(now));
	if (station_present()) {
		const WxReading& w = weather_station_reading();
		h = v1::fnv_u32(v1::fnv_u32(v1::fnv_u32(h, w.seen), station_online(now)), w.flags);
	}
	const RgCharger* ch = rain_gauge_chargers();
	for (int i = 0; i < RG_MAX_CHARGERS; i++) if (ch[i].used) h = v1::fnv_u32(v1::fnv_u32(h, ch[i].seen), ch[i].state);
	return h;
}

/** The /status object (everything after the HTTP head). Also published on MQTT. */
void emit_status(uint32_t now, uint32_t rev) {
	refresh_next_starts(now);
	const RainGaugeStore& g = rain_gauge_store();
	const RgCharger* ch = rain_gauge_chargers();
	char name[MAX_SOPTS_SIZE * 2];
	char raw[MAX_SOPTS_SIZE + 1];
	os.sopt_load(SOPT_DEVICE_NAME, raw);
	v1::json_escape(raw, name, sizeof(name));

	bfill.emit_p(PSTR("{\"ok\":true,\"rev\":$L,\"config_rev\":$L,"), rev, cfg.rev);
	emit_time("now", now);
	bfill.emit_p(PSTR(",\"now_unix\":$L,\"name\":\"$S\",\"enabled\":$S,"), (uint32_t)(now - tz_minutes() * 60), name,
		os.status.enabled ? "true" : "false");

	bfill.emit_p(PSTR("\"paused\":{\"active\":$S,"), os.status.pause_state ? "true" : "false");
	emit_time("until", os.status.pause_state ? now + os.pause_timer : 0);
	bfill.emit_p(PSTR("},\"rain_delay\":{\"active\":$S,"), os.status.rain_delayed ? "true" : "false");
	emit_time("until", os.status.rain_delayed ? (uint32_t)os.nvdata.rd_stop_time : 0);
	bfill.emit_p(PSTR("},\"weather\":{\"method\":\"$S\",\"level_percent\":$D,"), weather_method_name(), os.iopts[IOPT_WATER_PERCENTAGE]);
	emit_time("updated", (uint32_t)os.checkwt_success_lasttime);

	bfill.emit_p(PSTR("},\"running\":["));
	bool comma = false;
	for (int sid = 0; sid < os.nstations; sid++) {
		const ZoneState z = zone_state(sid, now);
		if (!z.running || os.is_master_station((unsigned char)sid)) continue;
		if (comma) bfill.emit_p(PSTR(","));
		comma = true;
		emit_queue_entry(sid, z, true);
	}
	bfill.emit_p(PSTR("],\"queued\":["));
	comma = false;
	for (int sid = 0; sid < os.nstations; sid++) {
		const ZoneState z = zone_state(sid, now);
		if (!z.queued || os.is_master_station((unsigned char)sid)) continue;
		if (comma) bfill.emit_p(PSTR(","));
		comma = true;
		emit_queue_entry(sid, z, false);
	}

	// Next program start (the scheduler may still skip it: rain delay, controller off).
	int next_p = -1;
	for (int i = 0; i < pd.nprograms && i < MAX_NUM_PROGRAMS; i++) {
		if (cfg.next_start[i] && (next_p < 0 || cfg.next_start[i] < cfg.next_start[next_p])) next_p = i;
	}
	if (next_p < 0) bfill.emit_p(PSTR("],\"next_run\":null,"));
	else {
		char pname[PROGRAM_NAME_SIZE * 2 + 8];
		program_name(next_p, pname, sizeof(pname));
		bfill.emit_p(PSTR("],\"next_run\":{\"program\":$D,\"name\":\"$S\","), next_p + 1, pname);
		emit_time("at", cfg.next_start[next_p]);
		bfill.emit_p(PSTR("},"));
	}

	// Wired inputs (RAIN = sensor 2, FLOW = sensor 1 on ViriDrop 16).
	bfill.emit_p(PSTR("\"sensors\":["));
	comma = false;
	for (int i = 0; i < 2; i++) {
		const char* t = sensor_type_name(sensor_type(i));
		if (!t) continue;
		if (comma) bfill.emit_p(PSTR(","));
		comma = true;
		bfill.emit_p(PSTR("{\"input\":$D,\"type\":\"$S\","), i + 1, t);
		if (sensor_type(i) == SENSOR_TYPE_FLOW) {
			const double gpm = flow_gpm();
			bfill.emit_p(PSTR("\"flowing\":$S,\"rate\":{\"gpm\":$E,\"lpm\":$E}}"), gpm > 0 ? "true" : "false", round2(gpm), round1(gpm * 3.78541));
		} else {
			bfill.emit_p(PSTR("\"active\":$S}"), os.sn_sensors[i].active ? "true" : "false");
		}
	}

	// Paired devices (summary; /devices has the readings).
	bfill.emit_p(PSTR("],\"devices\":["));
	comma = false;
	if (gauge_present()) {
		bfill.emit_p(PSTR("{\"id\":\"rg\",\"type\":\"rain_gauge\",\"online\":$S,\"battery_percent\":$D}"),
			gauge_online(now) ? "true" : "false", g.vbat_mv ? v1::li_ion_percent(g.vbat_mv) : 0);
		comma = true;
	}
	if (station_present()) {
		const WxReading& w = weather_station_reading();
		bfill.emit_p(PSTR("$S{\"id\":\"wx\",\"type\":\"weather_station\",\"online\":$S,"), comma ? "," : "", station_online(now) ? "true" : "false");
		emit_temp("temperature", w.seen && (w.have & VDRG_WXH_TEMP) ? w.temp_c100 : (int16_t)VDRG_TEMP_NONE);
		bfill.emit_p(PSTR("}"));
		comma = true;
	}
	char id[16];
	for (int i = 0; i < RG_MAX_CHARGERS; i++) {
		if (!ch[i].used) continue;
		charger_id(ch[i], id);
		bfill.emit_p(PSTR("$S{\"id\":\"$S\",\"type\":\"charger\",\"online\":$S,\"state\":\"$S\"}"), comma ? "," : "", id,
			charger_online(ch[i], now) ? "true" : "false", charger_state_name(ch[i].state));
		comma = true;
	}

	// Open problems, each with a plain-language message.
	bfill.emit_p(PSTR("],\"alerts\":["));
	comma = false;
	char msg[200], esc[240];
	if (os.status.overcurrent_sid) {
		if (os.status.overcurrent_sid == 255) {
			bfill.emit_p(PSTR("{\"code\":\"overcurrent\",\"zone\":null,\"message\":\"Too much current on the zone outputs, so watering was stopped. Check the valve wiring for a short, then clear the alert in the app.\"}"));
		} else {
			char zn[STATION_NAME_SIZE + 1];
			zone_name_raw(os.status.overcurrent_sid - 1, zn);
			snprintf(msg, sizeof(msg), "Zone %d (%s) drew too much current and was turned off. Check its valve and wiring, then clear the alert in the app.",
				(int)os.status.overcurrent_sid, zn);
			v1::json_escape(msg, esc, sizeof(esc));
			bfill.emit_p(PSTR("{\"code\":\"overcurrent\",\"zone\":$D,\"message\":\"$S\"}"), os.status.overcurrent_sid, esc);
		}
		comma = true;
	}
	if (os.iopts[IOPT_USE_WEATHER] && wt_errCode != 0 && wt_errCode != -1) {   // -1 = not checked yet
		v1::json_escape(weather_error_text(wt_errCode), esc, sizeof(esc));
		bfill.emit_p(PSTR("$S{\"code\":\"weather_failed\",\"error\":$D,\"message\":\"$S\"}"), comma ? "," : "", wt_errCode, esc);
		comma = true;
	}
	if (gauge_present() && !gauge_online(now)) {
		bfill.emit_p(PSTR("$S{\"code\":\"device_offline\",\"device\":\"rg\",\"message\":\"The rain gauge hasn't reported for a while. Check its battery and that it is within range of the controller.\"}"), comma ? "," : "");
		comma = true;
	}
	if (gauge_present() && g.vbat_mv && g.vbat_mv < BATTERY_LOW_MV) {
		snprintf(msg, sizeof(msg), "The rain gauge battery is low (%d%%). Charge or replace its 18650 cell soon.", v1::li_ion_percent(g.vbat_mv));
		bfill.emit_p(PSTR("$S{\"code\":\"device_battery_low\",\"device\":\"rg\",\"message\":\"$S\"}"), comma ? "," : "", msg);
		comma = true;
	}
	if (station_present()) {
		const WxReading& w = weather_station_reading();
		if (!bridge_online(now)) {
			bfill.emit_p(PSTR("$S{\"code\":\"device_offline\",\"device\":\"wx\",\"message\":\"The controller hasn't heard the weather bridge for a few minutes. Check that it is plugged in and within range of the controller.\"}"), comma ? "," : "");
			comma = true;
		} else if (!station_online(now)) {
			bfill.emit_p(PSTR("$S{\"code\":\"sensor_not_heard\",\"device\":\"wx\",\"message\":\"The weather bridge is connected but hasn't heard the outdoor sensor lately. Move the bridge closer to the sensor, or check the sensor's batteries.\"}"), comma ? "," : "");
			comma = true;
		}
		if (w.seen && (w.flags & VDRG_WXF_LOW_BATT)) {
			bfill.emit_p(PSTR("$S{\"code\":\"device_battery_low\",\"device\":\"wx\",\"message\":\"The outdoor weather sensor's battery is low. Replace its batteries soon.\"}"), comma ? "," : "");
			comma = true;
		}
	}
	bfill.emit_p(PSTR("]}"));
}

void get_status(Ctx& c) {
	const uint32_t now = (uint32_t)os.now_tz();
	const uint32_t rev = state_rev.update(state_hash(now));
	head(c, 200);
	emit_status(now, rev);
}

void emit_zone(int sid, uint32_t now) {
	char name[STATION_NAME_SIZE * 2 + 8];
	zone_name(sid, name, sizeof(name));
	const ZoneState z = zone_state(sid, now);
	bfill.emit_p(PSTR("{\"zone\":$D,\"name\":\"$S\",\"running\":$S,\"queued\":$S,\"remaining_s\":$L,"),
		sid + 1, name, z.running ? "true" : "false", z.queued ? "true" : "false", (z.running || z.queued) ? z.remaining : 0);
	if (z.program) bfill.emit_p(PSTR("\"program\":$D}"), z.program);
	else bfill.emit_p(PSTR("\"program\":null}"));
}

void get_zones(Ctx& c) {
	const uint32_t now = (uint32_t)os.now_tz();
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"zones\":["));
	bool comma = false;
	for (int sid = 0; sid < os.nstations; sid++) {
		if (!zone_in_use(sid)) continue;
		if (comma) bfill.emit_p(PSTR(","));
		comma = true;
		emit_zone(sid, now);
	}
	bfill.emit_p(PSTR("]}"));
}

void get_zone(Ctx& c, int sid) {
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"zone\":"));
	emit_zone(sid, (uint32_t)os.now_tz());
	bfill.emit_p(PSTR("}"));
}

void emit_program(int index, bool detail) {
	ProgramStruct prog;
	pd.read((unsigned char)index, &prog);
	char name[PROGRAM_NAME_SIZE * 2 + 8];
	program_name(index, name, sizeof(name));
	uint32_t total = 0;
	for (int sid = 0; sid < os.nstations; sid++) if (zone_in_use(sid)) total += prog.durations[sid];
	bfill.emit_p(PSTR("{\"program\":$D,\"name\":\"$S\",\"enabled\":$S,\"weather_adjust\":$S,"), index + 1, name,
		prog.enabled ? "true" : "false", prog.use_weather ? "true" : "false");
	emit_time("next_start", index < MAX_NUM_PROGRAMS ? cfg.next_start[index] : 0);
	bfill.emit_p(PSTR(",\"zones\":["));
	bool comma = false;
	for (int sid = 0; sid < os.nstations; sid++) {
		if (!zone_in_use(sid) || !prog.durations[sid]) continue;
		bfill.emit_p(comma ? PSTR(",$D") : PSTR("$D"), sid + 1);
		comma = true;
	}
	bfill.emit_p(PSTR("],\"total_s\":$L"), total);
	if (detail) {
		bfill.emit_p(PSTR(",\"zone_times\":["));
		comma = false;
		for (int sid = 0; sid < os.nstations; sid++) {
			if (!zone_in_use(sid) || !prog.durations[sid]) continue;
			bfill.emit_p(PSTR("$S{\"zone\":$D,\"seconds\":$D}"), comma ? "," : "", sid + 1, prog.durations[sid]);
			comma = true;
		}
		bfill.emit_p(PSTR("]"));
	}
	bfill.emit_p(PSTR("}"));
}

void get_programs(Ctx& c) {
	refresh_next_starts((uint32_t)os.now_tz());
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"programs\":["));
	for (int i = 0; i < pd.nprograms; i++) {
		if (i) bfill.emit_p(PSTR(","));
		emit_program(i, false);
	}
	bfill.emit_p(PSTR("]}"));
}

void get_program(Ctx& c, int index) {
	refresh_next_starts((uint32_t)os.now_tz());
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"program\":"));
	emit_program(index, true);
	bfill.emit_p(PSTR("}"));
}

void emit_gauge(uint32_t now, bool detail) {
	const RainGaugeStore& s = rain_gauge_store();
	bfill.emit_p(PSTR("{\"id\":\"rg\",\"type\":\"rain_gauge\",\"name\":\"Rain gauge\",\"online\":$S,"), gauge_online(now) ? "true" : "false");
	emit_time("last_report", s.last_seen);
	bfill.emit_p(PSTR(",\"battery\":{\"volts\":$E,\"percent\":$D},\"signal_dbm\":$D,\"readings\":{"),
		s.vbat_mv / 1000.0, s.vbat_mv ? v1::li_ion_percent(s.vbat_mv) : 0, (int)s.rssi);
	emit_rain("rain_today", rg_x100(s, rg_tips_today(s, now)));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_last_hour", rg_x100(s, rg_tips_last_hours(s, now, 1)));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_24h", rg_x100(s, rg_tips_last_hours(s, now, 24)));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_7d", rg_x100(s, rg_tips_last_hours(s, now, 168)));
	bfill.emit_p(PSTR(","));
	emit_temp("temperature", s.last_seen ? s.temp_c100 : (int16_t)VDRG_TEMP_NONE);
	bfill.emit_p(PSTR("}"));
	if (detail) {
		bfill.emit_p(PSTR(",\"firmware\":$D,\"report_interval_s\":$D,\"skip\":{\"on\":$S,"), s.fw, s.interval_s, s.skip_on ? "true" : "false");
		emit_rain("rain", s.skip_x100);
		bfill.emit_p(PSTR(",\"delay_hours\":$D,"), s.skip_hours);
		emit_time("last_set", s.last_delay_set);
		bfill.emit_p(PSTR("}"));
	}
	bfill.emit_p(PSTR("}"));
}

void emit_station(uint32_t now, bool detail) {
	const WeatherStationStore& s = weather_station_store();
	const WxReading& w = weather_station_reading();
	const uint16_t have = w.seen ? w.have : 0;
	bfill.emit_p(PSTR("{\"id\":\"wx\",\"type\":\"weather_station\",\"name\":\"Weather station\",\"online\":$S,\"bridge_online\":$S,"),
		station_online(now) ? "true" : "false", bridge_online(now) ? "true" : "false");
	emit_time("last_report", w.seen);
	bfill.emit_p(PSTR(",\"signal_dbm\":$D,\"battery_low\":$S,\"readings\":{"), (int)w.bridge_rssi, (w.flags & VDRG_WXF_LOW_BATT) ? "true" : "false");
	emit_temp("temperature", (have & VDRG_WXH_TEMP) ? w.temp_c100 : (int16_t)VDRG_TEMP_NONE);
	if (have & VDRG_WXH_HUM) bfill.emit_p(PSTR(",\"humidity_percent\":$D"), w.humidity);
	else bfill.emit_p(PSTR(",\"humidity_percent\":null"));
	auto speed = [&](const char* key, bool has, uint16_t cms) {
		if (has) bfill.emit_p(PSTR(",\"$S\":{\"mph\":$E,\"kmh\":$E}"), key, round1(cms * 0.0223694), round1(cms * 0.036));
		else bfill.emit_p(PSTR(",\"$S\":null"), key);
	};
	speed("wind", have & VDRG_WXH_WIND, w.wind_cms);
	speed("gust", have & VDRG_WXH_GUST, w.gust_cms);
	if (have & VDRG_WXH_DIR) bfill.emit_p(PSTR(",\"wind_from\":{\"degrees\":$D,\"compass\":\"$S\"}"), w.wind_dir, compass16(w.wind_dir));
	else bfill.emit_p(PSTR(",\"wind_from\":null"));
	if (have & VDRG_WXH_UV) bfill.emit_p(PSTR(",\"uv_index\":$D"), w.uvi); else bfill.emit_p(PSTR(",\"uv_index\":null"));
	if (have & VDRG_WXH_LIGHT) bfill.emit_p(PSTR(",\"light_lux\":$L"), w.light_lux); else bfill.emit_p(PSTR(",\"light_lux\":null"));
	if (have & VDRG_WXH_PRESSURE) bfill.emit_p(PSTR(",\"pressure\":{\"inhg\":$E,\"hpa\":$E}"), round2(w.pressure_hpa10 * 0.002953), round1(w.pressure_hpa10 / 10.0));
	else bfill.emit_p(PSTR(",\"pressure\":null"));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_today", wx_rain_today_x100(s, now));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_last_hour", rg_x100(s.rain, rg_tips_last_hours(s.rain, now, 1)));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_24h", wx_rain_24h_x100(s, now));
	bfill.emit_p(PSTR(","));
	emit_rain("rain_7d", wx_rain_7d_x100(s, now));
	bfill.emit_p(PSTR("}"));
	if (detail) {
		bfill.emit_p(PSTR(",\"firmware\":$D,\"sensor\":{\"model\":\"$S\",\"id\":$D,\"signal_dbm\":$D,\"packets_good\":$D,\"packets_bad\":$D},"),
			w.fw, w.model == VDRG_WX_WS69 ? "Ecowitt WS69" : w.model == VDRG_WX_WH65 ? "Ecowitt WH65" : "Ecowitt", s.sensor_id, (int)w.sensor_rssi, w.good, w.bad);
		bfill.emit_p(PSTR("\"skip\":{\"on\":$S,"), s.rain.skip_on ? "true" : "false");
		emit_rain("rain", s.rain.skip_x100);
		bfill.emit_p(PSTR(",\"delay_hours\":$D,"), s.rain.skip_hours);
		emit_time("last_set", s.rain.last_delay_set);
		bfill.emit_p(PSTR("},\"pause_when_windy\":{\"on\":$S,\"mph\":$D,"), s.wind_on ? "true" : "false", s.wind_mph);
		emit_time("last_set", s.last_wind_set);
		bfill.emit_p(PSTR("},\"pause_when_freezing\":{\"on\":$S,\"f\":$D,"), s.freeze_on ? "true" : "false", (int)s.freeze_f);
		emit_time("last_set", s.last_freeze_set);
		bfill.emit_p(PSTR("}"));
	}
	bfill.emit_p(PSTR("}"));
}

void emit_charger(const RgCharger& x, uint32_t now, bool detail) {
	char id[16];
	charger_id(x, id);
	char name[32];
	char raw[sizeof(x.name) + 1];
	memcpy(raw, x.name, sizeof(x.name));
	raw[sizeof(x.name)] = 0;
	v1::json_escape(raw[0] ? raw : "Charger", name, sizeof(name));
	bfill.emit_p(PSTR("{\"id\":\"$S\",\"type\":\"charger\",\"name\":\"$S\",\"online\":$S,"), id, name, charger_online(x, now) ? "true" : "false");
	emit_time("last_report", x.seen);
	bfill.emit_p(PSTR(",\"signal_dbm\":$D,\"readings\":{\"state\":\"$S\",\"cell\":{\"volts\":$E},\"current_ma\":$D,\"charged_mah\":$D,\"elapsed_s\":$L,"),
		(int)x.rssi, charger_state_name(x.state), x.vbat_mv / 1000.0, x.ichg_ma, x.mah, x.elapsed_s);
	emit_temp("temperature", x.temp_c100);
	bfill.emit_p(PSTR("}"));
	if (detail) {
		const uint8_t* ip = (const uint8_t*)&x.ip;
		bfill.emit_p(PSTR(",\"firmware\":$D,\"address\":\"$D.$D.$D.$D\""), x.fw, ip[0], ip[1], ip[2], ip[3]);
	}
	bfill.emit_p(PSTR("}"));
}

void get_devices(Ctx& c) {
	const uint32_t now = (uint32_t)os.now_tz();
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"devices\":["));
	bool comma = false;
	if (gauge_present()) { emit_gauge(now, false); comma = true; }
	if (station_present()) { if (comma) bfill.emit_p(PSTR(",")); emit_station(now, false); comma = true; }
	const RgCharger* ch = rain_gauge_chargers();
	for (int i = 0; i < RG_MAX_CHARGERS; i++) {
		if (!ch[i].used) continue;
		if (comma) bfill.emit_p(PSTR(","));
		comma = true;
		emit_charger(ch[i], now, false);
	}
	bfill.emit_p(PSTR("]}"));
}

void get_device(Ctx& c, const char* id) {
	const uint32_t now = (uint32_t)os.now_tz();
	if (!strcmp(id, "rg") && gauge_present()) {
		head(c, 200);
		bfill.emit_p(PSTR("{\"ok\":true,\"device\":"));
		emit_gauge(now, true);
		bfill.emit_p(PSTR("}"));
		return;
	}
	if (!strcmp(id, "wx") && station_present()) {
		head(c, 200);
		bfill.emit_p(PSTR("{\"ok\":true,\"device\":"));
		emit_station(now, true);
		bfill.emit_p(PSTR("}"));
		return;
	}
	const RgCharger* ch = rain_gauge_chargers();
	char cid[16];
	for (int i = 0; i < RG_MAX_CHARGERS; i++) {
		if (!ch[i].used) continue;
		charger_id(ch[i], cid);
		if (strcmp(cid, id)) continue;
		head(c, 200);
		bfill.emit_p(PSTR("{\"ok\":true,\"device\":"));
		emit_charger(ch[i], now, true);
		bfill.emit_p(PSTR("}"));
		return;
	}
	fail(c, 404, "device_not_found", "No paired device has that id.");
}

// ---- step 2: actions ----------------------------------------------------------------------

/** Runs an OpenSprinkler command from a built query string. */
uint8_t run_command(uint8_t (*fn)(const ParamSource&), const char* query) {
	return fn(ParamSource(reinterpret_cast<const uint8_t*>(query), strlen(query)));
}

void post_zone_run(Ctx& c, int sid) {
	uint32_t seconds = 0;
	if (!param_duration(c, seconds, MAX_RUN_SECONDS)) return;
	if (!seconds) { fail(c, 400, "bad_parameter", "Say how long: minutes or seconds."); return; }
	bool queue = true;
	if (param_bool(c, "queue", queue) == Got::Bad) { fail(c, 400, "bad_parameter", "queue must be true or false."); return; }
	if (!os.status.enabled) { fail(c, 409, "controller_off", "The controller is turned off."); return; }
	const uint32_t now = (uint32_t)os.now_tz();
	const ZoneState z = zone_state(sid, now);
	if (z.running || z.queued) {
		char name[STATION_NAME_SIZE + 1], m[120];
		zone_name_raw(sid, name);
		snprintf(m, sizeof(m), "Zone %d (%s) is already %s.", sid + 1, name, z.running ? "running" : "waiting to run");
		fail(c, 409, "already_running", m);
		return;
	}
	if (!take_action(c)) return;
	if (!queue) reset_all_stations_immediate();   // start now: stop and drop everything else first
	char q[64];
	snprintf(q, sizeof(q), "sid=%d&en=1&t=%lu&qo=%d", sid, (unsigned long)seconds, (int)QUEUE_OPTION_APPEND);
	const uint8_t r = run_command(execute_manual_station, q);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	const RuntimeQueueStruct* e = queue_entry(sid);
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"zone\":$D,\"seconds\":$L,"), sid + 1, seconds);
	const uint32_t st = e && e->st ? (uint32_t)e->st : 0;
	emit_time("starts", st);
	bfill.emit_p(PSTR(","));
	emit_time("ends", st ? st + seconds : 0);
	bfill.emit_p(PSTR("}"));
}

void post_zone_stop(Ctx& c, int sid) {
	const uint32_t now = (uint32_t)os.now_tz();
	const ZoneState z = zone_state(sid, now);
	if (!z.running && !z.queued) { fail(c, 409, "not_running", "That zone is not running or waiting."); return; }
	char q[32];
	snprintf(q, sizeof(q), "sid=%d&en=0", sid);
	const uint8_t r = run_command(execute_manual_station, q);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	process_station_queue(os.now_tz());   // finish the stop now, so a zone started next goes straight on
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"zone\":$D,\"stopped\":$S}"), sid + 1, z.running ? "true" : "false");
}

void post_zones_run(Ctx& c) {
	static uint16_t seconds[MAX_NUM_STATIONS];
	memset(seconds, 0, sizeof(seconds));
	int count = 0;
	bool all = false;
	if (param_bool(c, "all", all) == Got::Bad) { fail(c, 400, "bad_parameter", "all must be true or false."); return; }
	if (all) {
		uint32_t each = 0;
		if (!param_duration(c, each, MAX_RUN_SECONDS)) return;
		if (!each) { fail(c, 400, "bad_parameter", "Say how long each zone runs: minutes or seconds."); return; }
		for (int sid = 0; sid < os.nstations; sid++) if (zone_in_use(sid)) { seconds[sid] = (uint16_t)each; count++; }
	} else {
		ArduinoJson::JsonArrayConst list = c.body["zones"].as<ArduinoJson::JsonArrayConst>();
		if (!c.body_json || list.isNull()) {
			fail(c, 400, "bad_parameter", "Send a JSON body: {\"zones\":[{\"zone\":1,\"minutes\":5},...]} or {\"all\":true,\"minutes\":2}.");
			return;
		}
		for (ArduinoJson::JsonVariantConst item : list) {
			const long zone = item["zone"] | -1L;
			const long sec = item["seconds"].is<long>() ? item["seconds"].as<long>() : (item["minutes"].is<long>() ? item["minutes"].as<long>() * 60 : -1);
			if (zone < 1 || zone > os.nstations || !zone_in_use((int)zone - 1)) {
				char m[64];
				snprintf(m, sizeof(m), "There is no zone %ld in use.", zone);
				fail(c, 404, "zone_not_found", m);
				return;
			}
			if (sec < 1 || sec > (long)MAX_RUN_SECONDS) { fail(c, 400, "bad_parameter", "Each zone needs 1 second to 18 hours (seconds or minutes)."); return; }
			if (!seconds[zone - 1]) count++;
			seconds[zone - 1] = (uint16_t)sec;
		}
	}
	if (!count) { fail(c, 400, "bad_parameter", "No zones to run."); return; }
	if (!os.status.enabled) { fail(c, 409, "controller_off", "The controller is turned off."); return; }
	if (!take_action(c)) return;
	// Same as /cr: one run-once program, zones in number order, after anything already queued.
	static char q[MAX_NUM_STATIONS * 6 + 32];
	size_t n = (size_t)snprintf(q, sizeof(q), "qo=%d&t=[", (int)QUEUE_OPTION_APPEND);
	for (int sid = 0; sid < os.nstations && n < sizeof(q) - 8; sid++) n += (size_t)snprintf(q + n, sizeof(q) - n, sid ? ",%u" : "%u", seconds[sid]);
	snprintf(q + n, sizeof(q) - n, "]");
	const uint8_t r = run_command(execute_runonce, q);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	uint32_t total = 0;
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"zones\":["));
	bool comma = false;
	for (int sid = 0; sid < os.nstations; sid++) {
		if (!seconds[sid]) continue;
		total += seconds[sid];
		bfill.emit_p(PSTR("$S{\"zone\":$D,\"seconds\":$D}"), comma ? "," : "", sid + 1, seconds[sid]);
		comma = true;
	}
	bfill.emit_p(PSTR("],\"total_s\":$L}"), total);
}

void post_program_run(Ctx& c, int index) {
	bool weather = true;
	if (param_bool(c, "weather_adjust", weather) == Got::Bad) { fail(c, 400, "bad_parameter", "weather_adjust must be true or false."); return; }
	if (!os.status.enabled) { fail(c, 409, "controller_off", "The controller is turned off."); return; }
	if (!take_action(c)) return;
	char q[48];
	snprintf(q, sizeof(q), "pid=%d&uwt=%d&qo=%d", index, weather ? 1 : 0, (int)QUEUE_OPTION_APPEND);
	const uint8_t r = run_command(execute_manual_program, q);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	char name[PROGRAM_NAME_SIZE * 2 + 8];
	program_name(index, name, sizeof(name));
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"program\":$D,\"name\":\"$S\",\"weather_adjust\":$S}"), index + 1, name, weather ? "true" : "false");
}

void post_program_enable(Ctx& c, int index) {
	bool on = false;
	const Got g = param_bool(c, "on", on);
	if (g != Got::Ok) { fail(c, 400, "bad_parameter", "Send on: true or false."); return; }
	if (!pd.set_flagbit((unsigned char)index, PROGRAMSTRUCT_EN_BIT, on ? 1 : 0)) { fail(c, 500, "internal", "Could not save the program."); return; }
	cfg.valid = false;
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"program\":$D,\"enabled\":$S}"), index + 1, on ? "true" : "false");
}

void post_stop(Ctx& c) {
	const uint32_t now = (uint32_t)os.now_tz();
	int stopped[MAX_NUM_STATIONS], cleared[MAX_NUM_STATIONS];
	int ns = 0, nc = 0;
	for (int sid = 0; sid < os.nstations; sid++) {
		if (os.is_master_station((unsigned char)sid)) continue;
		const ZoneState z = zone_state(sid, now);
		if (z.running) stopped[ns++] = sid + 1;
		else if (z.queued) cleared[nc++] = sid + 1;
	}
	reset_all_stations();
	// Finish the stop now (logged like any stop) rather than at the next one-second tick; otherwise
	// a zone started straight after ("stop", then "run the back yard") waits for the stopped run's end.
	process_station_queue(os.now_tz());
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"stopped\":["));
	for (int i = 0; i < ns; i++) bfill.emit_p(i ? PSTR(",$D") : PSTR("$D"), stopped[i]);
	bfill.emit_p(PSTR("],\"cleared\":["));
	for (int i = 0; i < nc; i++) bfill.emit_p(i ? PSTR(",$D") : PSTR("$D"), cleared[i]);
	bfill.emit_p(PSTR("]}"));
}

void post_rain_delay(Ctx& c) {
	uint32_t hours = 0;
	const Got g = param_uint(c, "hours", hours);
	if (g != Got::Ok) { fail(c, 400, "bad_parameter", "Send hours: 1 to 720, or 0 to cancel."); return; }
	if (hours > MAX_DELAY_HOURS) { fail(c, 400, "bad_parameter", "Longest rain delay is 720 hours (30 days)."); return; }
	char q[24];
	snprintf(q, sizeof(q), "rd=%lu", (unsigned long)hours);
	const uint8_t r = execute_change_values(ParamSource(reinterpret_cast<const uint8_t*>(q), strlen(q)), CV_ACTION_RAIN_DELAY);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"active\":$S,"), os.status.rain_delayed ? "true" : "false");
	emit_time("until", os.status.rain_delayed ? (uint32_t)os.nvdata.rd_stop_time : 0);
	bfill.emit_p(PSTR("}"));
}

void post_pause(Ctx& c) {
	uint32_t seconds = 0;
	char probe[4];
	if (!param(c, "seconds", probe, sizeof(probe)) && !param(c, "minutes", probe, sizeof(probe))) {
		fail(c, 400, "bad_parameter", "Send minutes: 1 to 720, or 0 to resume.");
		return;
	}
	if (!param_duration(c, seconds, MAX_PAUSE_SECONDS)) return;
	// Same as /pq?repl=<seconds>: replace any pause with this one (0 resumes).
	pd.resume_stations();
	os.status.pause_state = 0;
	if (seconds) {
		os.pause_timer = seconds;
		pd.set_pause();
		os.status.pause_state = 1;
	}
	const uint32_t now = (uint32_t)os.now_tz();
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"active\":$S,"), os.status.pause_state ? "true" : "false");
	emit_time("until", os.status.pause_state ? now + os.pause_timer : 0);
	bfill.emit_p(PSTR("}"));
}

void post_controller(Ctx& c) {
	bool on = false;
	if (param_bool(c, "enabled", on) != Got::Ok) { fail(c, 400, "bad_parameter", "Send enabled: true or false."); return; }
	const char* q = on ? "en=1" : "en=0";
	const uint8_t r = execute_change_values(ParamSource(reinterpret_cast<const uint8_t*>(q), strlen(q)), CV_ACTION_ENABLE);
	if (r != HTML_SUCCESS) { fail_command(c, r); return; }
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"enabled\":$S}"), os.status.enabled ? "true" : "false");
}

// ---- step 3: integration tokens -----------------------------------------------------------

void get_tokens(Ctx& c) {
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"tokens\":["));
	bool comma = false;
	int used = 0;
	GuestRecord g;
	char name[GUEST_NAME_LEN * 2 + 8];
	for (int i = GUEST_PEOPLE; i < MAX_GUESTS; i++) {
		if (!guests_get(i, g) || g.used != GUEST_KIND_TOKEN) continue;
		used++;
		v1::json_escape(g.name, name, sizeof(name));
		bfill.emit_p(PSTR("$S{\"id\":$D,\"name\":\"$S\",\"level\":\"$S\","), comma ? "," : "", i, name, level_name(g.level));
		emit_time("last_used", g.last_used);
		bfill.emit_p(PSTR("}"));
		comma = true;
	}
	bfill.emit_p(PSTR("],\"free\":$D}"), GUEST_TOKENS - used);
}

void post_token(Ctx& c) {
	char name[GUEST_NAME_LEN + 8];
	if (!param(c, "name", name, sizeof(name)) || !name[0]) { fail(c, 400, "bad_parameter", "Give the token a name, for example \"RTI XP-8\"."); return; }
	if (strlen(name) > GUEST_NAME_LEN) { fail(c, 400, "bad_parameter", "The name can be at most 24 characters."); return; }
	char lv[8];
	if (!param(c, "level", lv, sizeof(lv))) { fail(c, 400, "bad_parameter", "Give a level: view, run or full."); return; }
	uint8_t level = 0;
	if (!strcmp(lv, "view") || !strcmp(lv, "1")) level = L_VIEW;
	else if (!strcmp(lv, "run") || !strcmp(lv, "2")) level = L_RUN;
	else if (!strcmp(lv, "full") || !strcmp(lv, "3")) level = L_FULL;
	else { fail(c, 400, "bad_parameter", "The level must be view, run or full."); return; }
	if (level > c.level) { fail(c, 403, "level_too_low", "A token can't make a token with more access than its own."); return; }
	char code[GUEST_CODE_LEN + 1];
	const int slot = guests_add(name, level, 0, code, GUEST_KIND_TOKEN);
	if (slot < 0) { fail(c, 409, "tokens_full", "All 4 integration token slots are in use. Delete one first."); return; }
	char esc[GUEST_NAME_LEN * 2 + 8];
	v1::json_escape(name, esc, sizeof(esc));
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"id\":$D,\"name\":\"$S\",\"level\":\"$S\",\"token\":\"$S\"}"), slot, esc, level_name(level), code);
}

void post_token_delete(Ctx& c, const char* seg) {
	uint32_t id = 0;
	GuestRecord g;
	if (!v1::parse_uint(seg, id) || id < GUEST_PEOPLE || id >= MAX_GUESTS || !guests_get((int)id, g) || g.used != GUEST_KIND_TOKEN) {
		fail(c, 404, "token_not_found", "There is no integration token with that id.");
		return;
	}
	if (!guests_remove((int)id)) { fail(c, 500, "internal", "Could not delete the token."); return; }
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,\"id\":$L,\"deleted\":true}"), id);
}


// ---- step 4: history ----------------------------------------------------------------------

constexpr uint32_t HISTORY_MAX_DAYS = 30;
constexpr uint32_t HISTORY_DEFAULT_LIMIT = 100;
constexpr uint32_t HISTORY_MAX_LIMIT = 200;

enum HistType : uint8_t { HT_RUN = 1, HT_RAIN_DELAY = 2, HT_SENSOR = 4, HT_WATER_LEVEL = 8, HT_FLOW = 16, HT_ALL = 31 };

uint8_t hist_type_of(const SprinklerLogRecord& r) {
	switch (r.type) {
	case LOGDATA_STATION: return HT_RUN;
	case LOGDATA_RAINDELAY: return HT_RAIN_DELAY;
	case LOGDATA_SENSOR1: case LOGDATA_SENSOR2: case LOGDATA_SENSOR3: case LOGDATA_SENSOR4: return HT_SENSOR;
	case LOGDATA_WATERLEVEL: return HT_WATER_LEVEL;
	case LOGDATA_FLOWSENSE: return HT_FLOW;
	default: return 0;
	}
}

/** Keeps the newest `cap` matching records (a ring), so the reply can list newest first. */
struct HistCollect {
	SprinklerLogRecord* ring;
	uint32_t cap, count, next;
	uint8_t types;
	uint32_t total;
	uint32_t wl_time, wl_value;   // last water level kept, to drop exact repeats the log sometimes holds
};

bool hist_visit(const SprinklerLogRecord& r, bool live, void* opaque) {
	HistCollect& h = *static_cast<HistCollect*>(opaque);
	if (!live) return true;
	const uint8_t t = hist_type_of(r);
	if (!t || !(t & h.types)) return true;
	if (t == HT_WATER_LEVEL) {
		if (r.timestamp == h.wl_time && r.value == h.wl_value) return true;
		h.wl_time = r.timestamp;
		h.wl_value = r.value;
	}
	h.total++;
	h.ring[h.next] = r;
	h.next = (h.next + 1) % h.cap;
	if (h.count < h.cap) h.count++;
	return true;
}

double pulses_to_gallons(uint32_t pulses) {
	const uint32_t per_pulse_x100 = ((uint32_t)os.iopts[IOPT_PULSE_RATE_1] << 8) + os.iopts[IOPT_PULSE_RATE_0];
	return pulses * (per_pulse_x100 / 100.0);
}

void emit_volume(const char* key, double gal) {
	bfill.emit_p(PSTR("\"$S\":{\"gal\":$E,\"l\":$E}"), key, round1(gal), round1(gal * 3.78541));
}

void emit_history_entry(const SprinklerLogRecord& r) {
	const uint32_t end = r.timestamp, start = r.value <= end ? end - r.value : end;
	switch (hist_type_of(r)) {
	case HT_RUN: {
		char name[STATION_NAME_SIZE * 2 + 8];
		zone_name(r.station, name, sizeof(name));
		bfill.emit_p(PSTR("{\"type\":\"run\",\"zone\":$D,\"name\":\"$S\","), r.station + 1, name);
		emit_time("start", start);
		bfill.emit_p(PSTR(","));
		emit_time("end", end);
		bfill.emit_p(PSTR(",\"seconds\":$L,"), r.value);
		if (r.program >= 1 && r.program <= pd.nprograms) bfill.emit_p(PSTR("\"program\":$D,\"source\":\"program\""), r.program);
		else bfill.emit_p(PSTR("\"program\":null,\"source\":\"$S\""), r.program == MANUAL_PID ? "manual" : "run_once");
		if ((r.flags & SPRINKLER_LOG_FLAG_FLOW) && r.aux) {
			const double gpm = r.aux / 100.0;
			bfill.emit_p(PSTR(",\"rate\":{\"gpm\":$E,\"lpm\":$E},"), round2(gpm), round1(gpm * 3.78541));
			emit_volume("volume", gpm * r.value / 60.0);
		}
		bfill.emit_p(PSTR("}"));
		break;
	}
	case HT_RAIN_DELAY:
		bfill.emit_p(PSTR("{\"type\":\"rain_delay\","));
		emit_time("start", start);
		bfill.emit_p(PSTR(","));
		emit_time("end", end);
		bfill.emit_p(PSTR(",\"seconds\":$L}"), r.value);
		break;
	case HT_SENSOR: {
		const int8_t idx = sensor_index_from_log_code(r.type);
		const char* kind = idx >= 0 && idx < 2 ? sensor_type_name(sensor_type(idx)) : nullptr;
		bfill.emit_p(PSTR("{\"type\":\"sensor\",\"input\":$D,\"sensor\":\"$S\","), idx + 1, kind ? kind : "other");
		emit_time("start", start);
		bfill.emit_p(PSTR(","));
		emit_time("end", end);
		bfill.emit_p(PSTR(",\"seconds\":$L}"), r.value);
		break;
	}
	case HT_WATER_LEVEL:
		bfill.emit_p(PSTR("{\"type\":\"water_level\","));
		emit_time("at", end);
		bfill.emit_p(PSTR(",\"percent\":$L}"), r.value);
		break;
	case HT_FLOW:
		bfill.emit_p(PSTR("{\"type\":\"flow\","));
		emit_time("start", start);
		bfill.emit_p(PSTR(","));
		emit_time("end", end);
		bfill.emit_p(PSTR(",\"seconds\":$L,"), r.value);
		emit_volume("volume", pulses_to_gallons(r.aux));
		bfill.emit_p(PSTR("}"));
		break;
	}
}

void get_history(Ctx& c) {
	const uint32_t today = (uint32_t)os.now_tz() / 86400;
	uint32_t first = today, last = today;
	char buf[24];
	uint32_t days = 0;
	const Got gd = param_uint(c, "days", days);
	const bool has_from = param(c, "from", buf, sizeof(buf));
	if (gd == Got::Bad || (gd == Got::Ok && (days < 1 || days > HISTORY_MAX_DAYS))) {
		fail(c, 400, "bad_parameter", "days must be 1 to 30."); return;
	}
	if (has_from) {
		if (!v1::parse_date(buf, first)) { fail(c, 400, "bad_parameter", "from must be a date like 2026-12-20."); return; }
		if (param(c, "to", buf, sizeof(buf))) {
			if (!v1::parse_date(buf, last)) { fail(c, 400, "bad_parameter", "to must be a date like 2026-12-27."); return; }
		}
		if (first > last) { fail(c, 400, "bad_parameter", "from must be on or before to."); return; }
		if (last - first >= HISTORY_MAX_DAYS) { fail(c, 400, "bad_parameter", "Ask for at most 30 days at a time."); return; }
	} else {
		const uint32_t n = gd == Got::Ok ? days : 1;
		first = today + 1 >= n ? today + 1 - n : 0;
	}
	uint32_t limit = HISTORY_DEFAULT_LIMIT;
	const Got gl = param_uint(c, "limit", limit);
	if (gl == Got::Bad || (gl == Got::Ok && (limit < 1 || limit > HISTORY_MAX_LIMIT))) {
		fail(c, 400, "bad_parameter", "limit must be 1 to 200."); return;
	}
	uint8_t types = HT_ALL;
	if (param(c, "type", buf, sizeof(buf))) {
		if (!strcmp(buf, "run")) types = HT_RUN;
		else if (!strcmp(buf, "rain_delay")) types = HT_RAIN_DELAY;
		else if (!strcmp(buf, "sensor")) types = HT_SENSOR;
		else if (!strcmp(buf, "water_level")) types = HT_WATER_LEVEL;
		else if (!strcmp(buf, "flow")) types = HT_FLOW;
		else { fail(c, 400, "bad_parameter", "type must be run, rain_delay, sensor, water_level or flow."); return; }
	}
	SprinklerLogRecord* ring = new SprinklerLogRecord[limit];
	if (!ring) { fail(c, 500, "internal", "Not enough memory for that many entries; ask for fewer."); return; }
	HistCollect h = {ring, limit, 0, 0, types, 0, 0, 0};
	SprinklerLogCursor next = {};
	uint32_t scanned = 0;
	bool done = false;
	const bool ok = sprinkler_log_query(first, last, sprinkler_log_cursor_begin(), UINT32_MAX, hist_visit, &h, next, scanned, done);
	if (!ok) { delete[] ring; fail(c, 500, "internal", "The history could not be read."); return; }
	head(c, 200);
	bfill.emit_p(PSTR("{\"ok\":true,"));
	emit_time("from", first * 86400);
	bfill.emit_p(PSTR(","));
	emit_time("to", last * 86400 + 86399);
	bfill.emit_p(PSTR(",\"total\":$L,\"more\":$S,\"entries\":["), h.total, h.total > h.count ? "true" : "false");
	for (uint32_t i = 0; i < h.count; i++) {   // newest first
		const uint32_t idx = (h.next + h.cap - 1 - i) % h.cap;
		if (i) bfill.emit_p(PSTR(","));
		emit_history_entry(ring[idx]);
	}
	bfill.emit_p(PSTR("]}"));
	delete[] ring;
}

// ---- dispatch -----------------------------------------------------------------------------

enum Kind : uint8_t { READ, ACTION_RUN, ACTION_FULL };

/** Method rules: reads are GET; Run-level actions are POST, or GET with ?do=1; Full-level actions are POST only. */
bool method_ok(Ctx& c, Kind kind) {
	if (kind == READ) {
		if (c.method == OTF::HTTP_GET) return true;
		fail(c, 405, "use_get", "Use GET for this call.");
		return false;
	}
	if (c.method == OTF::HTTP_POST) return true;
	if (kind == ACTION_RUN && c.method == OTF::HTTP_GET) {
		const char* d = c.req.getQueryParameter("do");
		if (d && !strcmp(d, "1")) return true;
		fail(c, 405, "use_post", "Use POST (or GET with ?do=1 added).");
		return false;
	}
	fail(c, 405, "use_post", "Use POST for this call.");
	return false;
}

bool gate(Ctx& c, Kind kind, uint8_t level) {
	return authorize(c, level) && method_ok(c, kind);
}

void dispatch(Ctx& c) {
	const Path& p = c.path;
	const char* s0 = p.n > 0 ? p.seg[0] : "";
	if (p.n == 0) {
		if (c.method != OTF::HTTP_GET) { fail(c, 405, "use_get", "Use GET for this call."); return; }
		get_info(c);
		return;
	}
	if (!strcmp(s0, "status") && p.n == 1) { if (gate(c, READ, L_VIEW)) get_status(c); return; }
	if (!strcmp(s0, "zones")) {
		if (p.n == 1) { if (gate(c, READ, L_VIEW)) get_zones(c); return; }
		if (p.n == 2 && !strcmp(p.seg[1], "run")) { if (gate(c, ACTION_RUN, L_RUN)) post_zones_run(c); return; }
		if (p.n == 2) { if (!gate(c, READ, L_VIEW)) return; const int sid = zone_from_segment(c, p.seg[1]); if (sid >= 0) get_zone(c, sid); return; }
		if (p.n == 3 && (!strcmp(p.seg[2], "run") || !strcmp(p.seg[2], "stop"))) {
			if (!gate(c, ACTION_RUN, L_RUN)) return;
			const int sid = zone_from_segment(c, p.seg[1]);
			if (sid < 0) return;
			if (p.seg[2][1] == 'u') post_zone_run(c, sid);
			else post_zone_stop(c, sid);
			return;
		}
	}
	if (!strcmp(s0, "programs")) {
		if (p.n == 1) { if (gate(c, READ, L_VIEW)) get_programs(c); return; }
		if (p.n == 2) { if (!gate(c, READ, L_VIEW)) return; const int i = program_from_segment(c, p.seg[1]); if (i >= 0) get_program(c, i); return; }
		if (p.n == 3 && !strcmp(p.seg[2], "run")) {
			if (!gate(c, ACTION_RUN, L_RUN)) return;
			const int i = program_from_segment(c, p.seg[1]);
			if (i >= 0) post_program_run(c, i);
			return;
		}
		if (p.n == 3 && !strcmp(p.seg[2], "enable")) {
			if (!gate(c, ACTION_FULL, L_FULL)) return;
			const int i = program_from_segment(c, p.seg[1]);
			if (i >= 0) post_program_enable(c, i);
			return;
		}
	}
	if (!strcmp(s0, "devices")) {
		if (p.n == 1) { if (gate(c, READ, L_VIEW)) get_devices(c); return; }
		if (p.n == 2) { if (gate(c, READ, L_VIEW)) get_device(c, p.seg[1]); return; }
	}
	if (!strcmp(s0, "tokens") && p.n == 3 && !strcmp(p.seg[2], "delete")) {
		if (gate(c, ACTION_FULL, L_FULL)) post_token_delete(c, p.seg[1]);
		return;
	}
	if (p.n == 1) {
		if (!strcmp(s0, "stop")) { if (gate(c, ACTION_RUN, L_RUN)) post_stop(c); return; }
		if (!strcmp(s0, "rain-delay")) { if (gate(c, ACTION_RUN, L_RUN)) post_rain_delay(c); return; }
		if (!strcmp(s0, "pause")) { if (gate(c, ACTION_RUN, L_RUN)) post_pause(c); return; }
		if (!strcmp(s0, "controller")) { if (gate(c, ACTION_FULL, L_FULL)) post_controller(c); return; }
		if (!strcmp(s0, "tokens")) {
			if (c.method == OTF::HTTP_POST) { if (gate(c, ACTION_FULL, L_FULL)) post_token(c); }
			else if (gate(c, READ, L_FULL)) get_tokens(c);
			return;
		}
		if (!strcmp(s0, "history")) { if (gate(c, READ, L_VIEW)) get_history(c); return; }
	}
	fail(c, 404, "not_found", "There is no such call in API v1.");
}

} // namespace

bool api_v1_handle(const OTF::Request& req, OTF::Response& res) {
	const char* path = req.getPath();
	if (!v1::is_v1_path(path)) return false;
	Ctx c(req, res);
	if (c.method == OTF::HTTP_OPTIONS) { head(c, 204); return true; }   // browser preflight
	if (!v1::split_path(path, c.path)) { fail(c, 404, "not_found", "There is no such call in API v1."); return true; }
	if (c.method == OTF::HTTP_POST) load_body(c);
	if (c.body_bad) { fail(c, 400, "bad_json", "The request body is not valid JSON."); return true; }
	dispatch(c);
	return true;
}

// ---- step 4: MQTT reports -----------------------------------------------------------------

namespace {

constexpr size_t MQTT_JSON_MAX = 2000;   // fits the MQTT client's 2048-byte buffer (services/mqtt.cpp)

/** Builds JSON with `emit` into a temporary buffer and publishes it (skipped if it doesn't fit). */
template <typename F> void publish_json(const char* topic, F emit) {
	char* buf = new char[MQTT_JSON_MAX];
	if (!buf) return;
	const BufferFiller saved = bfill;
	bfill = BufferFiller(buf, MQTT_JSON_MAX);   // no flush: everything stays in buf
	emit();
	if (!bfill.overflowed()) os.mqtt.publish(topic, buf);
	bfill = saved;
	delete[] buf;
}

uint32_t mqtt_gauge_seen = 0;
uint32_t mqtt_station_seen = 0;
uint32_t mqtt_charger_seen[RG_MAX_CHARGERS] = {};
uint32_t mqtt_status_rev = 0;
uint32_t mqtt_status_ms = 0;
constexpr uint32_t MQTT_STATUS_REPEAT_MS = 600000UL;   // resend unchanged status every 10 minutes

} // namespace

void api_v1_loop() {
	static uint32_t last_ms = 0;
	const uint32_t ms = monotonic_millis();
	if (ms - last_ms < 1000) return;
	last_ms = ms;
	const uint32_t now = (uint32_t)os.now_tz();
	if (now < 1600000000UL) return;   // clock not set yet (just after power-up)
	const uint32_t rev = state_rev.update(state_hash(now));
	if (!os.mqtt.enabled()) return;

	if (rev != mqtt_status_rev || ms - mqtt_status_ms >= MQTT_STATUS_REPEAT_MS) {
		mqtt_status_rev = rev;
		mqtt_status_ms = ms;
		publish_json("api/status", [&] { emit_status(now, rev); });
	}
	const RainGaugeStore& g = rain_gauge_store();
	if (gauge_present() && g.last_seen && g.last_seen != mqtt_gauge_seen) {
		mqtt_gauge_seen = g.last_seen;
		publish_json("device/rg", [&] { emit_gauge(now, false); });
	}
	const WxReading& wr = weather_station_reading();
	if (station_present() && wr.seen && wr.seen != mqtt_station_seen) {
		mqtt_station_seen = wr.seen;
		publish_json("device/wx", [&] { emit_station(now, false); });
	}
	const RgCharger* ch = rain_gauge_chargers();
	for (int i = 0; i < RG_MAX_CHARGERS; i++) {
		if (!ch[i].used || ch[i].seen == mqtt_charger_seen[i]) continue;
		mqtt_charger_seen[i] = ch[i].seen;
		char topic[24], id[16];
		charger_id(ch[i], id);
		snprintf(topic, sizeof(topic), "device/%s", id);
		publish_json(topic, [&] { emit_charger(ch[i], now, false); });
	}
}
