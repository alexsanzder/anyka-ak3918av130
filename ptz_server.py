#!/usr/bin/env python3
"""
GP5 PTZ Control Server
Serves a web UI with live video + pan/tilt controls.
Relays PTZ commands to the camera via telnet socket.

Usage: python3 ptz_server.py
Open: http://localhost:8080
"""

import http.server
import json
import re
import socket
import time
import threading
import urllib.parse
import os

CAM_HOST = os.environ.get('GP5_HOST')  # camera IP, required
if not CAM_HOST:
    raise SystemExit('set GP5_HOST to the camera IP')
CAM_PORT = 23
SERVE_PORT = int(os.environ.get('PTZ_PORT', '8080'))
GO2RTC_URL = 'http://localhost:1984'

HTML = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>GP5 Camera Control</title>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { background: #111; color: #eee; font-family: system-ui, sans-serif; }
  h1 { padding: 12px 16px; font-size: 16px; color: #aaa; border-bottom: 1px solid #333; }
  .layout { display: flex; flex-direction: column; align-items: center; gap: 16px; padding: 16px; }
  .video-wrap { width: 100%; max-width: 720px; aspect-ratio: 16/9; background: #000; border-radius: 8px; overflow: hidden; position: relative; }
  .video-wrap iframe, .video-wrap img { width: 100%; height: 100%; object-fit: contain; }
  .video-wrap .overlay { position: absolute; top: 8px; right: 8px; background: rgba(0,0,0,.6); padding: 4px 8px; border-radius: 4px; font-size: 12px; }
  .controls { display: flex; gap: 24px; align-items: center; flex-wrap: wrap; justify-content: center; }
  .dpad { display: grid; grid-template-columns: repeat(3, 56px); grid-template-rows: repeat(3, 56px); gap: 4px; }
  .dpad button { background: #222; border: 1px solid #444; color: #eee; border-radius: 8px; font-size: 20px; cursor: pointer; transition: background .1s; }
  .dpad button:active, .dpad button:hover { background: #0a84ff; border-color: #0a84ff; }
  .dpad button.empty { background: transparent; border: none; cursor: default; }
  .dpad button.home { font-size: 14px; }
  .sliders { display: flex; flex-direction: column; gap: 12px; min-width: 220px; }
  .slider-row { display: flex; flex-direction: column; gap: 4px; }
  .slider-row label { font-size: 12px; color: #888; display: flex; justify-content: space-between; }
  .slider-row input[type=range] { width: 100%; accent-color: #0a84ff; }
  .pos { background: #1a1a1a; border: 1px solid #333; border-radius: 8px; padding: 10px 16px; font-size: 13px; min-width: 160px; }
  .pos span { color: #0a84ff; font-weight: bold; }
  .status { font-size: 12px; color: #666; padding: 4px 0; height: 18px; }
  .stream-select { display: flex; gap: 8px; }
  .stream-select button { background: #222; border: 1px solid #444; color: #aaa; padding: 6px 12px; border-radius: 6px; cursor: pointer; font-size: 13px; }
  .stream-select button.active { background: #0a84ff22; border-color: #0a84ff; color: #0a84ff; }
</style>
</head>
<body>
<h1>GP5 · PTZ Control</h1>
<div class="layout">
  <div class="stream-select">
    <button class="active" onclick="setStream('gp5b_main',this)">Main 1080p</button>
    <button onclick="setStream('gp5b_sub',this)">Sub 360p</button>
  </div>
  <div class="video-wrap">
    <iframe id="stream" src="" style="width:100%;height:100%;border:0" allow="autoplay"></iframe>
    <div class="overlay" id="fps">●</div>
  </div>
  <div class="controls">
    <div class="dpad">
      <button class="empty"></button>
      <button data-dir="up" title="Tilt up (hold)">▲</button>
      <button class="empty"></button>
      <button data-dir="left" title="Pan left (hold)">◀</button>
      <button class="home" onclick="sendCmd('home')" title="Home">⌂</button>
      <button data-dir="right" title="Pan right (hold)">▶</button>
      <button class="empty"></button>
      <button data-dir="down" title="Tilt down (hold)">▼</button>
      <button class="empty"></button>
    </div>
    <div class="sliders">
      <div class="slider-row">
        <label>Pan <span id="pan-val">—°</span></label>
        <input type="range" id="pan-slider" min="0" max="355" value="177"
               oninput="document.getElementById('pan-val').textContent=this.value+'°'"
               onchange="sendCmd('pan '+this.value)">
      </div>
      <div class="slider-row">
        <label>Tilt <span id="tilt-val">—°</span></label>
        <input type="range" id="tilt-slider" min="0" max="85" value="42"
               oninput="document.getElementById('tilt-val').textContent=this.value+'°'"
               onchange="sendCmd('tilt '+this.value)">
      </div>
      <div class="slider-row">
        <label>Speed <span id="speed-val">6</span></label>
        <input type="range" id="speed-slider" min="1" max="10" value="6"
               oninput="document.getElementById('speed-val').textContent=this.value"
               onchange="sendCmd('speed '+this.value)">
      </div>
      <div class="status" id="status">ready - hold an arrow (or arrow keys) to move</div>
    </div>
    <div class="pos">
      <div>Pan: <span id="pos-pan">—</span></div>
      <div>Tilt: <span id="pos-tilt">—</span></div>
    </div>
  </div>
</div>
<script>
let currentStream = 'gp5b_main';

function setStream(name, btn) {
  currentStream = name;
  document.querySelectorAll('.stream-select button').forEach(b => b.classList.remove('active'));
  btn.classList.add('active');
  document.getElementById('stream').src = `http://${location.hostname}:1984/stream.html?src=${name}&mode=webrtc,mse`;
}

// hold-to-move: press = continuous move, release = stop (like the stock app)
let moving = null;
function startMove(dir) {
  if (moving === dir) return;
  moving = dir;
  sendCmd('move ' + dir + ' ' + document.getElementById('speed-slider').value);
}
function stopMove() {
  if (!moving) return;
  moving = null;
  sendCmd('stop');
}
document.querySelectorAll('.dpad button[data-dir]').forEach(b => {
  b.addEventListener('pointerdown', e => { e.preventDefault(); b.setPointerCapture(e.pointerId); startMove(b.dataset.dir); });
  ['pointerup', 'pointercancel', 'lostpointercapture'].forEach(ev => b.addEventListener(ev, stopMove));
});
const KEYS = {ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right'};
document.addEventListener('keydown', e => { if (KEYS[e.key]) { e.preventDefault(); startMove(KEYS[e.key]); } });
document.addEventListener('keyup',   e => { if (KEYS[e.key]) { e.preventDefault(); stopMove(); } });
window.addEventListener('blur', stopMove);

function sendCmd(cmd) {
  document.getElementById('status').textContent = '→ ' + cmd;
  fetch('/ptz?cmd=' + encodeURIComponent(cmd))
    .then(r => r.json())
    .then(d => {
      document.getElementById('status').textContent = d.ok ? '✓ ' + cmd : '✗ ' + d.error;
    }).catch(e => {
      document.getElementById('status').textContent = '✗ ' + e;
    });
}

function pollPos() {
  fetch('/pos')
    .then(r => r.json())
    .then(d => {
      document.getElementById('pos-pan').textContent  = d.pan_deg  + '° (' + d.pan_step  + ')';
      document.getElementById('pos-tilt').textContent = d.tilt_deg + '° (' + d.tilt_step + ')';
      document.getElementById('pan-val').textContent  = d.pan_deg  + '°';
      document.getElementById('tilt-val').textContent = d.tilt_deg + '°';
      if (document.activeElement.id !== 'pan-slider')  document.getElementById('pan-slider').value  = d.pan_deg;
      if (document.activeElement.id !== 'tilt-slider') document.getElementById('tilt-slider').value = d.tilt_deg;
    }).catch(() => {});
}

// start stream + poll position
setStream('gp5b_main', document.querySelector('.stream-select button'));
setInterval(pollPos, 700);
pollPos();
</script>
</body>
</html>
"""

class Cam:
    """One persistent telnet session to the camera; commands go out instantly
    (a new session per command costs ~1 s, which made 'stop' arrive late)."""
    def __init__(self):
        self.lock = threading.Lock()
        self.sock = None

    def _connect(self):
        s = socket.create_connection((CAM_HOST, CAM_PORT), timeout=3)
        s.settimeout(0.3)
        time.sleep(0.5)
        self._drain(s)
        self.sock = s

    @staticmethod
    def _drain(s):
        try:
            while s.recv(4096): pass
        except Exception: pass

    def _run(self, line, read_until=None):
        for attempt in (1, 2):
            try:
                if self.sock is None:
                    self._connect()
                self.sock.sendall(line.encode())
                if read_until is None:
                    return ''
                out, end = b'', time.time() + 2
                while time.time() < end and read_until.encode() not in out:
                    try:
                        chunk = self.sock.recv(4096)
                        if not chunk: raise OSError('closed')
                        out += chunk
                    except socket.timeout:
                        pass
                return out.decode(errors='replace')
            except OSError:
                try: self.sock.close()
                except Exception: pass
                self.sock = None
                if attempt == 2: raise

    def send(self, cmd):
        with self.lock:
            self._run(f'echo "{cmd}" > /tmp/ptz_cmd\n')

    def pos(self):
        with self.lock:
            self._drain(self.sock) if self.sock else None
            out = self._run('cat /tmp/ptz_pos; echo __END__\n', read_until='\n__END__')
        result = {}
        for part in out.split():
            if '=' in part:
                k, v = part.split('=', 1)
                try: result[k] = int(v)
                except ValueError: pass
        return result

CAM = Cam()
# strict whitelist: the command is interpolated into a shell line on the camera
CMD_RE = re.compile(r'^(move (left|right|up|down)( (10|[1-9]))?|stop|home|pos|speed (10|[1-9])|pan \d{1,3}|tilt \d{1,2})$')

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass  # silence access log

    def send_json(self, data, code=200):
        body = json.dumps(data).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', len(body))
        self.send_header('Access-Control-Allow-Origin', '*')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        params = dict(urllib.parse.parse_qsl(parsed.query))

        if path == '/':
            body = HTML.encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', len(body))
            self.end_headers()
            self.wfile.write(body)

        elif path == '/ptz':
            cmd = params.get('cmd', '').strip()
            if not cmd:
                self.send_json({'ok': False, 'error': 'missing cmd'}, 400)
                return
            if not CMD_RE.match(cmd):
                self.send_json({'ok': False, 'error': 'unknown command'}, 400)
                return
            try:
                CAM.send(cmd)
                self.send_json({'ok': True, 'cmd': cmd})
            except Exception as e:
                self.send_json({'ok': False, 'cmd': cmd, 'error': str(e)})

        elif path == '/pos':
            try:
                self.send_json(CAM.pos())
            except Exception as e:
                self.send_json({'error': str(e)})

        else:
            self.send_response(404)
            self.end_headers()

if __name__ == '__main__':
    print(f'GP5 PTZ Control UI: http://localhost:{SERVE_PORT}')
    print(f'Stream via go2rtc: {GO2RTC_URL}')
    print('Ctrl+C to stop')
    server = http.server.ThreadingHTTPServer(('0.0.0.0', SERVE_PORT), Handler)
    server.serve_forever()
