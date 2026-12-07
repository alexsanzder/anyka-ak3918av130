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
import socket
import time
import threading
import urllib.parse
import os

CAM_HOST = os.environ.get('GP5_HOST', '10.129.3.252')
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
      <button onclick="move('tilt',+15)" title="Tilt up">▲</button>
      <button class="empty"></button>
      <button onclick="move('pan',-15)" title="Pan left">◀</button>
      <button class="home" onclick="sendCmd('home')" title="Home">⌂</button>
      <button onclick="move('pan',+15)" title="Pan right">▶</button>
      <button class="empty"></button>
      <button onclick="move('tilt',-15)" title="Tilt down">▼</button>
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
      <div class="status" id="status">ready</div>
    </div>
    <div class="pos">
      <div>Pan: <span id="pos-pan">—</span></div>
      <div>Tilt: <span id="pos-tilt">—</span></div>
    </div>
  </div>
</div>
<script>
let currentStream = 'gp5b_main';
let currentPan = 177, currentTilt = 42;

function setStream(name, btn) {
  currentStream = name;
  document.querySelectorAll('.stream-select button').forEach(b => b.classList.remove('active'));
  btn.classList.add('active');
  document.getElementById('stream').src = `http://${location.hostname}:1984/stream.html?src=${name}&mode=webrtc,mse`;
}

function move(axis, delta) {
  if (axis === 'pan')  currentPan  = Math.max(0, Math.min(355, currentPan  + delta));
  if (axis === 'tilt') currentTilt = Math.max(0, Math.min(85,  currentTilt + delta));
  sendCmd(axis + ' ' + (axis === 'pan' ? currentPan : currentTilt));
}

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
      document.getElementById('pan-slider').value  = d.pan_deg;
      document.getElementById('tilt-slider').value = d.tilt_deg;
      currentPan  = d.pan_deg;
      currentTilt = d.tilt_deg;
    }).catch(() => {});
}

// start stream + poll position
setStream('gp5b_main', document.querySelector('.stream-select button'));
setInterval(pollPos, 2000);
pollPos();
</script>
</body>
</html>
"""

def telnet_cmd(cmd, timeout=1.0):
    """Send a command to the camera's PTZ pipe via telnet."""
    try:
        s = socket.socket()
        s.connect((CAM_HOST, CAM_PORT))
        s.settimeout(0.3)
        # drain banner
        time.sleep(0.8)
        try:
            while s.recv(4096): pass
        except: pass
        line = f'echo "{cmd}" > /tmp/ptz_cmd\n'
        s.sendall(line.encode())
        time.sleep(timeout)
        s.close()
        return True, None
    except Exception as e:
        return False, str(e)

def get_pos():
    """Read current position from camera."""
    try:
        s = socket.socket()
        s.connect((CAM_HOST, CAM_PORT))
        s.settimeout(0.3)
        time.sleep(0.8)
        try:
            while s.recv(4096): pass
        except: pass
        s.sendall(b'cat /tmp/ptz_pos\n')
        time.sleep(0.5)
        out = b''
        try:
            while True: out += s.recv(4096)
        except: pass
        s.close()
        result = {}
        for part in out.decode(errors='replace').split():
            if '=' in part:
                k, v = part.split('=', 1)
                try: result[k] = int(v)
                except: result[k] = v
        return result
    except Exception as e:
        return {'error': str(e)}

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
            # basic safety: only allow known commands
            allowed = ('pan ', 'tilt ', 'home', 'step ', 'pos')
            if not any(cmd.startswith(a) for a in allowed):
                self.send_json({'ok': False, 'error': 'unknown command'}, 400)
                return
            ok, err = telnet_cmd(cmd, timeout=0.3)
            self.send_json({'ok': ok, 'cmd': cmd, 'error': err})

        elif path == '/pos':
            pos = get_pos()
            self.send_json(pos)

        else:
            self.send_response(404)
            self.end_headers()

if __name__ == '__main__':
    print(f'GP5 PTZ Control UI: http://localhost:{SERVE_PORT}')
    print(f'Stream via go2rtc: {GO2RTC_URL}')
    print('Ctrl+C to stop')
    server = http.server.HTTPServer(('0.0.0.0', SERVE_PORT), Handler)
    server.serve_forever()
