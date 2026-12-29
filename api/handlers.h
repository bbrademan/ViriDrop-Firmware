#pragma once

#include "../defines.h"
#include "OpenThingsFramework.h"

void server_change_values(const OTF::Request&, OTF::Response&);
void server_json_controller(const OTF::Request&, OTF::Response&);
void server_delete_program(const OTF::Request&, OTF::Response&);
void server_change_program(const OTF::Request&, OTF::Response&);
void server_change_runonce(const OTF::Request&, OTF::Response&);
void server_manual_program(const OTF::Request&, OTF::Response&);
void server_moveup_program(const OTF::Request&, OTF::Response&);
void server_json_programs(const OTF::Request&, OTF::Response&);
void server_json_program_adj(const OTF::Request&, OTF::Response&);
void server_change_options(const OTF::Request&, OTF::Response&);
void server_json_options(const OTF::Request&, OTF::Response&);
void server_change_password(const OTF::Request&, OTF::Response&);
void server_json_status(const OTF::Request&, OTF::Response&);
void server_change_manual(const OTF::Request&, OTF::Response&);
void server_change_stations(const OTF::Request&, OTF::Response&);
void server_json_stations(const OTF::Request&, OTF::Response&);
void server_json_station_special(const OTF::Request&, OTF::Response&);
void server_json_zone_profiles(const OTF::Request&, OTF::Response&);   // ViriDrop: /jz
void server_change_zone_profile(const OTF::Request&, OTF::Response&);  // ViriDrop: /cz
void server_json_guests(const OTF::Request&, OTF::Response&);          // ViriDrop: /jg
void server_add_guest(const OTF::Request&, OTF::Response&);            // ViriDrop: /ga
void server_delete_guest(const OTF::Request&, OTF::Response&);         // ViriDrop: /dg
void server_json_rain_gauge(const OTF::Request&, OTF::Response&);     // ViriDrop: /jrg
void server_change_rain_gauge(const OTF::Request&, OTF::Response&);   // ViriDrop: /crg
void server_json_rain_gauge_log(const OTF::Request&, OTF::Response&); // ViriDrop: /jrl
void server_json_chargers(const OTF::Request&, OTF::Response&); // ViriDrop: /jcg smart chargers
void server_json_weather_station(const OTF::Request&, OTF::Response&);   // ViriDrop: /jwx weather station
void server_change_weather_station(const OTF::Request&, OTF::Response&); // ViriDrop: /cwx
void server_json_log(const OTF::Request&, OTF::Response&);
void server_delete_log(const OTF::Request&, OTF::Response&);
void server_view_scripturl(const OTF::Request&, OTF::Response&);
void server_change_scripturl(const OTF::Request&, OTF::Response&);
void server_json_all(const OTF::Request&, OTF::Response&);
void server_pause_queue(const OTF::Request&, OTF::Response&);
void server_json_debug(const OTF::Request&, OTF::Response&);
#if defined(ESP32)
void server_rotate_cloud_key(const OTF::Request&, OTF::Response&);  // ViriDrop: /rk
#endif
#if defined(ARDUINO)
void server_list_files(const OTF::Request&, OTF::Response&);
#if defined(ENABLE_DEBUG)
void server_delete_file(const OTF::Request&, OTF::Response&);
#endif
#endif
void server_json_sensors(const OTF::Request&, OTF::Response&);
void server_change_sensor(const OTF::Request&, OTF::Response&);
void server_delete_sensor(const OTF::Request&, OTF::Response&);
void server_json_sensor_log(const OTF::Request&, OTF::Response&);
void server_delete_sensor_log(const OTF::Request&, OTF::Response&);
void server_json_sensor_desc(const OTF::Request&, OTF::Response&);

void server_json_stations_main(const OTF::Request&, OTF::Response&);
void server_json_options_main();
void server_json_programs_main(const OTF::Request&, OTF::Response&);
void server_json_controller_main(const OTF::Request&, OTF::Response&);
void server_json_status_main();
void server_json_sensors_main(const OTF::Request&, OTF::Response&);
