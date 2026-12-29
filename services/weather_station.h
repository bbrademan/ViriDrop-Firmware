#pragma once

/* ViriDrop: optional weather station: an Ecowitt outdoor sensor (WS69 / WH65) heard by the ViriDrop
 * weather bridge, which passes each reading to the controller over ESP-NOW (services/vdrg_protocol.h,
 * VDRG_WX_REPORT). OFF by default.
 *
 * When on (and Wi-Fi is connected), the controller listens (the same ESP-NOW listener as the rain gauge),
 * takes the first bridge it hears and only that one afterwards, keeps the latest reading (RAM) and rain per
 * hour for 7 days (WEATHER_STATION_FILENAME, removed on factory reset), and can set a rain delay after rain.
 * API: api/weather_station_api.cpp (/jwx, /cwx).
 */
#include <stdint.h>
#include "services/weather_station_log.h"

/** The latest reading (RAM only; seen == 0 = none since the controller started). */
struct WxReading {
	uint32_t seen;          // controller time the bridge sent it (os.now_tz)
	uint32_t bridge_seen;   // last time the bridge was heard at all (also check-ins without a reading)
	uint16_t age_s;         // how old the reading already was at the bridge
	uint16_t have;          // VDRG_WXH_*
	uint8_t  model, flags;  // VDRG_WX_*, VDRG_WXF_*
	int16_t  temp_c100;
	uint8_t  humidity, uvi;
	uint16_t wind_cms, gust_cms, wind_dir;
	uint32_t light_lux;
	uint16_t pressure_hpa10;
	int8_t   sensor_rssi;   // sensor -> bridge
	int8_t   bridge_rssi;   // bridge -> controller
	uint16_t fw;            // bridge firmware
	uint16_t good, bad;     // bridge packet counters
	uint16_t reports;       // reports since the controller started
};

const WeatherStationStore& weather_station_store();
const WxReading& weather_station_reading();

/** Is the option on? (rain_gauge_loop starts the ESP-NOW listener for it.) */
bool weather_station_enabled();

/** A VDRG_WX_REPORT from `mac`; returns true when the controller should acknowledge it. */
bool weather_station_on_report(const uint8_t mac[6], int8_t rssi, const uint8_t* data, uint8_t len);

/** Call from the main loop (saves the rain history). */
void weather_station_loop();

/** Owner commands (from /cwx). Each returns false on bad values. */
bool weather_station_set_enabled(bool on);
void weather_station_unpair();
bool weather_station_set_skip(bool on, uint32_t x100, uint32_t hours);
/** Pause watering while windy (average wind >= mph, 5..60) or near freezing (<= degF, 25..50). */
bool weather_station_set_rules(bool wind_on, uint32_t wind_mph, bool freeze_on, int32_t freeze_f);
void weather_station_clear_history();
