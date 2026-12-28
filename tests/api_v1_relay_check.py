#!/usr/bin/env python3
"""
ViriDrop API v1 through the remote-access relay (cloud.viridrop.com), end to end on this machine.

Runs a built relay (OpenThings request proxy, the pinned commit in ViriDrop-Weather's
deploy/setup-droplet.sh) and the Linux demo firmware connected to it, then sends v1 calls to
/forward/v1/<device key>/api/v1/... and checks the token, method and body all reach the controller.
Not part of `make test-api` (it needs Node and a relay build). Rerun it before moving the relay pin:

  git clone https://github.com/OpenThingsIO/OpenThings-Framework-Request-Proxy /tmp/proxy
  (cd /tmp/proxy && git checkout <commit> && npm ci && npm run build)
  python3 tests/api_v1_relay_check.py --relay /tmp/proxy/dist/index.cjs --port 18080
"""
import argparse, hashlib, json, os, subprocess, sys, tempfile, time, urllib.error, urllib.parse, urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from api_contract import PASSWORD_HASH  # noqa: E402

KEY = "OT" + "0123456789abcdef0123456789abcd"   # a made-up device key, only for this test
CHECKS = 0


def check(cond, what):
    global CHECKS
    CHECKS += 1
    if not cond:
        raise AssertionError(what)


def call(url, method="GET", body=None, headers=None):
    time.sleep(0.6)   # stay under the 2-per-second read limit
    r = urllib.request.Request(url, data=body.encode() if body is not None else None, method=method, headers=headers or {})
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(r, timeout=10) as resp:
            text = resp.read().decode()
            return resp.status, json.loads(text) if text.strip() else None
    except urllib.error.HTTPError as e:
        text = e.read().decode()
        return e.code, json.loads(text) if text.strip() else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--relay", required=True, help="the relay's dist/index.cjs")
    ap.add_argument("--binary", default="./OpenSprinkler")
    ap.add_argument("--port", type=int, default=18080, help="the demo firmware's HTTP port")
    args = ap.parse_args()
    data = tempfile.mkdtemp(prefix="relay-check-")
    local = f"http://127.0.0.1:{args.port}"
    env = dict(os.environ, AUTHENTICATION_PLUGIN="EnvironmentVariableAuthenticationPlugin", DEVICE_KEYS=KEY,
               HTTP_PORT="3100", WEBSOCKET_PORT="3101", HOST="127.0.0.1")
    relay = subprocess.Popen(["node", args.relay], env=env, stdout=open(f"{data}/relay.log", "w"), stderr=subprocess.STDOUT)
    fw = None

    def start_firmware():
        p = subprocess.Popen([str(Path(args.binary).resolve()), "-d", data], stdout=open(f"{data}/fw.log", "a"), stderr=subprocess.STDOUT)
        for _ in range(50):
            try:
                urllib.request.build_opener(urllib.request.ProxyHandler({})).open(f"{local}/jo?pw=x", timeout=2)
                return p
            except Exception:
                time.sleep(0.2)
        raise RuntimeError("demo firmware did not start")

    try:
        fw = start_firmware()
        otc = json.dumps({"en": 1, "token": KEY, "server": "127.0.0.1", "port": 3101})
        call(f"{local}/co?pw={PASSWORD_HASH}&otc={urllib.parse.quote(otc)}")
        fw.terminate(); fw.wait()
        # Remote access stays off while the factory password is set, and demo builds refuse /sp,
        # so write a password straight into the string options file (field 0).
        pw = hashlib.md5(b"relay-check").hexdigest()
        with open(f"{data}/sopts.dat", "r+b") as f:
            f.write(pw.encode() + b"\0")
        fw = start_firmware()
        relay_url = f"http://127.0.0.1:3100/forward/v1/{KEY}"
        for _ in range(30):
            if call(f"{relay_url}/jo?pw={pw}")[0] == 200:
                break
        else:
            raise AssertionError("the demo firmware never connected to the relay")
        token = call(f"{local}/ga?pw={pw}&name=Voice&lv=2")[1]["code"]
        auth = {"Authorization": "Bearer " + token}

        st, js = call(f"{relay_url}/api/v1")
        check(st == 200 and js["api"] == 1, f"info through the relay {st} {js}")
        st, js = call(f"{relay_url}/api/v1/status", headers=auth)
        check(st == 200 and js["ok"], f"Authorization header reaches the controller {st} {js}")
        st, js = call(f"{relay_url}/api/v1/status")
        check(st == 401 and js["error"]["code"] == "no_token" and js["error"]["message"], "no token is refused with a message")
        st, js = call(f"{relay_url}/api/v1/status?token={token}")
        check(st == 200, "token in the address")
        st, js = call(f"{relay_url}/api/v1/zones/1/run", "POST", json.dumps({"seconds": 20}), {**auth, "Content-Type": "application/json"})
        check(st == 200 and js["seconds"] == 20, f"POST with a JSON body {st} {js}")
        st, js = call(f"{relay_url}/api/v1/status", headers=auth)
        check(any(r["zone"] == 1 for r in js["running"] + js["queued"]), "zone 1 is running or about to")
        st, js = call(f"{relay_url}/api/v1/stop", "POST", "", auth)
        check(st == 200 and 1 in js["stopped"] + js["cleared"], f"stop with an empty body {js}")
        st, js = call(f"{relay_url}/api/v1/zones/2/run", "POST", "seconds=15", {**auth, "Content-Type": "application/x-www-form-urlencoded"})
        check(st == 200 and js["seconds"] == 15, f"POST with a form body {st} {js}")
        call(f"{relay_url}/api/v1/stop", "POST", None, auth)
        st, js = call(f"{relay_url}/api/v1/zones/1/run", "POST", '{"seconds":', {**auth, "Content-Type": "application/json"})
        check(st == 400 and js["error"]["code"] == "bad_json", "broken JSON gets the controller's error")
        st, js = call(f"{relay_url}/api/v1/history", headers=auth)
        check(st == 200 and any(e["type"] == "run" for e in js["entries"]), "history through the relay")
        st, _ = call(f"{relay_url}/api/v1/zones/1/run", "OPTIONS")
        check(st == 204, "CORS preflight is answered")
    finally:
        if fw:
            fw.terminate()
        relay.terminate()
    print(f"api_v1_relay_check: {CHECKS} checks passed")


if __name__ == "__main__":
    main()
