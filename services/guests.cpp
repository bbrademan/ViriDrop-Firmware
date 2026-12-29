/* ViriDrop: guest access (see guests.h). */
#include "guests.h"

#include <string.h>
#include <stdlib.h>

#include "../defines.h"
#include "../storage/files.h"

#if defined(ESP32)
#include <esp_random.h>
static uint32_t guest_random() { return esp_random(); }
#else
#include <time.h>
static uint32_t guest_random() {
	static bool seeded = false;
	if (!seeded) { srand((unsigned)time(nullptr) ^ (unsigned)clock()); seeded = true; }
	return ((uint32_t)rand() << 16) ^ (uint32_t)rand();
}
#endif

uint8_t g_guest_level = GUEST_NONE;

static bool guests_read(int slot, GuestRecord& out) {
	if (slot < 0 || slot >= MAX_GUESTS) return false;
	if (!file_exists(GUESTS_FILENAME)) return false;
	if (!file_read_block(GUESTS_FILENAME, &out, (uint32_t)slot * sizeof(GuestRecord), sizeof(GuestRecord))) return false;
	out.code[GUEST_CODE_LEN] = 0;
	out.name[GUEST_NAME_LEN] = 0;
	return out.used == GUEST_KIND_PERSON || out.used == GUEST_KIND_TOKEN;
}

/** Makes sure the file holds MAX_GUESTS records (files from older firmware hold 8). */
static bool guests_file_ready() {
	const uint32_t want = (uint32_t)MAX_GUESTS * sizeof(GuestRecord);
	uint32_t have = 0;
	if (file_exists(GUESTS_FILENAME)) {
		os_file_type f = file_open(GUESTS_FILENAME, FileOpenMode::Read);
		if (!f) return false;
		have = file_size(f);
		file_close(f);
		if (have >= want) return true;
		have -= have % sizeof(GuestRecord);
	}
	os_file_type file = file_open(GUESTS_FILENAME, have ? FileOpenMode::ReadWrite : FileOpenMode::WriteTruncate);
	if (!file) return false;
	GuestRecord empty;
	memset(&empty, 0, sizeof(empty));
	bool ok = !have || file_seek(file, have);
	for (uint32_t pos = have; pos < want && ok; pos += sizeof(GuestRecord)) ok = file_write(file, &empty, sizeof(empty)) == (int)sizeof(empty);
	file_close(file);
	return ok;
}

static bool guests_write(int slot, const GuestRecord& rec) {
	if (slot < 0 || slot >= MAX_GUESTS) return false;
	if (!guests_file_ready()) return false;
	return file_write_block(GUESTS_FILENAME, &rec, (uint32_t)slot * sizeof(GuestRecord), sizeof(GuestRecord));
}

bool guests_get(int slot, GuestRecord& out) {
	return guests_read(slot, out);
}

int guests_find(const char* code, uint32_t now) {
	if (!code || strlen(code) != GUEST_CODE_LEN) return -1;
	GuestRecord rec;
	for (int i = 0; i < MAX_GUESTS; i++) {
		if (!guests_read(i, rec)) continue;
		if (strcmp(rec.code, code) != 0) continue;
		// A guest with an end time is refused while the clock isn't set yet (just after power-up).
		if (rec.expires && (now < 1600000000UL || now >= rec.expires)) return -1;
		return i;
	}
	return -1;
}

void guests_touch(int slot, uint32_t now) {
	GuestRecord rec;
	if (!guests_read(slot, rec)) return;
	// Keep flash writes rare: only when the last record is more than 5 minutes old.
	if (rec.last_used && now >= rec.last_used && now - rec.last_used < 300) return;
	rec.last_used = now;
	guests_write(slot, rec);
}

