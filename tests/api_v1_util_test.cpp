// ViriDrop API v1 helpers: make test-api-v1-util
#include "api/api_v1_util.h"

#include <cstdio>
#include <cstring>

static int failures = 0, checks = 0;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void test_paths() {
	v1::Path p;
	CHECK(v1::is_v1_path("/api/v1"));
	CHECK(v1::is_v1_path("/api/v1/"));
	CHECK(v1::is_v1_path("/api/v1/status"));
	CHECK(!v1::is_v1_path("/api/v10"));
	CHECK(!v1::is_v1_path("/api/v2/status"));
	CHECK(!v1::is_v1_path("/jc"));
	CHECK(!v1::is_v1_path(nullptr));

	CHECK(v1::split_path("/api/v1", p) && p.n == 0);
	CHECK(v1::split_path("/api/v1/", p) && p.n == 0);
	CHECK(v1::split_path("/api/v1/status", p) && p.n == 1 && !strcmp(p.seg[0], "status"));
	CHECK(v1::split_path("/api/v1/zones/3/run", p) && p.n == 3 && !strcmp(p.seg[0], "zones") &&
		!strcmp(p.seg[1], "3") && !strcmp(p.seg[2], "run"));
	CHECK(v1::split_path("/api/v1/zones//3/", p) && p.n == 2 && !strcmp(p.seg[1], "3"));
	CHECK(v1::split_path("/api/v1/stop?do=1", p) && p.n == 1 && !strcmp(p.seg[0], "stop"));
	CHECK(!v1::split_path("/api/v1/a/b/c/d/e", p));
	CHECK(!v1::split_path("/api/v1/abcdefghijklmnopqrstuvwxyz", p));
	CHECK(!v1::split_path("/jc", p));
}

static void test_numbers() {
	uint32_t v = 7;
	CHECK(v1::parse_uint("0", v) && v == 0);
	CHECK(v1::parse_uint("600", v) && v == 600);
	CHECK(v1::parse_uint("4294967295", v) && v == 4294967295u);
	CHECK(!v1::parse_uint("4294967296", v));
	CHECK(!v1::parse_uint("-1", v));
	CHECK(!v1::parse_uint("10x", v));
	CHECK(!v1::parse_uint("", v));
	CHECK(!v1::parse_uint("1.5", v));
	bool b = false;
	CHECK(v1::parse_bool("true", b) && b);
	CHECK(v1::parse_bool("0", b) && !b);
	CHECK(!v1::parse_bool("yes", b));
}

static void test_tokens() {
	char t[40];
	CHECK(v1::bearer_token("Bearer 0123456789abcdef0123456789abcdef", t, sizeof(t)) &&
		!strcmp(t, "0123456789abcdef0123456789abcdef"));
	CHECK(v1::bearer_token("  bearer   abc  ", t, sizeof(t)) && !strcmp(t, "abc"));
	CHECK(!v1::bearer_token("Basic abc", t, sizeof(t)));
	CHECK(!v1::bearer_token("Bearer", t, sizeof(t)));
	CHECK(!v1::bearer_token("Bearerabc", t, sizeof(t)));
	char small[4];
	CHECK(!v1::bearer_token("Bearer abcdef", small, sizeof(small)));
}

static void test_escape() {
	char out[64];
	v1::json_escape("Back \"beds\"\\1\n", out, sizeof(out));
	CHECK(!strcmp(out, "Back \\\"beds\\\"\\\\1\\n"));
	v1::json_escape("\x01", out, sizeof(out));
	CHECK(!strcmp(out, "\\u0001"));
	char tiny[5];
	v1::json_escape("ab\"cd", tiny, sizeof(tiny));
	CHECK(!strcmp(tiny, "ab\\\""));
	v1::json_escape("abc\"", tiny, sizeof(tiny));
	CHECK(!strcmp(tiny, "abc"));   // never splits an escape
	v1::json_escape(nullptr, out, sizeof(out));
	CHECK(out[0] == 0);
}

static void test_time() {
	char s[26];
	// 2026-12-27 18:30:05 local, UTC-6 (tz option 24).
	CHECK(v1::tz_offset_minutes(24) == -360);
	CHECK(v1::tz_offset_minutes(48) == 0);
	CHECK(v1::tz_offset_minutes(70) == 330);   // UTC+5:30
	v1::iso_time(1798396205u, -360, s);
	CHECK(!strcmp(s, "2026-12-27T18:30:05-06:00"));
	v1::iso_time(0, 0, s);
	CHECK(!strcmp(s, "1970-01-01T00:00:00+00:00"));
	v1::iso_time(951782400u, 330, s);   // 2000-02-29 00:00:00
	CHECK(!strcmp(s, "2000-02-29T00:00:00+05:30"));
}

