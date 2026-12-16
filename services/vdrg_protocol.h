// ViriDrop rain gauge <-> controller messages over ESP-NOW.
// Shared by the gauge firmware and ViriDrop-Firmware (the controller). Keep both copies identical.
// All fields little-endian, packed. Every message is well under ESP-NOW's 250-byte limit.
#pragma once
#include <stdint.h>

#define VDRG_MAGIC      0x47524456u   // "VDRG" in memory order
#define VDRG_VERSION    1

enum vdrg_type : uint8_t {
    VDRG_HELLO        = 0x01,   // gauge -> broadcast, on each channel while it looks for its controller
    VDRG_REPORT       = 0x02,   // gauge -> controller (unicast): counts, temperature, battery
    VDRG_HELLO_REPLY  = 0x81,   // controller -> gauge: "I'm here, on this channel" (only if paired or pairing is open)
    VDRG_REPORT_ACK   = 0x82,   // controller -> gauge: optional settings for the gauge
};

// report flags
#define VDRG_F_LOW_BATT     0x01    // below the low-battery threshold
#define VDRG_F_NO_PROBE     0x02    // temperature probe didn't answer
#define VDRG_F_COLD_BOOT    0x04    // first report after power-up (tip total restarted from 0)
#define VDRG_F_RESCANNED    0x08    // had to search the channels again before this report
#define VDRG_F_REED_STUCK   0x10    // reed switch has been closed for a long time (bucket stuck mid-swing?)

#define VDRG_TEMP_NONE      (-32768)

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