int guests_add(const char* name, uint8_t level, uint32_t expires, char* code_out, uint8_t kind) {
	GuestRecord rec;
	const bool token = kind == GUEST_KIND_TOKEN;
	const int first = token ? GUEST_PEOPLE : 0, last = token ? MAX_GUESTS : GUEST_PEOPLE;
	int slot = -1;
	for (int i = first; i < last; i++) {
		if (!guests_read(i, rec)) { slot = i; break; }
	}
	if (slot < 0) return -1;
	memset(&rec, 0, sizeof(rec));
	rec.used = token ? GUEST_KIND_TOKEN : GUEST_KIND_PERSON;
	rec.level = level;
	rec.expires = token ? 0 : expires;
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < GUEST_CODE_LEN; i += 8) {
		uint32_t r = guest_random();
		for (int j = 0; j < 8; j++) rec.code[i + j] = hex[(r >> (j * 4)) & 0xF];
	}
	rec.code[GUEST_CODE_LEN] = 0;
	strncpy(rec.name, name ? name : "", GUEST_NAME_LEN);
	rec.name[GUEST_NAME_LEN] = 0;
	if (!guests_write(slot, rec)) return -1;
	if (code_out) strcpy(code_out, rec.code);
	return slot;
}

bool guests_remove(int slot) {
	GuestRecord rec;
	if (!guests_read(slot, rec)) return false;
	memset(&rec, 0, sizeof(rec));
	return guests_write(slot, rec);
}

// ---- What each level may do -------------------------------------------------------------

static bool in_list(const char* name, const char* const* list) {
	for (; *list; list++) if (strcmp(name, *list) == 0) return true;
	return false;
}

static bool has_param(const OTF::Request& req, const char* key) {
	return req.getQueryParameter(key) != nullptr;
}

bool guests_request_allowed(uint8_t level, const OTF::Request& req) {
	if (level == GUEST_NONE) return true;
	const char* path = req.getPath();
	if (!path || path[0] != '/') return false;
	const char* name = path + 1;

	// Reading: status, programs, zones, options, history, zone setup answers, sensors, rain gauge.
	static const char* const view[] = { "ja", "jc", "jo", "jp", "jpa", "jn", "js", "jl", "jz", "jsn", "jsl", "jsd", "jrg", "jrl", "jcg", "jwx", nullptr };
	if (in_list(name, view)) return true;
	if (level < GUEST_OPERATE) return false;

	// Running: zones, programs, run-once, pause, and from /cv only stop-all / rain delay / clear alert.
	static const char* const operate[] = { "cm", "mp", "cr", "pq", nullptr };
	if (in_list(name, operate)) return true;
	if (strcmp(name, "cv") == 0) {
		static const char* const never[] = { "ap", "frst", "update", "re", nullptr };
		for (const char* const* k = never; *k; k++) if (has_param(req, *k)) return false;
		if (level < GUEST_FULL && (has_param(req, "en") || has_param(req, "rbt"))) return false;
		return true;
	}
	if (level < GUEST_FULL) return false;

	// Changing: programs, zones, zone setup, sensors, and everyday options.
	static const char* const full[] = { "cp", "dp", "up", "cs", "cz", "csn", "dsn", nullptr };
	if (in_list(name, full)) return true;
	if (strcmp(name, "co") == 0) {
		// Never: network, passwords and remote access, accounts and keys of the owner's services.
		static const char* const never[] = {
			"ntp", "dhcp", "ip1", "ip2", "ip3", "ip4", "gw1", "gw2", "gw3", "gw4", "hp0", "hp1", "ext", "devid",
			"ipas", "ntp1", "ntp2", "ntp3", "ntp4", "lg", "re", "dns1", "dns2", "dns3", "dns4", "sar", "ife", "ife2",
			"subn1", "subn2", "subn3", "subn4", "fwire", "laton", "latof", "imin", "imax", "tpdv", "wimod", "reset",
			"fpr0", "fpr1", "otc", "mqtt", "email", "ifkey", "wto", "hname", "ttt", nullptr };
		for (const char* const* k = never; *k; k++) if (has_param(req, *k)) return false;
		return true;
	}
	// Everything else (password, remote-access key, guest list, files, scripts, logs) is the owner's.
	return false;
}