static void test_dates() {
	uint32_t d = 0;
	CHECK(v1::days_from_civil(1970, 1, 1) == 0);
	CHECK(v1::parse_date("2026-12-27", d) && d == 1798396205u / 86400);
	CHECK(v1::parse_date("2000-02-29", d) && d == 951782400u / 86400);
	CHECK(!v1::parse_date("2001-02-29", d));
	CHECK(!v1::parse_date("2026-13-01", d));
	CHECK(!v1::parse_date("2026-12-32", d));
	CHECK(!v1::parse_date("2026-1-01", d));
	CHECK(!v1::parse_date("26-12-01xx", d));
	CHECK(!v1::parse_date(nullptr, d));
	// Round trip with iso_time for every day of a leap year.
	bool ok = true;
	char s[26], date[11];
	for (uint32_t day = (uint32_t)v1::days_from_civil(2028, 1, 1); day < (uint32_t)v1::days_from_civil(2029, 1, 1); day++) {
		v1::iso_time(day * 86400, 0, s);
		memcpy(date, s, 10); date[10] = 0;
		uint32_t back = 0;
		ok &= v1::parse_date(date, back) && back == day;
	}
	CHECK(ok);
}

static void test_battery() {
	CHECK(v1::li_ion_percent(3000) == 0);
	CHECK(v1::li_ion_percent(4250) == 100);
	CHECK(v1::li_ion_percent(3800) == 50);
	const int a = v1::li_ion_percent(3950), b = v1::li_ion_percent(4020);
	CHECK(a > 65 && a < 80 && b > a);
}

static void test_bucket() {
	v1::Bucket b;
	uint32_t retry = 0;
	// Reads: 5 at once, then the 6th is refused for about half a second.
	for (int i = 0; i < 5; i++) CHECK(v1::bucket_take(b, 1000, v1::READ_BURST, v1::READ_MS_PER_TOKEN, &retry));
	CHECK(!v1::bucket_take(b, 1000, v1::READ_BURST, v1::READ_MS_PER_TOKEN, &retry) && retry == 1);
	CHECK(v1::bucket_take(b, 1500, v1::READ_BURST, v1::READ_MS_PER_TOKEN, &retry));
	// Polling every 500 ms forever is fine.
	uint32_t t = 1500;
	bool all_ok = true;
	for (int i = 0; i < 100; i++) { t += 500; all_ok &= v1::bucket_take(b, t, v1::READ_BURST, v1::READ_MS_PER_TOKEN, &retry); }
	CHECK(all_ok);
	// Actions: 10 in a row, the 11th waits about 6 s.
	v1::Bucket a;
	for (int i = 0; i < 10; i++) CHECK(v1::bucket_take(a, 50000, v1::ACTION_BURST, v1::ACTION_MS_PER_TOKEN, &retry));
	CHECK(!v1::bucket_take(a, 50000, v1::ACTION_BURST, v1::ACTION_MS_PER_TOKEN, &retry) && retry == 6);
	CHECK(!v1::bucket_take(a, 53000, v1::ACTION_BURST, v1::ACTION_MS_PER_TOKEN, &retry) && retry == 3);
	CHECK(v1::bucket_take(a, 56000, v1::ACTION_BURST, v1::ACTION_MS_PER_TOKEN, &retry));
	// millis() wrap-around.
	v1::Bucket w;
	CHECK(v1::bucket_take(w, 0xFFFFFF00u, 1, 500, &retry));
	CHECK(!v1::bucket_take(w, 0xFFFFFF10u, 1, 500, &retry));
	CHECK(v1::bucket_take(w, 0x00000200u, 1, 500, &retry));
}

static void test_rev() {
	v1::RevCounter r;
	CHECK(r.update(5) == 1);
	CHECK(r.update(5) == 1);
	CHECK(r.update(6) == 2);
	CHECK(r.update(5) == 3);
	CHECK(v1::fnv_u32(v1::FNV_START, 1) != v1::fnv_u32(v1::FNV_START, 2));
}

int main() {
	test_paths();
	test_numbers();
	test_tokens();
	test_escape();
	test_time();
	test_dates();
	test_battery();
	test_bucket();
	test_rev();
	std::printf("api_v1_util: %d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
