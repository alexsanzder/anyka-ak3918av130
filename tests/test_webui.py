#!/usr/bin/env python3
"""Host test for gp5_webui: auth, PTZ API, /update validation.

Builds nothing; run `gcc -O2 -o /tmp/gp5_webui_host gp5_webui.c -lm` first (or
pass the binary as argv[1]). Uses a scratch dir with fake ptz FIFO/pos/pid and
GP5_FLASH_DRYRUN=1, so no flash, wpa_supplicant or /conf is touched.
"""
import hashlib, json, os, signal, subprocess, sys, tempfile, time, urllib.request, urllib.error

BIN = sys.argv[1] if len(sys.argv) > 1 else "/tmp/gp5_webui_host"
HERE = os.path.dirname(os.path.abspath(__file__))
T = tempfile.mkdtemp(prefix="webtest")
PORT = 18080
TOK = "tok_0123456789abcdef0123456789ab"
fails = 0


def check(name, cond, extra=""):
    global fails
    print(("PASS " if cond else "FAIL ") + name + (" " + str(extra) if not cond else ""))
    fails += not cond


def req(method, path, body=None, tok=TOK, headers=None, raw=False):
    h = dict(headers or {})
    if tok:
        h["Authorization"] = "Bearer " + tok
    data = body if isinstance(body, bytes) else (json.dumps(body).encode() if body is not None else None)
    r = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", data=data, method=method, headers=h)
    try:
        with urllib.request.urlopen(r, timeout=10) as resp:
            return resp.status, resp.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


def write(name, text):
    with open(os.path.join(T, name), "w") as f:
        f.write(text)


os.mkfifo(os.path.join(T, "ptz_cmd"))
write("ptz_pos", "pan_step=1 pan_deg=177 tilt_step=2 tilt_deg=42 speed=6 moving=0\n")
sleeper = subprocess.Popen(["sleep", "600"])
write("ptz.pid", f"{sleeper.pid}\n")
fifo_hold = os.open(os.path.join(T, "ptz_cmd"), os.O_RDWR | os.O_NONBLOCK)  # daemon's O_RDWR
os.makedirs(os.path.join(T, "bin"))
write("bin/flashcp_static", "#!/bin/sh\n")
os.system(f"cp {HERE}/../gp5_flash.sh {T}/bin/ && chmod +x {T}/bin/*")

env = dict(os.environ, GP5_WEBUI_PORT=str(PORT), GP5_PTZ_CMD=f"{T}/ptz_cmd",
           GP5_PTZ_POS=f"{T}/ptz_pos", GP5_PTZ_PID=f"{T}/ptz.pid", GP5_UPDATE_DIR=T,
           GP5_APP_BIN=f"{T}/bin", GP5_FLASH_DRYRUN="1", GP5_WEBUI_CONF=f"{T}/wifi.conf",
           GP5_WEBUI_TOKEN_FILE=f"{T}/token")
log = open(os.path.join(T, "webui.log"), "w")
srv = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
time.sleep(0.7)

