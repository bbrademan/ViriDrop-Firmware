#!/usr/bin/env python3
"""ViriDrop API v1 (docs/api-v1.md) against a fresh Demo instance.

    make VERSION=DEMO EXTRA_CXXFLAGS=-DHTTP_PORT=18081 && python3 tests/api_v1_contract.py --port 18081
"""

import argparse
import json
import socket
import sys
import time
import urllib.parse
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from api_contract import DemoServer, PASSWORD_HASH  # noqa: E402

CHECKS = 0


def check(cond, what):
    global CHECKS
    CHECKS += 1
    if not cond:
        raise AssertionError(what)


class Client:
    def __init__(self, port):
        self.port = port

    def raw(self, method, path, token=None, body=None, ctype="application/json", headers=None, retry=True):
        """Returns (status, headers dict, parsed JSON or None). Waits out 429s unless retry=False."""
        while True:
            data = b""
            if body is not None:
                data = json.dumps(body).encode() if ctype == "application/json" and not isinstance(body, (str, bytes)) else (
                    body.encode() if isinstance(body, str) else body)
            lines = [f"{method} {path} HTTP/1.1", f"Host: 127.0.0.1:{self.port}", "Connection: close"]
            if token:
                lines.append(f"Authorization: Bearer {token}")
            if body is not None:
                lines.append(f"Content-Type: {ctype}")
                lines.append(f"Content-Length: {len(data)}")
            for k, v in (headers or {}).items():
                lines.append(f"{k}: {v}")
            req = ("\r\n".join(lines) + "\r\n\r\n").encode() + data
            with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
                s.sendall(req)
                resp = bytearray()
                while True:
                    chunk = s.recv(4096)
                    if not chunk:
                        break
                    resp.extend(chunk)
            head, _, payload = bytes(resp).partition(b"\r\n\r\n")
            status_line, *header_lines = head.decode("latin-1").split("\r\n")
            status = int(status_line.split()[1])
            hdrs = {}
            for h in header_lines:
                k, _, v = h.partition(":")
                hdrs[k.strip().lower()] = v.strip()
            if status == 429 and retry:
                time.sleep(int(hdrs.get("retry-after", "1")))
                continue
            parsed = None
            if payload:
                try:
                    parsed = json.loads(payload)
                except json.JSONDecodeError as e:
                    raise AssertionError(f"{method} {path}: reply is not JSON: {payload[:300]!r} ({e})")
            return status, hdrs, parsed

    def get(self, path, token=None, **kw):
        return self.raw("GET", path, token, **kw)

    def post(self, path, token=None, body=None, **kw):
        return self.raw("POST", path, token, body=body, **kw)

    def classic(self, endpoint, **params):
        params = {"pw": PASSWORD_HASH, **params}
        st, _, js = self.get(f"/{endpoint}?{urllib.parse.urlencode(params)}")
        return js


class FakeBroker:
    """Just enough MQTT to accept the controller's connection and record what it publishes (QoS 0)."""

    def __init__(self, port):
        import socket, threading
        self.got, self.port = [], port
        self.ls = socket.socket()
        self.ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ls.bind(("127.0.0.1", port))
        self.ls.listen()
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        import threading
        while True:
            try:
                s, _ = self.ls.accept()
            except OSError:
                return
            threading.Thread(target=self._client, args=(s,), daemon=True).start()

    @staticmethod
    def _read(s, n):
        d = b""
        while len(d) < n:
            x = s.recv(n - len(d))
            if not x:
                raise EOFError
            d += x
        return d

    def _client(self, s):
        try:
            while True:
                typ = self._read(s, 1)[0] >> 4
                mult, n = 1, 0
                while True:
                    b = self._read(s, 1)[0]
                    n += (b & 127) * mult
                    mult *= 128
                    if not b & 128:
                        break
                body = self._read(s, n)
                if typ == 1:
                    s.sendall(b"\x20\x02\x00\x00")                    # CONNACK
                elif typ == 3:
                    tl = int.from_bytes(body[:2], "big")
                    self.got.append((body[2:2 + tl].decode(), body[2 + tl:].decode()))
                elif typ == 8:
                    s.sendall(b"\x90\x03" + body[:2] + b"\x00")        # SUBACK
                elif typ == 12:
                    s.sendall(b"\xd0\x00")                              # PINGRESP
        except (EOFError, OSError):
            pass

    def messages(self, topic):
        return [json.loads(p) for t, p in self.got if t == topic]

    def close(self):
        self.ls.close()


