// ViriDrop rain gauge <-> controller messages over ESP-NOW.
// Shared by the gauge firmware and ViriDrop-Firmware (the controller). Keep both copies identical.
// All fields little-endian, packed. Every message is well under ESP-NOW's 250-byte limit.
// Newer fields are only ever APPENDED to a message (the header version stays 1). A receiver reads the
// fields its own copy knows and ignores any extra bytes, so old and new gauges and controllers mix.
#pragma once
#include <stdint.h>

#define VDRG_MAGIC      0x47524456u   // "VDRG" in memory order
#define VDRG_VERSION    1

enum vdrg_type : uint8_t {
    VDRG_HELLO        = 0x01,   // gauge -> broadcast, on each channel while it looks for its controller
    VDRG_REPORT       = 0x02,   // gauge -> controller (unicast): counts, temperature, battery
    VDRG_HELLO_REPLY  = 0x81,   // controller -> gauge: "I'm here, on this channel" (only if paired or pairing is open)
    VDRG_REPORT_ACK   = 0x82,   // controller -> gauge: optional settings for the gauge
    VDRG_CHG_STATUS   = 0x04,   // smart charger -> broadcast on its Wi-Fi channel, every 10 s (no pairing)
    VDRG_CHG_ACK      = 0x84,   // controller -> charger: "heard you"
    VDRG_WX_REPORT    = 0x05,   // weather bridge -> broadcast, each new sensor reading (about every 16 s)
    VDRG_WX_ACK       = 0x85,   // controller -> bridge: "heard you", with the controller's Wi-Fi channel
};

// report flags
#define VDRG_F_LOW_BATT     0x01    // below the low-battery threshold
#define VDRG_F_NO_PROBE     0x02    // temperature probe didn't answer
#define VDRG_F_COLD_BOOT    0x04    // first report after power-up (tip total restarted from 0)
#define VDRG_F_RESCANNED    0x08    // had to search the channels again before this report
#define VDRG_F_REED_STUCK   0x10    // reed switch has been closed for a long time (bucket stuck mid-swing?)

#define VDRG_TEMP_NONE      (-32768)

// why the gauge woke for this report (vdrg_report_ext_t.wake)
#define VDRG_WAKE_POWERUP   1       // battery in / reset
#define VDRG_WAKE_TIMER     2       // scheduled check-in
#define VDRG_WAKE_TIP       3       // bucket tip
#define VDRG_WAKE_BENCH     4       // bench mode, 'r' typed on the serial monitor

// vdrg_report_ext_t.xflags
#define VDRG_X_DEBUG        0x01    // the gauge is in debug mode (reporting every 30 s)

// vdrg_report_ack_ext_t.dflags
#define VDRG_D_VALID        0x01    // debug_s is set (old controllers send no extension)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  version;
    uint8_t  type;
    uint16_t seq;          // increments with every message the gauge sends
} vdrg_hdr_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint16_t fw;           // gauge firmware build
    uint16_t tip_um;       // rain per tip in micrometres (254 = 0.01 in, 508 = 0.02 in)
} vdrg_hello_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint32_t tips_total;   // tips since the gauge powered up. The controller works from the difference,
                           // so a lost message loses nothing; a smaller total (with COLD_BOOT) means it restarted.
    uint16_t tip_um;
    int16_t  temp_c100;    // air temperature, 1/100 degC, or VDRG_TEMP_NONE
    uint16_t vbat_mv;      // battery voltage
    uint16_t interval_s;   // how often the gauge reports when it's dry
    uint16_t boot_count;   // power-ups since the firmware was installed
    uint16_t fw;
    uint8_t  flags;        // VDRG_F_*
    int8_t   tx_dbm;       // transmit power in use
} vdrg_report_t;

// Appended to vdrg_report_t by gauge firmware 2 and later (diagnostics).
typedef struct __attribute__((packed)) {
    uint8_t  wake;         // VDRG_WAKE_*
    uint8_t  tries;        // sends it took to deliver the previous report (1 or 2; 0 = it wasn't delivered)
    int8_t   ack_rssi;     // signal of the controller's last reply, as heard by the gauge (dBm; 0 = none yet)
    uint8_t  xflags;       // VDRG_X_*
    uint16_t awake_ms;     // how long the previous wake lasted (battery use)
    uint16_t fails;        // reports not delivered since power-up
    uint16_t rescans;      // channel searches since power-up
} vdrg_report_ext_t;

typedef struct __attribute__((packed)) {
    vdrg_report_t     r;
    vdrg_report_ext_t x;
} vdrg_report2_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint8_t  accepted;     // 1 = paired (or pairing is open and it has now been paired)
    uint8_t  channel;      // controller's Wi-Fi channel
} vdrg_hello_reply_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint16_t interval_s;   // 0 = no change; else 60..3600
    uint8_t  flags;        // reserved
} vdrg_report_ack_t;

// Appended to vdrg_report_ack_t by controller firmware 2.2.1(122) and later.
typedef struct __attribute__((packed)) {
    uint16_t debug_s;      // debug mode: seconds left (0 = off). The gauge reports every 30 s while it runs.
    uint8_t  dflags;       // VDRG_D_*
} vdrg_report_ack_ext_t;

