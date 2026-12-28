/* ViriDrop API v1 helpers (see api_v1_util.h). */
#include "api/api_v1_util.h"

#include <stdio.h>
#include <string.h>

namespace v1 {

static const char PREFIX[] = "/api/v1";

bool is_v1_path(const char* path) {
	if (!path) return false;
	const size_t n = sizeof(PREFIX) - 1;
	if (strncmp(path, PREFIX, n) != 0) return false;
	return path[n] == 0 || path[n] == '/' || path[n] == '?';
}

bool split_path(const char* path, Path& out) {
	out = Path();
	if (!is_v1_path(path)) return false;
	const char* p = path + sizeof(PREFIX) - 1;
	while (*p && *p != '?') {
		if (*p == '/') { p++; continue; }
		if (out.n >= MAX_SEGMENTS) return false;
		int len = 0;
		while (p[len] && p[len] != '/' && p[len] != '?') len++;
		if (len >= SEGMENT_LEN) return false;
		memcpy(out.seg[out.n], p, len);
		out.seg[out.n][len] = 0;
		out.n++;
		p += len;
	}
	return true;
}

bool parse_uint(const char* s, uint32_t& out) {
	if (!s || !*s) return false;
	uint64_t v = 0;
	for (const char* p = s; *p; p++) {
		if (*p < '0' || *p > '9') return false;
		v = v * 10 + (uint64_t)(*p - '0');
		if (v > 0xFFFFFFFFull) return false;
	}
	out = (uint32_t)v;
	return true;
}

bool parse_bool(const char* s, bool& out) {
	if (!s) return false;
	if (!strcmp(s, "true") || !strcmp(s, "1")) { out = true; return true; }
	if (!strcmp(s, "false") || !strcmp(s, "0")) { out = false; return true; }
	return false;
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

bool bearer_token(const char* header, char* out, size_t out_len) {
	if (!header || !out || out_len == 0) return false;
	out[0] = 0;
	while (*header == ' ') header++;
	static const char scheme[] = "bearer";
	for (size_t i = 0; i < sizeof(scheme) - 1; i++) {
		if (lower(header[i]) != scheme[i]) return false;
	}
	const char* p = header + sizeof(scheme) - 1;
	if (*p != ' ') return false;
	while (*p == ' ') p++;
	size_t len = 0;
	while (p[len] && p[len] != ' ' && p[len] != '\r' && p[len] != '\n') len++;
	if (len == 0 || len >= out_len) return false;
	memcpy(out, p, len);
	out[len] = 0;
	return true;
}

size_t json_escape(const char* src, char* dst, size_t dst_len) {
	if (!dst || dst_len == 0) return 0;
	size_t o = 0;
	for (const char* p = src ? src : ""; *p; p++) {
		const unsigned char c = (unsigned char)*p;
		char tmp[8];
		const char* add;
		if (c == '"') add = "\\\"";
		else if (c == '\\') add = "\\\\";
		else if (c == '\n') add = "\\n";
		else if (c == '\r') add = "\\r";
		else if (c == '\t') add = "\\t";
		else if (c < 0x20) { snprintf(tmp, sizeof(tmp), "\\u%04x", c); add = tmp; }
		else { tmp[0] = (char)c; tmp[1] = 0; add = tmp; }
		const size_t len = strlen(add);
		if (o + len >= dst_len) break;
		memcpy(dst + o, add, len);
		o += len;
	}
	dst[o] = 0;
	return o;
}

// Days since 1970-01-01 -> civil date (Howard Hinnant's algorithm).
static void civil_from_days(int32_t z, int& y, unsigned& m, unsigned& d) {
	z += 719468;
	const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
	const uint32_t doe = (uint32_t)(z - era * 146097);
	const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int32_t yy = (int32_t)yoe + era * 400;
	const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const uint32_t mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp < 10 ? mp + 3 : mp - 9;
	y = (int)(yy + (m <= 2));
}

int32_t days_from_civil(int y, unsigned m, unsigned d) {
	y -= m <= 2;
	const int32_t era = (y >= 0 ? y : y - 399) / 400;
	const uint32_t yoe = (uint32_t)(y - era * 400);
	const uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int32_t)doe - 719468;
}

bool parse_date(const char* s, uint32_t& day) {
	if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') return false;
	for (int i = 0; i < 10; i++) if (i != 4 && i != 7 && (s[i] < '0' || s[i] > '9')) return false;
	const int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
	const unsigned m = (unsigned)((s[5] - '0') * 10 + (s[6] - '0'));
	const unsigned d = (unsigned)((s[8] - '0') * 10 + (s[9] - '0'));
	if (y < 1970 || m < 1 || m > 12 || d < 1) return false;
	static const uint8_t mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
	if (d > (unsigned)(mdays[m - 1] + (m == 2 && leap ? 1 : 0))) return false;
	day = (uint32_t)days_from_civil(y, m, d);
	return true;
}

void iso_time(uint32_t local_epoch, int offset_minutes, char out[26]) {
	const int32_t days = (int32_t)(local_epoch / 86400);
	const uint32_t secs = local_epoch % 86400;
	int y; unsigned m, d;
	civil_from_days(days, y, m, d);
	const char sign = offset_minutes < 0 ? '-' : '+';
	const int off = (offset_minutes < 0 ? -offset_minutes : offset_minutes) % (24 * 60);
	char tmp[64];
	snprintf(tmp, sizeof(tmp), "%04d-%02u-%02uT%02u:%02u:%02u%c%02d:%02d", y % 10000, m, d,
		(unsigned)(secs / 3600), (unsigned)(secs / 60 % 60), (unsigned)(secs % 60), sign, off / 60, off % 60);
	memcpy(out, tmp, 25);
	out[25] = 0;
}

int li_ion_percent(uint16_t mv) {
	// Resting voltage vs charge for a typical 18650 (coarse; good enough for "battery low").
	static const uint16_t v[] = {3300, 3500, 3600, 3700, 3750, 3800, 3900, 4000, 4100, 4200};
	static const uint8_t pct[] = {0, 5, 10, 25, 40, 50, 65, 80, 92, 100};
	const int n = sizeof(v) / sizeof(v[0]);
	if (mv <= v[0]) return 0;
	if (mv >= v[n - 1]) return 100;
	for (int i = 1; i < n; i++) {
		if (mv <= v[i]) return pct[i - 1] + (int)(pct[i] - pct[i - 1]) * (mv - v[i - 1]) / (v[i] - v[i - 1]);
	}
	return 100;
}

bool bucket_take(Bucket& b, uint32_t now_ms, uint32_t burst, uint32_t ms_per_token, uint32_t* retry_after_s) {
	const uint32_t cap = burst * ms_per_token;
	if (!b.started) {
		b.started = true;
		b.level = cap;
		b.last_ms = now_ms;
	} else {
		const uint32_t elapsed = now_ms - b.last_ms;   // wraps correctly
		b.last_ms = now_ms;
		b.level = (cap - b.level < elapsed) ? cap : b.level + elapsed;
	}
	if (b.level >= ms_per_token) {
		b.level -= ms_per_token;
		return true;
	}
	if (retry_after_s) {
		const uint32_t wait_ms = ms_per_token - b.level;
		*retry_after_s = (wait_ms + 999) / 1000;
		if (*retry_after_s == 0) *retry_after_s = 1;
	}
	return false;
}

} // namespace v1