def wait_for(fn, what, timeout=6.0):
    end = time.time() + timeout
    while time.time() < end:
        if fn():
            return
        time.sleep(0.25)
    raise AssertionError(f"timed out waiting for {what}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="./OpenSprinkler")
    ap.add_argument("--port", type=int, default=18081)
    args = ap.parse_args()

    with DemoServer(Path(args.binary).resolve(), args.port):
        c = Client(args.port)

        # ---- discovery, no token -----------------------------------------------------------
        st, h, js = c.get("/api/v1")
        check(st == 200 and js["ok"] and js["api"] == 1 and js["product"] == "ViriDrop", f"info: {st} {js}")
        check(len(js["device_id"]) == 12 and js["zones"] >= 1 and js["outputs"] >= js["zones"], f"info fields: {js}")
        check(h.get("access-control-allow-origin") == "*", "CORS header")
        st, _, js2 = c.get("/api/v1/")
        check(st == 200 and js2["api"] == 1, "trailing slash")
        st, h, _ = c.raw("OPTIONS", "/api/v1/zones/1/run")
        check(st == 204 and "Authorization" in h.get("access-control-allow-headers", ""), f"preflight {st}")

        # ---- tokens (guest codes) ------------------------------------------------------------
        st, _, js = c.get("/api/v1/status")
        check(st == 401 and js["error"]["code"] == "no_token", f"no token: {st} {js}")
        st, _, js = c.get("/api/v1/status", token="0" * 32)
        check(st == 401 and js["error"]["code"] == "bad_token", f"bad token: {st} {js}")
        st, _, js = c.get("/api/v1/status", token="short")
        check(st == 401 and js["error"]["code"] == "bad_token", "short token")

        def make(name, lv):
            r = c.classic("ga", name=name, lv=lv)
            check(r and r.get("result") == 1 and len(r["code"]) == 32, f"guest {name}: {r}")
            return r["code"]

        view, run, full = make("View", 1), make("Run", 2), make("Full", 3)

        # Owner password is not a token.
        st, _, js = c.get("/api/v1/status", token=PASSWORD_HASH)
        check(st == 401, "owner password refused")

        # ---- reading -------------------------------------------------------------------------
        st, _, s = c.get("/api/v1/status", token=view)
        check(st == 200 and s["ok"], f"status {st} {s}")
        for k in ("rev", "config_rev", "now", "now_unix", "name", "enabled", "paused", "rain_delay", "weather",
                  "running", "queued", "next_run", "sensors", "devices", "alerts"):
            check(k in s, f"status lacks {k}")
        check(len(s["now"]) == 25 and s["now"][10] == "T", f"iso time {s['now']}")
        check(s["running"] == [] and s["queued"] == [] and s["enabled"] is True, "idle status")
        rev0 = s["rev"]
        st, _, s2 = c.get("/api/v1/status", token=view)
        check(s2["rev"] == rev0, "rev steady while nothing changes")

        st, _, z = c.get("/api/v1/zones", token=view)
        check(st == 200 and len(z["zones"]) >= 2, f"zones {z}")
        first = z["zones"][0]
        check(first["zone"] == 1 and first["name"] == "Zone 1" and first["running"] is False, f"zone 1 {first}")
        st, _, one = c.get("/api/v1/zones/2", token=view)
        check(st == 200 and one["zone"]["zone"] == 2, f"zone 2 {one}")
        st, _, js = c.get("/api/v1/zones/99", token=view)
        check(st == 404 and js["error"]["code"] == "zone_not_found", "zone 99")
        st, _, js = c.get("/api/v1/zones/abc", token=view)
        check(st == 404, "zone abc")

        st, _, p = c.get("/api/v1/programs", token=view)
        check(st == 200 and p["programs"] == [], f"no programs {p}")
        st, _, js = c.get("/api/v1/programs/1", token=view)
        check(st == 404 and js["error"]["code"] == "program_not_found", "program 1 missing")
        st, _, d = c.get("/api/v1/devices", token=view)
        check(st == 200 and d["devices"] == [], f"devices {d}")
        st, _, js = c.get("/api/v1/devices/rg", token=view)
        check(st == 404 and js["error"]["code"] == "device_not_found", "no gauge")

        st, _, js = c.post("/api/v1/status", token=view, body={})
        check(st == 405 and js["error"]["code"] == "use_get", "POST on a read")
        # History (step 4): checks on what can be asked; entries are checked after zones have run.
        st, _, h = c.get("/api/v1/history", token=view)
        check(st == 200 and h["ok"] and isinstance(h["entries"], list) and h["more"] in (True, False), f"history {st} {h}")
        check(h["from"][:10] == h["to"][:10], f"history defaults to today {h['from']} {h['to']}")
        check(c.get("/api/v1/history")[0] == 401, "history needs a token")
        for bad in ["days=0", "days=31", "days=x", "limit=0", "limit=201", "type=bogus", "from=2026-02-30",
                    "from=2026-12-20&to=2026-12-01", "from=2026-01-01&to=2026-03-01", "from=12/20/2026"]:
            st, _, js = c.get(f"/api/v1/history?{bad}", token=view)
            check(st == 400 and js["error"]["code"] == "bad_parameter" and js["error"]["message"], f"history {bad}: {st} {js}")
        st, _, h7 = c.get("/api/v1/history?days=7", token=view)
        check(st == 200 and h7["to"][:10] == h["to"][:10], "history days=7")
        st, _, _ = c.post("/api/v1/history", token=full)
        check(st == 405, "history is GET only")
        st, _, js = c.get("/api/v1/nope", token=view)
        check(st == 404 and js["error"]["code"] == "not_found", "unknown path")

        # Token in the query string also works.
        st, _, js = c.get(f"/api/v1/status?token={view}")
        check(st == 200, "token in query")

        # ---- levels and methods ----------------------------------------------------------------
        st, _, js = c.post("/api/v1/zones/1/run", token=view, body={"minutes": 1})
        check(st == 403 and js["error"]["code"] == "level_too_low", f"view can't run: {st} {js}")
        st, _, js = c.get("/api/v1/zones/1/run?minutes=1", token=run)
        check(st == 405 and js["error"]["code"] == "use_post", "GET action without do=1")
        st, _, js = c.post("/api/v1/controller", token=run, body={"enabled": False})
        check(st == 403, "run can't turn controller off")
        st, _, js = c.get("/api/v1/controller?enabled=false&do=1", token=full)
        check(st == 405, "controller is POST only, even with do=1")

        # ---- running zones ---------------------------------------------------------------------
        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={})
        check(st == 400 and js["error"]["code"] == "bad_parameter", "run without a time")
        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={"minutes": 1081})
        check(st == 400, "run longer than 18 h")
        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={"minutes": "ten"})
        check(st == 400, "minutes not a number")
        st, _, js = c.post("/api/v1/zones/1/run", token=run, body='{"minutes": 2', ctype="application/json")
        check(st == 400 and js["error"]["code"] == "bad_json", f"broken JSON: {st} {js}")

        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={"minutes": 2})
        check(st == 200 and js["ok"] and js["zone"] == 1 and js["seconds"] == 120, f"run zone 1: {st} {js}")

        def zone1_running():
            _, _, s = c.get("/api/v1/status", token=view)
            return any(r["zone"] == 1 for r in s["running"])
        wait_for(zone1_running, "zone 1 to start")
        _, _, s = c.get("/api/v1/status", token=view)
        r1 = [r for r in s["running"] if r["zone"] == 1][0]
        check(0 < r1["remaining_s"] <= 120 and r1["total_s"] == 120 and r1["program"] is None, f"running entry {r1}")
        check(s["rev"] != rev0, "rev moved when a zone started")

        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={"seconds": 30})
        check(st == 409 and js["error"]["code"] == "already_running", f"already running {st} {js}")

        # GET with do=1 and a form body both work for Run-level actions.
        st, _, js = c.get("/api/v1/zones/2/run?minutes=1&do=1", token=run)
        check(st == 200 and js["zone"] == 2, f"GET do=1: {st} {js}")
        _, _, s = c.get("/api/v1/status", token=view)
        check(any(q["zone"] == 2 for q in s["queued"]) or any(r["zone"] == 2 for r in s["running"]), f"zone 2 queued: {s}")
        st, _, js = c.post("/api/v1/zones/3/run", token=run, body="seconds=45", ctype="application/x-www-form-urlencoded")
        check(st == 200 and js["seconds"] == 45, f"form body: {st} {js}")

        st, _, js = c.post("/api/v1/zones/2/stop", token=run)
        check(st == 200 and js["zone"] == 2, f"stop zone 2 {st} {js}")
        st, _, js = c.post("/api/v1/zones/2/stop", token=run)
        check(st == 409 and js["error"]["code"] == "not_running", "stop idle zone")

        st, _, js = c.post("/api/v1/stop", token=run)
        check(st == 200 and 1 in js["stopped"] and 3 in js["cleared"], f"stop all {js}")
        wait_for(lambda: c.get("/api/v1/status", token=view)[2]["running"] == [], "everything to stop")

        # A zone started right after a stop goes straight on (not queued behind the stopped run).
        c.post("/api/v1/zones/1/run", token=run, body={"minutes": 5})
        wait_for(zone1_running, "zone 1 to start again")
        c.post("/api/v1/stop", token=run)
        from datetime import datetime as _dt
        def soon(js):   # starts within 3 s (the next tick, plus any station delay), not after the stopped run
            return (_dt.fromisoformat(js["starts"]) - _dt.fromisoformat(c.get("/api/v1/status", token=view)[2]["now"])).total_seconds() <= 3
        st, _, js = c.post("/api/v1/zones/2/run", token=run, body={"seconds": 30}, retry=False)
        check(st == 200 and soon(js), f"zone 2 starts at once after stop all {js}")
        time.sleep(0.6)
        c.post("/api/v1/zones/2/stop", token=run, retry=False)
        time.sleep(0.6)
        st, _, js = c.post("/api/v1/zones/3/run", token=run, body={"seconds": 30}, retry=False)
        check(st == 200 and soon(js), f"zone 3 starts at once after a zone stop {js}")
        time.sleep(0.6)
        c.post("/api/v1/stop", token=run, retry=False)
        wait_for(lambda: c.get("/api/v1/status", token=view)[2]["running"] == [], "everything to stop again")

        # queue=false starts now, ahead of anything else.
        c.post("/api/v1/zones/1/run", token=run, body={"minutes": 1})
        st, _, js = c.post("/api/v1/zones/2/run", token=run, body={"minutes": 1, "queue": False})
        check(st == 200, "queue false")
        wait_for(lambda: [r["zone"] for r in c.get("/api/v1/status", token=view)[2]["running"]] == [2], "zone 2 alone")
        c.post("/api/v1/stop", token=run)

        # ---- run several -------------------------------------------------------------------------
        st, _, js = c.post("/api/v1/zones/run", token=run, body={"zones": [{"zone": 2, "minutes": 1}, {"zone": 1, "seconds": 30}]})
        check(st == 200 and [x["zone"] for x in js["zones"]] == [1, 2] and js["total_s"] == 90, f"run several {st} {js}")
        c.post("/api/v1/stop", token=run)
        st, _, js = c.post("/api/v1/zones/run", token=run, body={"all": True, "minutes": 1})
        check(st == 200 and len(js["zones"]) == len(z["zones"]), f"run all {st} {js}")
        c.post("/api/v1/stop", token=run)
        st, _, js = c.post("/api/v1/zones/run", token=run, body={"zones": [{"zone": 99, "minutes": 1}]})
        check(st == 404, "run several bad zone")
        st, _, js = c.post("/api/v1/zones/run", token=run, body="all=1", ctype="application/x-www-form-urlencoded")
        check(st == 400, "run all without a time")

        # ---- rain delay and pause ------------------------------------------------------------------
        st, _, js = c.post("/api/v1/rain-delay", token=run, body={"hours": 24})
        check(st == 200 and js["active"] is True and js["until"], f"rain delay {js}")
        _, _, s = c.get("/api/v1/status", token=view)
        check(s["rain_delay"]["active"] is True, "status shows rain delay")
        st, _, js = c.post("/api/v1/rain-delay", token=run, body={"hours": 721})
        check(st == 400, "delay too long")
        st, _, js = c.post("/api/v1/rain-delay", token=run, body={"hours": 0})
        check(st == 200 and js["active"] is False and js["until"] is None, "cancel delay")

        c.post("/api/v1/zones/1/run", token=run, body={"minutes": 3})
        st, _, js = c.post("/api/v1/pause", token=run, body={"minutes": 5})
        check(st == 200 and js["active"] is True, f"pause {js}")
        _, _, s = c.get("/api/v1/status", token=view)
        check(s["paused"]["active"] is True and s["running"] == [], f"paused status {s['paused']} {s['running']}")
        st, _, js = c.post("/api/v1/pause", token=run, body={"minutes": 0})
        check(st == 200 and js["active"] is False, "resume")
        st, _, js = c.post("/api/v1/pause", token=run, body={})
        check(st == 400, "pause without a time")
        c.post("/api/v1/stop", token=run)

        # ---- controller off/on (Full) ----------------------------------------------------------------
        st, _, js = c.post("/api/v1/controller", token=full, body={"enabled": False})
        check(st == 200 and js["enabled"] is False, "controller off")
        st, _, js = c.post("/api/v1/zones/1/run", token=run, body={"minutes": 1})
        check(st == 409 and js["error"]["code"] == "controller_off", "run while off")
        st, _, js = c.post("/api/v1/controller", token=full, body={"enabled": True})
        check(st == 200 and js["enabled"] is True, "controller on")

        # ---- programs (one made with the classic command) ---------------------------------------------
        n = len(z["zones"])
        durations = [600, 300] + [0] * (n - 2)
        v = f"[1,127,0,[480,0,0,0],{json.dumps(durations).replace(' ', '')}]"
        r = c.classic("cp", pid=-1, v=v, name="Lawn \"front\"")
        check(r and r.get("result") == 1, f"classic program add: {r}")
        st, _, p = c.get("/api/v1/programs", token=view)
        check(st == 200 and len(p["programs"]) == 1, f"programs {p}")
        prog = p["programs"][0]
        check(prog["name"] == "Lawn 'front'" and prog["enabled"] is True and prog["zones"] == [1, 2] and prog["total_s"] == 900, f"program {prog}")
        check(prog["next_start"] and prog["next_start"][11:16] == "08:00", f"next start {prog['next_start']}")
        st, _, s = c.get("/api/v1/status", token=view)
        check(s["next_run"] and s["next_run"]["program"] == 1, f"next run {s['next_run']}")
        st, _, one = c.get("/api/v1/programs/1", token=view)
        check(one["program"]["zone_times"] == [{"zone": 1, "seconds": 600}, {"zone": 2, "seconds": 300}], f"zone times {one}")

        st, _, js = c.post("/api/v1/programs/1/enable", token=run, body={"on": False})
        check(st == 403, "enable needs Full")
        st, _, js = c.post("/api/v1/programs/1/enable", token=full, body={"on": False})
        check(st == 200 and js["enabled"] is False, "program off")
        _, _, one = c.get("/api/v1/programs/1", token=view)
        check(one["program"]["enabled"] is False and one["program"]["next_start"] is None, f"disabled program {one}")
        c.post("/api/v1/programs/1/enable", token=full, body={"on": True})

        st, _, js = c.post("/api/v1/programs/1/run", token=run, body={"weather_adjust": False})
        check(st == 200 and js["program"] == 1 and js["weather_adjust"] is False, f"run program {st} {js}")
        # (A program started by hand is queued as a one-off run, so its entries show "program": null.)
        wait_for(lambda: any(x["zone"] == 1 for x in c.get("/api/v1/status", token=view)[2]["running"]), "program 1 zone running")
        c.post("/api/v1/stop", token=run)

        # ---- names are escaped -----------------------------------------------------------------------
        r = c.classic("cs", s0='Back "beds" \\ 1')
        st, _, z2 = c.get("/api/v1/zones/1", token=view)
        check(z2["zone"]["name"] == "Back 'beds' / 1", f"name {z2}")   # the classic /cs replaces " and \\

        # ---- rate limits -------------------------------------------------------------------------------
        burst = make("Burst", 2)
        codes = [c.get("/api/v1/status", token=burst, retry=False)[0] for _ in range(7)]
        check(codes[:5] == [200] * 5 and 429 in codes[5:], f"read burst {codes}")
        st, h, js = c.get("/api/v1/status", token=burst, retry=False)
        if st == 429:
            check(js["error"]["code"] == "rate_limited" and int(h["retry-after"]) >= 1, "429 body + Retry-After")
        time.sleep(3)
        results = []
        for i in range(13):   # 2 requests a second keeps under the read limit; actions refill 1 per 6 s
            st, _, js = c.post("/api/v1/zones/run", token=burst, body={"zones": [{"zone": 1, "seconds": 5}]}, retry=False)
            results.append(st)
            if st == 429:
                check(js["error"]["code"] == "rate_limited", "action 429 code")
                break
            time.sleep(0.5)
        check(10 <= results.count(200) <= 11 and results[-1] == 429, f"action limit {results}")
        time.sleep(1)
        c.post("/api/v1/stop", token=run)

        # ---- integration tokens (step 3) ------------------------------------------------------------
        st, _, js = c.get("/api/v1/tokens", token=run)
        check(st == 403, "tokens need Full")
        st, _, js = c.get("/api/v1/tokens", token=full)
        check(st == 200 and js["tokens"] == [] and js["free"] == 4, f"no tokens yet {js}")
        st, _, js = c.post("/api/v1/tokens", token=full, body={"name": "RTI XP-8", "level": "run"})
        check(st == 200 and js["id"] >= 8 and js["level"] == "run" and len(js["token"]) == 32, f"make token {st} {js}")
        rti, rti_id = js["token"], js["id"]
        st, _, js = c.get("/api/v1/status", token=rti)
        check(st == 200, "new token works")
        st, _, js = c.post("/api/v1/zones/1/run", token=rti, body={"seconds": 5})
        check(st == 200, "run token can run")
        c.post("/api/v1/stop", token=rti)
        st, _, js = c.post("/api/v1/controller", token=rti, body={"enabled": True})
        check(st == 403, "run token can't turn the controller off/on")
        st, _, js = c.get("/api/v1/tokens", token=full)
        check([t["name"] for t in js["tokens"]] == ["RTI XP-8"] and js["tokens"][0]["last_used"] and js["free"] == 3, f"token list {js}")
        check("token" not in js["tokens"][0], "list never shows the code")
        st, _, js = c.get("/api/v1/tokens?name=x&level=run&do=1", token=full)
        check(st == 200 and "tokens" in js, "GET lists, never creates")
        st, _, js = c.post("/api/v1/tokens", token=full, body={"level": "run"})
        check(st == 400, "token needs a name")
        st, _, js = c.post("/api/v1/tokens", token=full, body={"name": "x", "level": "boss"})
        check(st == 400, "bad level")
        st, _, js = c.post("/api/v1/tokens", token=full, body={"name": "y" * 25, "level": "view"})
        check(st == 400, "name too long")
        view_tok = c.post("/api/v1/tokens", token=full, body={"name": "Dashboard", "level": "view"})[2]["token"]
        st, _, js = c.post("/api/v1/tokens", token=view_tok, body={"name": "z", "level": "view"})
        check(st == 403, "view token can't make tokens")
        c.post("/api/v1/tokens", token=full, body={"name": "HA", "level": "full"})
        c.post("/api/v1/tokens", token=full, body={"name": "Shortcut", "level": "run"})
        st, _, js = c.post("/api/v1/tokens", token=full, body={"name": "Fifth", "level": "view"})
        check(st == 409 and js["error"]["code"] == "tokens_full", f"only 4 tokens {st} {js}")
        # Owners see them in /jg with kind 2; people keep their own 8 slots.
        jg = c.classic("jg")["guests"]
        kinds = {g["name"]: g["kind"] for g in jg}
        check(kinds.get("RTI XP-8") == 2 and kinds.get("View") == 1, f"/jg kinds {kinds}")
        people = sum(1 for g in jg if g["kind"] == 1)
        for i in range(8 - people):
            check(c.classic("ga", name=f"Person {i}", lv=1)["result"] == 1, "fill people slots")
        check(c.classic("ga", name="Ninth", lv=1)["result"] != 1, "people slots are full at 8")
        r = c.classic("ga", name="Viatoken", lv=2, kind=2)
        check(r["result"] != 1, "token slots full via /ga too")
        # Deleting.
        st, _, js = c.post(f"/api/v1/tokens/{rti_id}/delete", token=full)
        check(st == 200 and js["deleted"] is True, f"delete token {js}")
        st, _, js = c.get("/api/v1/status", token=rti)
        check(st == 401, "deleted token refused")
        st, _, js = c.post("/api/v1/tokens/0/delete", token=full)
        check(st == 404 and js["error"]["code"] == "token_not_found", "people can't be deleted through /tokens")
        st, _, js = c.get(f"/api/v1/tokens/{rti_id}/delete?do=1", token=full)
        check(st == 405, "delete is POST only")
        r = c.classic("ga", name="Viaga", lv=2, kind=2)
        check(r["result"] == 1 and r["gid"] >= 8, f"/ga kind=2 makes a token {r}")

        # ---- history entries (step 4) -----------------------------------------------------------
        def runs():
            return c.get("/api/v1/history?type=run&limit=200", token=view)[2]
        wait_for(lambda: runs()["total"] >= 2, "zone runs to reach the history")
        h = runs()
        check(all(e["type"] == "run" for e in h["entries"]), "type=run filter")
        e = h["entries"][0]
        check(e["zone"] >= 1 and isinstance(e["name"], str) and e["seconds"] >= 0, f"run entry {e}")
        from datetime import datetime
        ts = lambda iso: datetime.fromisoformat(iso).timestamp()
        check(ts(e["end"]) - ts(e["start"]) == e["seconds"], f"start + seconds = end {e}")
        check(e["source"] in ("manual", "run_once", "program") and ("program" in e), f"run source {e}")
        check(any(x["zone"] == 1 and x["source"] == "manual" and x["program"] is None for x in h["entries"]),
              "a manual zone 1 run is listed")
        check(any(x["zone"] == 2 and x["seconds"] < 30 for x in h["entries"]), "a run cut short by stop is still logged")
        ends = [ts(x["end"]) for x in h["entries"]]
        check(ends == sorted(ends, reverse=True), "newest first")
        st, _, one = c.get("/api/v1/history?type=run&limit=1", token=view)
        check(st == 200 and len(one["entries"]) == 1 and one["more"] is True and one["total"] == h["total"], f"limit=1 {one}")
        check(one["entries"][0] == h["entries"][0], "limit keeps the newest")
        today = h["to"][:10]
        st, _, d = c.get(f"/api/v1/history?from={today}&to={today}&type=run", token=view)
        check(st == 200 and d["total"] == h["total"], "from/to for today")
        st, _, d = c.get("/api/v1/history?from=2020-01-01&to=2020-01-02", token=view)
        check(st == 200 and d["total"] == 0 and d["entries"] == [] and d["more"] is False, "an empty day")
        st, _, d = c.get("/api/v1/history?type=rain_delay", token=view)
        check(st == 200 and all(x["type"] == "rain_delay" and x["seconds"] >= 0 for x in d["entries"]), f"rain delays {d}")

        # ---- MQTT status (step 4) -------------------------------------------------------------------
        broker = FakeBroker(args.port + 2)
        try:
            cfg = {"en": 1, "host": "127.0.0.1", "port": args.port + 2, "user": "", "pass": "", "pubt": "viridrop", "subt": ""}
            check(c.classic("co", mqtt=json.dumps(cfg))["result"] == 1, "turn MQTT on")
            wait_for(lambda: broker.messages("viridrop/api/status"), "first MQTT status", timeout=10)
            first = broker.messages("viridrop/api/status")[-1]
            check(first["ok"] and "running" in first and "alerts" in first, f"MQTT status is the /status object {first}")
            c.post("/api/v1/zones/1/run", token=run, body={"seconds": 2})
            wait_for(lambda: any(m["running"] for m in broker.messages("viridrop/api/status")), "MQTT status with zone 1 on")
            wait_for(lambda: not broker.messages("viridrop/api/status")[-1]["running"], "MQTT status after zone 1 ends", timeout=10)
            msgs = broker.messages("viridrop/api/status")
            revs = [m["rev"] for m in msgs]
            check(revs == sorted(revs) and len(set(revs)) == len(revs), f"one message per change {revs}")
            check(c.get("/api/v1/status", token=view)[2]["rev"] == msgs[-1]["rev"], "MQTT rev matches /status")
            time.sleep(2.5)
            check(len(broker.messages("viridrop/api/status")) == len(msgs), "nothing sent while nothing changes")
        finally:
            c.classic("co", mqtt=json.dumps({"en": 0, "host": "", "port": 1883, "user": "", "pass": "", "pubt": "", "subt": ""}))
            broker.close()

        # ---- weather station (2.2.1(129)): a pretend bridge report (test builds only) ----
        check(c.get("/api/v1/devices/wx", token=view)[0] == 404, "no weather station yet")
        check(c.classic("cwx", en=1, wdon=1, wdmph=15, frzon=1, frzf=37)["result"] == 1, "turn the station on")
        check(c.classic("cwx", sim=1, nos=1)["result"] == 1, "bridge checks in without a reading")
        st_, _, sj = c.get("/api/v1/status", token=view)
        wxd = [d for d in sj["devices"] if d["id"] == "wx"]
        check(wxd and wxd[0]["online"] is False and wxd[0]["temperature"] is None, f"station listed, no reading yet {wxd}")
        check(any(a["code"] == "sensor_not_heard" and a["message"] for a in sj["alerts"]), "alert: sensor not heard")
        check(c.classic("cwx", sim=1, t=1540, w=134, rc=13194)["result"] == 1, "first reading")
        check(c.classic("cwx", sim=1, t=1540, w=134, rc=13206, lb=1)["result"] == 1, "rain since, battery low")
        st_, _, d = c.get("/api/v1/devices/wx", token=view)
        dv = d["device"]
        check(st_ == 200 and dv["type"] == "weather_station" and dv["online"] and dv["readings"]["temperature"]["f"] == 59.7, f"station device {dv}")
        rd = dv["readings"]
        check(rd["humidity_percent"] == 42 and rd["wind"]["mph"] == 3.0 and rd["wind_from"]["compass"] == "NNW", f"readings {rd}")
        check(rd["pressure"]["inhg"] == 29.92 and rd["rain_24h"]["in"] == 0.12 and rd["uv_index"] == 2, f"pressure and rain {rd}")
        check(dv["sensor"]["model"] == "Ecowitt WS69" and dv["sensor"]["id"] == 36, f"sensor {dv['sensor']}")
        check(dv["pause_when_windy"] == {"on": True, "mph": 15, "last_set": None}, f"wind rule {dv['pause_when_windy']}")
        st_, _, sj = c.get("/api/v1/status", token=view)
        check(not any(a.get("device") == "wx" and a["code"] == "sensor_not_heard" for a in sj["alerts"]), "sensor heard now")
        check(any(a.get("device") == "wx" and a["code"] == "device_battery_low" for a in sj["alerts"]), "battery low alert")
        check(any(x["id"] == "wx" for x in c.get("/api/v1/devices", token=view)[2]["devices"]), "listed in /devices")
        # windy -> rain delay of about an hour
        c.post("/api/v1/rain-delay", token=run, body={"hours": 0})
        check(c.classic("cwx", sim=1, t=1540, w=900, rc=13206)["result"] == 1, "windy reading")
        st_, _, sj = c.get("/api/v1/status", token=view)
        check(sj["rain_delay"] is not None, f"windy pauses watering {sj['rain_delay']}")
        w = c.classic("jwx")
        check(w["rules"]["wind"]["last"] > 0, "windy pause recorded")
        c.post("/api/v1/rain-delay", token=run, body={"hours": 0})
        check(c.classic("cwx", sim=1, t=-200, w=0, rc=13206)["result"] == 1, "freezing reading")
        check(c.get("/api/v1/status", token=view)[2]["rain_delay"] is not None, "freezing pauses watering")
        check(c.classic("jwx")["rules"]["freeze"]["last"] > 0, "freeze pause recorded")
        c.post("/api/v1/rain-delay", token=run, body={"hours": 0})
        check(c.classic("cwx", en=0, unpair=1, wdon=0, frzon=0)["result"] == 1, "station off again")

        # A deleted token stops working at once.
        guests = c.classic("jg")["guests"]
        gid = [g["gid"] for g in guests if g["name"] == "View"][0]
        c.classic("dg", gid=gid)
        st, _, js = c.get("/api/v1/status", token=view)
        check(st == 401, "deleted token")

    print(f"api_v1_contract: {CHECKS} checks passed")


if __name__ == "__main__":
    main()