try:
    # --- no token file = locked
    check("no token file: GET /ptz 401", req("GET", "/ptz")[0] == 401)
    check("no token file: POST /wifi 401", req("POST", "/wifi", b"ssid=a&psk=12345678")[0] == 401)
    write("token", TOK + "\n")
    # short token is not accepted either
    write("token", "short\n")
    check("short token file: still locked", req("GET", "/ptz", tok="short")[0] == 401)
    write("token", TOK + "\n")

    check("GET / open (no token)", req("GET", "/", tok=None)[0] == 200)
    check("GET /ptz without header 401", req("GET", "/ptz", tok=None)[0] == 401)
    check("GET /ptz wrong token 401", req("GET", "/ptz", tok=TOK[:-1] + "X")[0] == 401)
    check("GET /ptz prefix of token 401", req("GET", "/ptz", tok=TOK[:-3])[0] == 401)
    check("POST /wifi no token 401", req("POST", "/wifi", b"ssid=a&psk=12345678", tok=None)[0] == 401)
    check("POST /update no token 401", req("POST", "/update", b"x", tok=None)[0] == 401)

    c, b = req("GET", "/ptz")
    j = json.loads(b) if c == 200 else {}
    check("GET /ptz 200 + fields", c == 200 and j == {"pan_deg": 177, "tilt_deg": 42, "pan_max_deg": 355,
                                                      "tilt_max_deg": 85, "moving": False}, (c, b))
    write("ptz_pos", "pan_step=1 pan_deg=10 tilt_step=2 tilt_deg=5 speed=6 moving=1\n")
    check("moving flag", json.loads(req("GET", "/ptz")[1]).get("moving") is True)

    def fifo():
        try:
            return os.read(fifo_hold, 256).decode()
        except BlockingIOError:
            return ""

    fifo()
    check("POST pan 202", req("POST", "/ptz", {"pan_deg": 90})[0] == 202)
    check("  fifo got pan 90", fifo() == "pan 90\n")
    check("POST pan+tilt 202", req("POST", "/ptz", {"pan_deg": 12.4, "tilt_deg": 85})[0] == 202)
    check("  fifo got both", fifo() == "pan 12\ntilt 85\n")
    check("POST home 202", req("POST", "/ptz", {"home": True})[0] == 202)
    check("  fifo got home", fifo() == "home\n")
    for name, body in [("pan too big", {"pan_deg": 356}), ("pan negative", {"pan_deg": -1}),
                       ("tilt too big", {"tilt_deg": 86}), ("pan string", {"pan_deg": "90"}),
                       ("pan null", {"pan_deg": None}), ("empty object", {}),
                       ("home + pan", {"home": True, "pan_deg": 1}), ("pan NaN", b'{"pan_deg": NaN}'),
                       ("pan inf", b'{"pan_deg": inf}'), ("not json", b"hello")]:
        c, _ = req("POST", "/ptz", body)
        check(f"400 {name}", c == 400, c)
    check("nothing leaked to fifo on 400s", fifo() == "")

    # daemon gone -> 503
    os.kill(sleeper.pid, signal.SIGKILL); sleeper.wait()
    check("GET /ptz 503 daemon down", req("GET", "/ptz")[0] == 503)
    check("POST /ptz 503 daemon down", req("POST", "/ptz", {"pan_deg": 1})[0] == 503)
    sleeper = subprocess.Popen(["sleep", "600"]); write("ptz.pid", f"{sleeper.pid}\n")

    # wifi validation goes through auth then input checks
    c, _ = req("POST", "/wifi", b"ssid=&psk=1")
    check("POST /wifi authed bad input -> 400", c == 400, c)

    # --- /update
    check("GET /update idle", json.loads(req("GET", "/update")[1])["state"] == "idle")
    img = b"hsqs" + os.urandom(65536 - 4)
    md5 = hashlib.md5(img).hexdigest()
    H = {"X-Image-MD5": md5}
    check("update: missing md5 400", req("POST", "/update", img)[0] == 400)
    check("update: bad md5 400", req("POST", "/update", img, headers={"X-Image-MD5": "0" * 32})[0] == 400)
    check("update: not squashfs 400", req("POST", "/update", b"XXXX" + img[4:], headers={"X-Image-MD5": hashlib.md5(b"XXXX" + img[4:]).hexdigest()})[0] == 400)
    check("update: too small 400", req("POST", "/update", b"hsqs" * 10, headers=H)[0] == 400)
    check("update: size not multiple of 4096 400", req("POST", "/update", img + b"x",
                                                       headers={"X-Image-MD5": hashlib.md5(img + b"x").hexdigest()})[0] == 400)
    c, b = req("POST", "/update", b"\0" * (0x4A0000 + 4096), headers=H)
    check("update: > partition 413", c == 413, (c, b))
    check("no flash after rejects", not os.path.exists(os.path.join(T, "gp5_update.state")))
    c, b = req("POST", "/update", img, headers=H)
    check("update: good image 202", c == 202, (c, b))
    time.sleep(2)
    st = json.loads(req("GET", "/update")[1])["state"]
    check("update: helper ran (dryrun)", st.startswith("dryrun"), st)
    check("update: image file in place", open(os.path.join(T, "gp5_app.new"), "rb").read() == img)
    # no flashcp call in dryrun
    check("update: flashcp never called in dryrun", not os.path.exists(os.path.join(T, "flash.calls")))

    # busy
    write("gp5_update.state", "writing\n")
    check("update while writing -> 409", req("POST", "/update", img, headers=H)[0] == 409)
    write("gp5_update.state", "idle\n")

    # token never in log
    logtxt = open(os.path.join(T, "webui.log")).read()
    check("token not in log", TOK not in logtxt)
finally:
    srv.terminate(); sleeper.kill()
    print("\nlog tail:\n" + open(os.path.join(T, "webui.log")).read()[-600:])
print("\nFAILED: %d" % fails if fails else "\nALL PASSED")
sys.exit(1 if fails else 0)