typedef struct __attribute__((packed)) {
    vdrg_report_ack_t     a;
    vdrg_report_ack_ext_t x;
} vdrg_report_ack2_t;

// ---------------- ViriDrop smart charger (2.2.1(123) and later) ----------------
// A mains-powered ESP32-C3 + TP4056 charger. It joins the home Wi-Fi (for its own web page) and
// broadcasts its status over ESP-NOW on that channel. Any controller that is listening shows it;
// there is no pairing, because the charger only reports and takes no commands.

// vdrg_chg_status_t.state
#define VDRG_CS_NO_BATTERY  0       // nothing in the holder (or the cell is below 2.5 V)
#define VDRG_CS_CHARGING    1       // TP4056 red LED
#define VDRG_CS_FULL        2       // TP4056 blue LED: charge finished
#define VDRG_CS_IDLE        3       // a cell is in, neither LED lit (charger stopped)
#define VDRG_CS_HOT         4       // cell over the temperature limit (probe fitted)

// vdrg_chg_status_t.flags
#define VDRG_CF_NO_PROBE    0x01    // no DS18B20 on the cell
#define VDRG_CF_LOW_START   0x02    // this charge started below 3.0 V (deeply discharged cell)
#define VDRG_CF_REST_DONE   0x04    // rest_mv is the settled voltage (10 min after full)

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint16_t fw;           // charger firmware build
    uint8_t  state;        // VDRG_CS_*
    uint8_t  flags;        // VDRG_CF_*
    uint16_t vbat_mv;      // battery voltage now (reads high while charging)
    uint16_t ichg_ma;      // charge current now
    uint16_t mah;          // mAh put in during this charge
    uint32_t elapsed_s;    // length of this charge so far (stops counting when full)
    uint16_t rest_mv;      // voltage 10 min after full (0 = not yet)
    int16_t  temp_c100;    // cell temperature, 1/100 degC, or VDRG_TEMP_NONE
    uint32_t ip;           // charger's IPv4 address in memory order (0 = none) for a link to its page
    char     name[12];     // owner's name for it, NUL-padded (may fill all 12)
} vdrg_chg_status_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint8_t  channel;      // controller's Wi-Fi channel
} vdrg_chg_ack_t;

// ---------------- ViriDrop weather bridge (2.2.1(129) and later) ----------------
// A USB-powered ESP32-C3 + CC1101 that hears an Ecowitt outdoor sensor (WS69 / WH65, 915 MHz) and passes
// each reading on. It doesn't join Wi-Fi: it broadcasts on one channel at a time until a controller answers
// with VDRG_WX_ACK (which carries the controller's channel), then stays there. The controller takes the first
// bridge it hears while the weather station option is on, and only that one afterwards (forget = unpair).

// vdrg_wx_report_t.model
#define VDRG_WX_WS69        1       // Ecowitt WS69 7-in-1 (with pressure)
#define VDRG_WX_WH65        2       // Ecowitt WH65 / WS69 without the long packet

// vdrg_wx_report_t.have: which readings the sensor sent (it marks missing ones)
#define VDRG_WXH_TEMP       0x0001
#define VDRG_WXH_HUM        0x0002
#define VDRG_WXH_WIND       0x0004
#define VDRG_WXH_GUST       0x0008
#define VDRG_WXH_DIR        0x0010
#define VDRG_WXH_UV         0x0020
#define VDRG_WXH_LIGHT      0x0040
#define VDRG_WXH_PRESSURE   0x0080

// vdrg_wx_report_t.flags
#define VDRG_WXF_LOW_BATT   0x01    // the sensor says its battery is low
#define VDRG_WXF_STALE      0x02    // no new reading for a while: this repeats the last one (see age_s)
#define VDRG_WXF_NO_SENSOR  0x04    // the bridge hasn't heard its sensor yet: a check-in with no readings

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint16_t fw;           // bridge firmware build
    uint8_t  model;        // VDRG_WX_*
    uint8_t  sensor_id;    // the sensor's ID (it changes when the sensor's batteries are changed)
    uint16_t have;         // VDRG_WXH_*
    uint8_t  flags;        // VDRG_WXF_*
    int8_t   sensor_rssi;  // how strongly the bridge hears the sensor (dBm)
    int16_t  temp_c100;    // 1/100 degC
    uint8_t  humidity;     // %
    uint8_t  uvi;          // UV index
    uint16_t wind_cms;     // average wind, cm/s
    uint16_t gust_cms;     // gust, cm/s
    uint16_t wind_dir;     // degrees the wind comes from
    uint16_t rain_count;   // the sensor's rain counter: counts up forever, wraps at 65536, restarts at 0
                           // after a battery change. The controller works from the difference.
    uint16_t rain_um;      // rain per count in micrometres (254 = 0.01 in)
    uint32_t light_lux;    // lux
    uint16_t pressure_hpa10; // 1/10 hPa (WS69 only)
    uint16_t age_s;        // seconds since the bridge heard this reading
    uint16_t good;         // good sensor packets since the bridge started (wraps)
    uint16_t bad;          // packets that failed their checks (wraps)
} vdrg_wx_report_t;

typedef struct __attribute__((packed)) {
    vdrg_hdr_t h;
    uint8_t  channel;      // controller's Wi-Fi channel
} vdrg_wx_ack_t;
