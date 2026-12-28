# ViriDrop API v1

A small JSON API for running and watching a ViriDrop controller and the devices paired with it.
It sits beside the OpenSprinkler commands (`/ja`, `/cm`, `/cv`, …), which stay unchanged.

Status (firmware 2.2.1(124)): steps 1 and 2 are in — reading (`/`, `status`, `zones`, `programs`,
`devices`) and actions. Integration tokens (their own 4 slots and `/tokens`) and `history` come
next; until then any guest code works as a token. Full design: the "ViriDrop API v1 spec" doc.

Code: `api/api_v1.cpp` (handlers), `api/api_v1_util.cpp` (helpers). Tests: `make test-api-v1-util`
and `tests/api_v1_contract.py` (both part of `make test-api`).

## Basics

- Address: `http://<controller>/api/v1/<path>`; through the cloud,
  `https://cloud.viridrop.com/forward/v1/<remote key>/api/v1/<path>`.
- Token: `Authorization: Bearer <32-hex code>` (or `?token=<code>`). Tokens are guest codes made in
  the app (More › Give access). The owner password is not accepted.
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
  `controller_off`/`already_running`/`not_running`/`not_possible`, 429 `rate_limited` (with
  `Retry-After`), 501 `not_implemented`, 500 `internal`.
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
| `GET /api/v1/devices` | View | Paired devices (rain gauge `rg`, chargers `chg-xxxxxx`) with readings |
| `GET /api/v1/devices/{id}` | View | One device, with firmware and settings |

## /status

`rev` changes whenever the state changes (zones start or stop, delays, pause, weather level,
sensors, device reports) but not with countdowns. `config_rev` changes when zone names, zones in
use, programs or the device list change (checked at most every 10 s). Other fields: `now`,
`now_unix`, `name`, `enabled`, `paused {active,until}`, `rain_delay {active,until}`,
`weather {method,level_percent,updated}` (method: `manual`, `zimmerman`, `rain_delay`, `smart`,
`seasonal`), `running [{zone,name,remaining_s,total_s,program}]`, `queued [{zone,name,seconds,program}]`,
`next_run {program,name,at}` (next scheduled start in 7 days; a rain delay may still skip it),
`sensors [{input,type,active}|{input,type:"flow",flowing,rate}]`, `devices` (summary) and
`alerts [{code,…}]` (`overcurrent`, `weather_failed`, `device_offline`, `device_battery_low`).

`program` is the program number for scheduled runs. A program started by hand is queued as a
one-off run, so its zones show `"program": null`.

Flow rate assumes the flow sensor's pulse setting is in gallons per pulse.
