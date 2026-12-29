# ViriDrop API v1

A small JSON API for running and watching a ViriDrop controller and the devices paired with it.
It sits beside the OpenSprinkler commands (`/ja`, `/cm`, `/cv`, …), which stay unchanged.

Status (firmware 2.2.1(129)): complete — reading (`/`, `status`, `zones`, `programs`, `devices`),
actions, integration tokens (`/tokens`, More › Integrations in the app), `history`, status on MQTT,
and the same calls through cloud.viridrop.com from outside the home. Full design: the "ViriDrop
API v1 spec" doc.

Code: `api/api_v1.cpp` (handlers), `api/api_v1_util.cpp` (helpers). Tests: `make test-api-v1-util`
and `tests/api_v1_contract.py` (both part of `make test-api`); `tests/api_v1_relay_check.py` runs the
calls through a local copy of the relay (needs Node; run it before moving the relay's pinned commit).

## Basics

- Address: `http://<controller>/api/v1/<path>`; through the cloud,
  `https://cloud.viridrop.com/forward/v1/<remote key>/api/v1/<path>`.
- Token: `Authorization: Bearer <32-hex code>` (or `?token=<code>`). Integration tokens are made in
  the app (More › Integrations) or with `POST /api/v1/tokens`; they live in the guest table's own 4
  slots (gid 8–11, `kind` 2 in `/jg`) and never expire. A Give access guest code (people, slots 0–7)
  also works. The owner password is not accepted.
- Levels: View (all reads), Run (plus run/stop/delay/pause), Full (plus controller on/off and
  program enable).
- Reads are `GET`. Run-level actions are `POST`, or `GET` with `?do=1` added. Full-level actions
  are `POST` only.
- Parameters: JSON body, form body or query string, same names everywhere.
- Zones and programs are numbered from 1. Only zones in use appear (unused outputs and the master
  valve are hidden).
- Replies are JSON with `ok`. Errors: `{"ok":false,"error":{"code":"…","message":"…"}}` with HTTP
  400 `bad_parameter`, 401 `no_token`/`bad_token`, 403 `level_too_low`, 404 `not_found`/
  `zone_not_found`/`program_not_found`/`device_not_found`, 405 `use_get`/`use_post`, 409
  `controller_off`/`already_running`/`not_running`/`not_possible`/`tokens_full`, 429 `rate_limited`
  (with `Retry-After`), 501 `not_implemented`, 500 `internal`; also 400 `bad_json` and 404
  `token_not_found`. Every error and alert carries a plain-language `message`.
- Times: ISO 8601 with the controller's offset; `status` also has `now_unix`. Durations in
  seconds; actions also take `minutes`. Measurements carry both units (`{"f":…,"c":…}`,
  `{"in":…,"mm":…}`, `{"gpm":…,"lpm":…}`).
- Rate limits per token: 2 requests/s (bursts of 5); 10 valve-starting actions/min (zone run, run
  several, program run). Stop calls, rain delay and pause count only toward the 2/s limit.
- CORS: `Access-Control-Allow-Origin: *`; `OPTIONS` answers 204.

## Calls

| Call | Level | Notes |
|---|---|---|
| `GET /api/v1/` | none | `api`, `product`, `name`, `firmware`, `device_id`, `zones` (in use), `outputs` |
| `GET /api/v1/status` | View | Everything a keypad shows; see below |
| `GET /api/v1/zones` | View | `[{zone,name,running,queued,remaining_s,program}]` |
| `GET /api/v1/zones/{n}` | View | One zone |
| `POST /api/v1/zones/{n}/run` | Run | `minutes` or `seconds` (1 s–18 h); `queue` (default true; false stops everything else and starts now) |
| `POST /api/v1/zones/{n}/stop` | Run | Running or waiting |
| `POST /api/v1/zones/run` | Run | `{"zones":[{"zone":1,"minutes":5},…]}` or `{"all":true,"minutes":2}`; one run-once program, zones in number order |
| `GET /api/v1/programs` | View | `[{program,name,enabled,weather_adjust,next_start,zones,total_s}]` |
| `GET /api/v1/programs/{n}` | View | Adds `zone_times` |
| `POST /api/v1/programs/{n}/run` | Run | `weather_adjust` (default true); queues behind anything running |
| `POST /api/v1/programs/{n}/enable` | Full | `on`: true/false |
| `POST /api/v1/stop` | Run | Stops everything; replies `stopped` and `cleared` zone lists |
| `POST /api/v1/rain-delay` | Run | `hours` 1–720; 0 cancels |
| `POST /api/v1/pause` | Run | `minutes` up to 720; 0 resumes |
| `POST /api/v1/controller` | Full | `enabled`: true/false |
| `GET /api/v1/devices` | View | Paired devices (rain gauge `rg`, weather station `wx`, chargers `chg-xxxxxx`) with readings |
| `GET /api/v1/devices/{id}` | View | One device, with firmware and settings |
| `GET /api/v1/tokens` | Full | Integration tokens: `[{id,name,level,last_used}]` (never the code) and `free` |
| `POST /api/v1/tokens` | Full | `name` (≤ 24), `level` view/run/full (not above the caller's); replies the `token` once; 409 `tokens_full` |
| `POST /api/v1/tokens/{id}/delete` | Full | Integration tokens only; it stops working at once |
| `GET /api/v1/history` | View | Past runs and events, newest first; see below |

## /status

`rev` changes whenever the state changes (zones start or stop, delays, pause, weather level,
sensors, device reports) but not with countdowns. `config_rev` changes when zone names, zones in
use, programs or the device list change (checked at most every 10 s). Other fields: `now`,
`now_unix`, `name`, `enabled`, `paused {active,until}`, `rain_delay {active,until}`,
`weather {method,level_percent,updated}` (method: `manual`, `zimmerman`, `rain_delay`, `smart`,
`seasonal`), `running [{zone,name,remaining_s,total_s,program}]`, `queued [{zone,name,seconds,program}]`,
`next_run {program,name,at}` (next scheduled start in 7 days; a rain delay may still skip it),
`sensors [{input,type,active}|{input,type:"flow",flowing,rate}]`, `devices` (summary) and
`alerts [{code,…,message}]` (`overcurrent`, `weather_failed` with the weather `error` number,
`device_offline`, `device_battery_low`); `message` says in plain words what is wrong and what to do.

`program` is the program number for scheduled runs. A program started by hand is queued as a
one-off run, so its zones show `"program": null`.

Flow rate assumes the flow sensor's pulse setting is in gallons per pulse.

## /history
What the controller's log holds. Ask with `days` (1–30, default 1 =
today) or `from` and `to` dates (`2026-12-20`, at most 30 days; `to` defaults to `from`).
`limit` 1–200 (default 100) keeps the newest entries; `total` counts every match and `more` is
true when some were left out. `type` keeps one kind: `run`, `rain_delay`, `sensor`,
`water_level` or `flow`.

Entries (times are local, like everywhere in v1):
- `run`: `zone`, `name`, `start`, `end`, `seconds`, `program` (number, or null), `source`
  (`program`, `manual` for one zone run by hand, `run_once` for several zones or a program started
  by hand); with a flow sensor also `rate {gpm,lpm}` and `volume {gal,l}`.
- `rain_delay`: `start`, `end`, `seconds`.
- `sensor`: `input` (1 or 2), `sensor` (rain, soil, …), `start`, `end`, `seconds` it was on.
- `water_level`: `at`, `percent`: the weather adjustment each time the weather was checked
  (about every 6 hours); exact repeats in the log are left out.
- `flow`: `start`, `end`, `seconds`, `volume {gal,l}` (whole-run flow reading).

## MQTT
When MQTT is on (the MQTT settings in the classic app, or the `mqtt` option), the
controller also publishes, under its topic (default `viridrop`), not retained:
- `<topic>/api/status`: the same JSON as `GET /api/v1/status`, whenever `rev` changes, and again
  every 10 minutes so late subscribers catch up.
- `<topic>/device/<id>` (`rg`, `wx`, `chg-xxxxxx`): a device's entry from `/devices` each time it
  reports.

The OpenSprinkler MQTT messages (`<topic>/station/…`, `<topic>/availability`, …) are unchanged.

## From outside the home (ViriDrop Cloud)
When remote access is on (the controller is connected to cloud.viridrop.com), every call above also
works at

    https://cloud.viridrop.com/forward/v1/<remote access key>/api/v1/...

with the same token, methods and bodies; the relay passes them through unchanged. This is what an
Alexa or Google skill (which runs in Amazon's or Google's cloud, not in the home) and phones away
from home use. The remote access key only finds the controller; the token is still checked on every
call, and rate limits apply as on the home network. Remote access stays off while the factory
password is set.

## Weather station (`wx`, firmware 2.2.1(129))
An Ecowitt outdoor sensor heard by the ViriDrop weather bridge. `GET /api/v1/devices/wx`:
`online` (a reading in the last 2 minutes), `bridge_online`, `last_report`, `signal_dbm` (bridge to
controller), `battery_low` (the sensor's), and `readings`: `temperature {f,c}`, `humidity_percent`,
`wind`/`gust {mph,kmh}`, `wind_from {degrees,compass}`, `uv_index`, `light_lux`, `pressure {inhg,hpa}`,
`rain_today`, `rain_last_hour`, `rain_24h`, `rain_7d {in,mm}` (counted from the sensor's rain bucket
since the bridge was paired). Readings are null until the first report since the controller started,
or when the sensor doesn't send them. The single-device form adds `firmware`, `sensor {model,id,
signal_dbm,packets_good,packets_bad}` and the rules: `skip` (after rain), `pause_when_windy {on,mph}`
and `pause_when_freezing {on,f}`, each with `last_set`. Windy and freezing pauses are rain delays (1 h
and 2 h from each such reading, kept going while it lasts), so `/status` shows them as `rain_delay`.
`/status` lists the station under `devices` (`online`, `temperature`) and raises `device_offline`
(bridge not heard), `sensor_not_heard` and `device_battery_low` alerts.
