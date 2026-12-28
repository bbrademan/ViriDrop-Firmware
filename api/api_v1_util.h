#pragma once

/* ViriDrop API v1: small helpers with no firmware dependencies (tested in tests/api_v1_util_test.cpp).
 * The handlers live in api/api_v1.cpp; the spec is docs/api-v1.md. */

#include <stddef.h>
#include <stdint.h>

namespace v1 {

constexpr int MAX_SEGMENTS = 4;
constexpr int SEGMENT_LEN = 24;

/** "/api/v1/zones/3/run" -> {"zones","3","run"}. */
struct Path {
	int n = 0;
	char seg[MAX_SEGMENTS][SEGMENT_LEN] = {};
};

/** Is this path under /api/v1? ("/api/v1", "/api/v1/" and "/api/v1/..." are; "/api/v10" is not.) */
bool is_v1_path(const char* path);

/** Splits a /api/v1 path into its segments (an empty or trailing "/" adds none).
 *  False when it is not a /api/v1 path, or has too many or too long segments. */
bool split_path(const char* path, Path& out);

/** Decimal number with no sign, spaces or other characters ("0" .. "4294967295"). */
bool parse_uint(const char* s, uint32_t& out);

/** "true"/"1" -> true, "false"/"0" -> false; anything else fails. */
bool parse_bool(const char* s, bool& out);

/** Takes the token out of an Authorization header value "Bearer <token>" (scheme in any case). */
bool bearer_token(const char* header, char* out, size_t out_len);

/** Copies src into dst escaped for a JSON string (no surrounding quotes). Always terminates dst;
 *  stops early rather than splitting an escape. Returns the length written. */
size_t json_escape(const char* src, char* dst, size_t dst_len);

/** Controller-local epoch seconds + its UTC offset (minutes) -> "2026-12-27T18:30:05-06:00" (25 chars + 0). */
void iso_time(uint32_t local_epoch, int offset_minutes, char out[26]);

/** Days since 1970-01-01 for a civil date (proleptic Gregorian). */
int32_t days_from_civil(int y, unsigned m, unsigned d);

/** "2026-12-28" -> day number (days since 1970-01-01). False when not a real date in that format. */
bool parse_date(const char* s, uint32_t& day);

/** OpenSprinkler time zone option (quarter hours from UTC-12, 48 = UTC) -> minutes from UTC. */
inline int tz_offset_minutes(uint8_t tz_option) { return ((int)tz_option - 48) * 15; }

/** Rough charge of a single Li-ion cell at rest, 0..100 %. */
int li_ion_percent(uint16_t millivolts);

/** Token bucket. `level` counts milliseconds of credit: one request costs ms_per_token, and
 *  credit refills one per elapsed millisecond up to burst * ms_per_token. */
struct Bucket {
	uint32_t last_ms = 0;
	uint32_t level = 0;
	bool started = false;
};

/** Takes one request from the bucket. On refusal, retry_after_s says when one is free (>= 1). */
bool bucket_take(Bucket& b, uint32_t now_ms, uint32_t burst, uint32_t ms_per_token, uint32_t* retry_after_s);

// Rate limits (spec "Rate limits"): reads 2/s with bursts of 5; valve actions 10/min.
constexpr uint32_t READ_BURST = 5, READ_MS_PER_TOKEN = 500;
constexpr uint32_t ACTION_BURST = 10, ACTION_MS_PER_TOKEN = 6000;

/** Stable change counter: bump when a state fingerprint differs from the last one seen. */
struct RevCounter {
	uint32_t last_hash = 0;
	uint32_t rev = 0;
	bool started = false;
	uint32_t update(uint32_t hash) {
		if (!started || hash != last_hash) { started = true; last_hash = hash; rev++; }
		return rev;
	}
};

/** FNV-1a, for state fingerprints. */
inline uint32_t fnv(uint32_t h, const void* data, size_t len) {
	const uint8_t* p = static_cast<const uint8_t*>(data);
	for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 16777619u; }
	return h;
}
inline uint32_t fnv_u32(uint32_t h, uint32_t v) { return fnv(h, &v, sizeof(v)); }
constexpr uint32_t FNV_START = 2166136261u;

} // namespace v1
