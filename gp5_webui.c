/*
 * gp5_webui.c - minimal web UI for the GP5 camera (unit 2, path-(a) firmware).
 *
 * Serves one page on port 80 with a Wi-Fi credentials form. On submit it
 * writes /conf/gp5_wifi.conf (jffs2, survives reflashes; start.sh prefers it
 * over the baked /app/config/wpa_supplicant.conf), then re-associates live:
 *   kill wpa_supplicant/udhcpc -> restart with the new conf -> udhcpc.
 * A typo'd password must not brick network access (recovery would need the
 * serial console), so after applying it waits up to GP5_WEBUI_WAIT s for an
 * IP on wlan0 and ROLLS BACK to the previous conf if none appears.
 *
 * No credentials are ever logged or echoed back (only the SSID is shown).
 *
 * Auth: every request except GET / needs "Authorization: Bearer <token>",
 * the token being the first line of /conf/gp5_token (16-128 printable
 * characters, no spaces). No token file = locked: those requests get 401.
 * The token is never logged or shown. Disable the whole server with:
 * touch /conf/gp5_webui_disable
 *
 * API (JSON; all need the token):
 *   GET  /ptz     -> {"pan_deg","tilt_deg","pan_max_deg","tilt_max_deg","moving"}
 *   POST /ptz     {"pan_deg":N,"tilt_deg":N} | {"home":true} -> 202
 *                 (400 bad/out-of-range value, 503 ptz_daemon not running)
 *   POST /wifi    urlencoded ssid/psk (the page's form sends it with fetch)
 *   POST /update  raw app image body, headers Content-Length + X-Image-MD5;
 *                 verified, then written to /dev/mtd4 by gp5_flash.sh, reboot
 *   GET  /update  -> {"state": "idle|writing|verifying|rebooting|failed: ..."}
 *
 * Build (static, x-tools uClibc):
 *   ~/.local/opt/x-tools-uclibc-armv5/arm-unknown-linux-uclibcgnueabi/bin/\
 *     arm-unknown-linux-uclibcgnueabi-gcc -static -O2 -Wall -o gp5_webui gp5_webui.c
 *
 * Env overrides (for local testing on the host):
 *   GP5_WEBUI_PORT  (default 80)
 *   GP5_WEBUI_CONF  (default /conf/gp5_wifi.conf)
 *   GP5_WEBUI_TOKEN_FILE, GP5_PTZ_CMD, GP5_PTZ_POS, GP5_PTZ_PID,
 *   GP5_UPDATE_DIR (default /tmp), GP5_APP_BIN (default /app/bin; holds
 *   gp5_flash.sh, flashcp_static, mtdtool)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <ctype.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <math.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define DEFAULT_PORT   80
#define DEFAULT_CONF   "/conf/gp5_wifi.conf"
#define BAKED_CONF     "/app/config/wpa_supplicant.conf"
#define TOKEN_FILE     "/conf/gp5_token"
#define PTZ_CMD        "/tmp/ptz_cmd"
#define PTZ_POS        "/tmp/ptz_pos"
#define PTZ_PID        "/var/run/ptz_daemon.pid"
#define PAN_MAX_DEG    355
#define TILT_MAX_DEG   85
#define UPDATE_MAX     0x4A0000     /* app partition 0x300000-0x7a0000 */
#define UPDATE_MIN     0x10000
#define WPA_PID        "/var/run/wpa_supplicant.pid"
#define DHCP_PID       "/var/run/udhcpc.pid"
#define DEF_PATH       "/bin:/sbin:/usr/bin:/usr/sbin:/app/bin"
#define APPLY_WAIT_S   30          /* rollback timeout after apply */
#define REQ_MAX        8192

static const char *g_conf;
static int  g_port;

/* ---------------------------------------------------------------- logging */
static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("gp5_webui: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
}

/* ---------------------------------------------------------------- helpers */

static void wr(int fd, const char *s)          /* write-all-or-log wrapper */
{
    if (write(fd, s, strlen(s)) < 0)
        logf_("write: %s", strerror(errno));
}

static int sh(const char *cmd)                 /* system() with rc used */
{
    int rc = system(cmd);
    if (rc == -1)
        logf_("system() failed: %s", strerror(errno));
    return rc;
}

/* HTML-escape s (printable ASCII only by validation) into out. */
static void html_esc(const char *s, char *out, size_t outsz)
{
    char *o = out;
    for (; *s && o < out + outsz - 8; s++) {
        switch (*s) {
        case '<': *o++='&'; *o++='l'; *o++='t';  break;
        case '>': *o++='&'; *o++='g'; *o++='t';  break;
        case '&': *o++='&'; *o++='a'; *o++='m'; *o++='p'; break;
        default:  *o++ = *s;
        }
    }
    *o = 0;
}

/* URL-decode in place ("+" -> space, %XX). Stops at & or end. */
static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '+') { *o++ = ' '; s++; }
        else if (s[0] == '%' && isxdigit((unsigned char)s[1]) &&
                 isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 3;
        } else *o++ = *s++;
    }
    *o = 0;
}

/* Find field "name=" in an urlencoded body, url-decode it into out. */
static int form_field(const char *body, const char *name, char *out, size_t outsz)
{
    size_t nlen = strlen(name);
    const char *p = body;
    while (p && *p) {
        const char *e = strchr(p, '&');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > nlen && !strncmp(p, name, nlen) && p[nlen] == '=' && len - nlen - 1 < outsz) {
            memcpy(out, p + nlen + 1, len - nlen - 1);
            out[len - nlen - 1] = 0;
            url_decode(out);
            return 1;
        }
        p = e ? e + 1 : NULL;
    }
    return 0;
}

/* printable, no quote/backslash (safe for wpa_supplicant.conf + HTML) */
static int safe_text(const char *s, size_t minlen, size_t maxlen)
{
    size_t n = strlen(s);
    if (n < minlen || n > maxlen) return 0;
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || (unsigned char)*s > 0x7e ||
            *s == '"' || *s == '\\') return 0;
    return 1;
}

static int is_hex_psk(const char *s)
{
    size_t n = strlen(s);
    if (n != 64) return 0;
    for (; *s; s++) if (!isxdigit((unsigned char)*s)) return 0;
    return 1;
}

/* Read the SSID out of a wpa_supplicant.conf (never the psk). */
static int conf_ssid(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    char line[256];
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;          /* indented ssid= lines */
        if (!strncmp(s, "ssid=", 5) && s[5] == '"') {
            char *e = strchr(s + 6, '"');
            if (e && (size_t)(e - s - 6) < outsz) {
                memcpy(out, s + 6, e - s - 6);
                out[e - s - 6] = 0;
                fclose(f);
                return 1;
            }
        }
    }
    fclose(f);
    return 0;
}

/* env override (host testing) or the default */
static const char *envdef(const char *name, const char *def)
{
    const char *e = getenv(name);
    return (e && e[0]) ? e : def;
}

/* Read the token; 1 if a usable one exists (16-128 printable, no spaces). */
static int token_load(char *out, size_t outsz)
{
    FILE *f = fopen(envdef("GP5_WEBUI_TOKEN_FILE", TOKEN_FILE), "r");
    char line[160];
    size_t n;
    if (!f) return 0;
    if (!fgets(line, sizeof(line), f)) line[0] = 0;
    fclose(f);
    n = strlen(line);
    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
    if (n < 16 || n > 128 || n >= outsz) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)line[i] <= 0x20 || (unsigned char)line[i] > 0x7e) return 0;
    memcpy(out, line, n + 1);
    return 1;
}

/* constant-time string compare: no early exit on the first differing byte */
static int ct_eq(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b), n = la > lb ? la : lb;
    unsigned d = (unsigned)(la ^ lb);
    for (size_t i = 0; i < n; i++)
        d |= (unsigned char)(i < la ? a[i] : 0) ^ (unsigned char)(i < lb ? b[i] : 0);
    return d == 0;
}

/* Value of request header `name` (lower-case, with colon) in the header
 * block only; out gets the trimmed value. Returns 1 if present. */
static int header_value(const char *req, const char *name, char *out, size_t outsz)
{
    size_t nl = strlen(name);
    const char *p = strstr(req, "\r\n");
    while (p) {
        p += 2;
        if (p[0] == '\r' && p[1] == '\n') return 0;          /* end of headers */
        if (!strncasecmp(p, name, nl)) {
            const char *v = p + nl, *e;
            while (*v == ' ' || *v == '\t') v++;
            e = strstr(v, "\r\n");
            if (!e) return 0;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            if ((size_t)(e - v) >= outsz) return 0;
            memcpy(out, v, e - v);
            out[e - v] = 0;
            return 1;
        }
        p = strstr(p, "\r\n");
    }
    return 0;
}

/* 1 only if the request carries "Authorization: Bearer <the token>" */
static int authorized(const char *req)
{
    char tok[160], hv[256];
    if (!token_load(tok, sizeof(tok))) return 0;                /* no token = locked */
    if (!header_value(req, "authorization:", hv, sizeof(hv))) return 0;
    if (strncmp(hv, "Bearer ", 7)) return 0;
    return ct_eq(hv + 7, tok);
}

static int wlan_has_ip(void)
{
    FILE *p = popen("ifconfig wlan0 2>/dev/null", "r");
    char buf[1024];
    int found = 0;
    if (!p) return 0;
    while (fgets(buf, sizeof(buf), p))
        if (strstr(buf, "inet addr:") || strstr(buf, "inet ")) { found = 1; break; }
    pclose(p);
    return found;
}

/* ------------------------------------------------------------- the pages */

static void send_page_code(int fd, int code, const char *body)
{
    char hdr[160];
    int len = strlen(body);
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.0 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
             "Content-Length: %d\r\nConnection: close\r\n\r\n",
             code, code == 200 ? "OK" : "Bad Request", len);
    wr(fd, hdr);
    wr(fd, body);
}

static void send_page(int fd, const char *body) { send_page_code(fd, 200, body); }

static void page_head(char *b, size_t sz)
{
    snprintf(b, sz,
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>GP5 camera</title></head>"
        "<body style=\"font-family:sans-serif;max-width:32em;margin:2em auto\">");
}

static void serve_index(int fd, const char *camip)
{
    char body[4096], ssid[64] = "?", esc[256];
    char cur[256];

    snprintf(cur, sizeof(cur), "%s", g_conf);
    if (access(cur, R_OK) != 0)
        snprintf(cur, sizeof(cur), "%s", BAKED_CONF);
    conf_ssid(cur, ssid, sizeof(ssid));
    html_esc(ssid, esc, sizeof(esc));

    page_head(body, sizeof(body));
    char *p = body + strlen(body);
    p += snprintf(p, body + sizeof(body) - p,
        "<h2>GP5 camera</h2>"
        "<p>Camera address: <b>%s</b><br>Current Wi-Fi network: <b>%s</b></p>"
        "<form id=\"f\">"
        "<label>New Wi-Fi name (SSID)<br>"
        "<input name=\"ssid\" maxlength=\"32\" required style=\"width:100%%\"></label><br><br>"
        "<label>Wi-Fi password (8&ndash;63 characters)<br>"
        "<input name=\"psk\" type=\"password\" style=\"width:100%%\"></label><br><br>",
        camip, esc);
    p += snprintf(p, body + sizeof(body) - p,
        "<label>Access token<br><input id=\"tok\" type=\"password\" required"
        " style=\"width:100%%\"></label><br><br>");
    p += snprintf(p, body + sizeof(body) - p,
        "<input type=\"submit\" value=\"Save and switch\">"
        "</form>"
        "<p style=\"color:#888\">Saves to /conf/gp5_wifi.conf and re-associates"
        " immediately. If the camera joins a <i>different</i> network it becomes"
        " unreachable at this address &mdash; give it ~60 s, then open its new"
        " address. A wrong password is detected and rolled back automatically"
        " (the camera comes back on the current network).</p>"
        "<p id=\"m\"></p><script>"
        "document.getElementById('f').onsubmit=function(e){e.preventDefault();"
        "var f=e.target,b='ssid='+encodeURIComponent(f.ssid.value)+'&psk='+"
        "encodeURIComponent(f.psk.value);"
        "fetch('/wifi',{method:'POST',headers:{'Authorization':'Bearer '+"
        "document.getElementById('tok').value,"
        "'Content-Type':'application/x-www-form-urlencoded'},body:b})"
        ".then(function(r){return r.text().then(function(){"
        "document.getElementById('m').textContent=r.status==401?"
        "'Wrong or missing token.':(r.ok?'Saved - the camera is switching now.':'Rejected - check the name and password length.');});})"
        ".catch(function(){document.getElementById('m').textContent="
        "'Request failed (the camera may already be switching networks).';});};"
        "</script></body></html>");
    send_page(fd, body);
}

static void serve_msg(int fd, const char *title, const char *msg)
{
    char body[2048];
    page_head(body, sizeof(body));
    char *p = body + strlen(body);
    p += snprintf(p, body + sizeof(body) - p,
        "<h2>%s</h2><p>%s</p><p><a href=\"/\">Back</a></p></body></html>",
        title, msg);
    send_page_code(fd, strcmp(title, "Error") ? 200 : 400, body);
}

/* --------------------------------------------------------- applying wifi */

/* Runs in a forked child AFTER the HTTP response was delivered. */
static void apply_wifi(const char *new_conf, int had_old_conf)
{
    char cmd[512];

    sleep(2);   /* let the response reach the browser before the network blips */

    snprintf(cmd, sizeof(cmd),
        "export PATH=%s; "
        "kill $(cat %s) 2>/dev/null; kill $(cat %s) 2>/dev/null; "
        "sleep 1; "
        "wpa_supplicant -B -i wlan0 -c %s -P %s; "
        "udhcpc -i wlan0 -b -p %s",
        DEF_PATH, WPA_PID, DHCP_PID, new_conf, WPA_PID, DHCP_PID);
    logf_("apply: restarting wi-fi");
    sh(cmd);

    for (int i = 0; i < APPLY_WAIT_S; i++) {
        sleep(1);
        if (wlan_has_ip()) {
            logf_("apply: wlan0 has an address, new config kept");
            _exit(0);
        }
    }

    /* No IP: most likely a wrong password. Roll back to the previous config. */
    logf_("apply: no address after %ds, rolling back", APPLY_WAIT_S);
    if (had_old_conf)
        snprintf(cmd, sizeof(cmd), "cp %s.bak %s", new_conf, new_conf);
    else
        snprintf(cmd, sizeof(cmd), "rm -f %s", new_conf);
    sh(cmd);
    snprintf(cmd, sizeof(cmd),
        "export PATH=%s; "
        "kill $(cat %s) 2>/dev/null; kill $(cat %s) 2>/dev/null; "
        "sleep 1; "
        "wpa_supplicant -B -i wlan0 -c %s -P %s; "
        "udhcpc -i wlan0 -b -p %s",
        DEF_PATH, WPA_PID, DHCP_PID, new_conf, WPA_PID, DHCP_PID);
    sh(cmd);
    logf_("apply: rolled back to previous credentials");
    _exit(1);
}

/* ---------------------------------------------------------- POST /wifi */

static void serve_wifi_post(int fd, const char *body)
{
    char ssid[80], psk[80];
    char bak[1024], cur[1024];
    int had_old;
    FILE *f;

    if (!form_field(body, "ssid", ssid, sizeof(ssid))) {
        serve_msg(fd, "Error", "Missing SSID."); return;
    }
    if (!form_field(body, "psk", psk, sizeof(psk))) {
        serve_msg(fd, "Error", "Missing password."); return;
    }

    if (!safe_text(ssid, 1, 32)) {
        serve_msg(fd, "Error", "Invalid SSID (1&ndash;32 printable characters,"
                 " no quotes)."); return;
    }
    if (!is_hex_psk(psk) && !safe_text(psk, 8, 63)) {
        serve_msg(fd, "Error", "Invalid password: 8&ndash;63 printable characters"
                 " (or 64 hex characters)."); return;
    }
    /* keep the previous config for rollback */
    snprintf(bak, sizeof(bak), "%s.bak", g_conf);
    had_old = (access(g_conf, R_OK) == 0);
    if (had_old) {
        snprintf(cur, sizeof(cur), "cp %s %s", g_conf, bak);
        if (sh(cur) != 0) { serve_msg(fd, "Error", "Backup failed, not saved."); return; }
    } else {
        remove(bak);
    }

    /* write the new config */
    f = fopen(g_conf, "w");
    if (!f) {
        logf_("write %s failed: %s", g_conf, strerror(errno));
        serve_msg(fd, "Error", "Could not write /conf (mounted read-only?).");
        return;
    }
    chmod(g_conf, 0600);
    fputs("ctrl_interface=/var/run/wpa_supplicant\n\n", f);
    fputs("network={\n    ssid=\"", f);
    fputs(ssid, f);
    fputs("\"\n    psk=", f);
    if (is_hex_psk(psk)) fputs(psk, f);
    else { fputc('"', f); fputs(psk, f); fputc('"', f); }
    fputs("\n}\n", f);
    fclose(f);
    logf_("saved new config for ssid \"%s\" (psk never logged)", ssid);

    {
        char msg[768], esc[256];
        html_esc(ssid, esc, sizeof(esc));
        snprintf(msg, sizeof(msg),
            "New credentials saved and the camera is switching to <b>%s</b> now."
            "<br>If it joined a different network, find it at its new address in ~60 s and"
            " reload this page there. If the new password was wrong, the camera detects it"
            " and comes back on the current network after ~35 s.", esc);
        serve_msg(fd, "Saved", msg);
    }

    /* double-fork: the intermediate child exits immediately (reaped below),
     * the grandchild is reparented to init and applies the change. NOTE:
     * SIGCHLD must NOT be set to SIG_IGN — that makes system() fail (ECHILD). */
    pid_t pid = fork();
    if (pid == 0) {
        close(fd);
        pid_t pid2 = fork();
        if (pid2 == 0)
            apply_wifi(g_conf, had_old);
        _exit(pid2 < 0 ? 1 : 0);
    } else if (pid > 0) {
        int status;
        waitpid(pid, &status, 0);
    }
}

/* ------------------------------------------------------------- JSON API */

/* Body bytes of the current request not yet read. A reply sent before the
 * whole body arrived must be followed by draining it: closing a socket with
 * unread data makes the kernel send RST and the client loses the reply. */
static size_t g_body_left;

static void drain_body(int fd)
{
    char b[2048];
    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (g_body_left) {
        size_t c = g_body_left < sizeof(b) ? g_body_left : sizeof(b);
        ssize_t n = read(fd, b, c);
        if (n <= 0) break;
        g_body_left -= (size_t)n;
    }
    g_body_left = 0;
}

static void send_json(int fd, int code, const char *reason, const char *json)
{
    char hdr[192];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\n"
             "Content-Length: %zu\r\nConnection: close\r\n\r\n",
             code, reason, strlen(json));
    wr(fd, hdr);
    wr(fd, json);
}

static void send_401(int fd)
{
    const char *j = "{\"error\":\"unauthorized\"}";
    char hdr[192];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.0 401 Unauthorized\r\nWWW-Authenticate: Bearer\r\n"
             "Content-Type: application/json\r\nContent-Length: %zu\r\n"
             "Connection: close\r\n\r\n", strlen(j));
    wr(fd, hdr);
    wr(fd, j);
}

static int ptz_alive(void)
{
    FILE *f = fopen(envdef("GP5_PTZ_PID", PTZ_PID), "r");
    int pid = 0;
    if (!f) return 0;
    if (fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    return pid > 1 && kill(pid, 0) == 0;
}

/* Parse "key": <number> in a JSON object body.
 * 0 = key absent, 1 = number stored in *v, -1 = present but not a finite number. */
static int json_num(const char *body, const char *key, double *v)
{
    char pat[48];
    const char *p;
    char *end;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return -1;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!(isdigit((unsigned char)*p) || *p == '-' || *p == '.')) return -1;
    *v = strtod(p, &end);
    if (end == p || !isfinite(*v)) return -1;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != ',' && *end != '}') return -1;
    return 1;
}

static int json_true(const char *body, const char *key)
{
    char pat[48];
    const char *p;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    return !strncmp(p, "true", 4);
}

static void serve_ptz_get(int fd)
{
    char buf[256], out[320];
    FILE *f;
    int pan = 0, tilt = 0, moving = 0;
    char *q;

    if (!ptz_alive()) {
        send_json(fd, 503, "Service Unavailable", "{\"error\":\"ptz not running\"}");
        return;
    }
    f = fopen(envdef("GP5_PTZ_POS", PTZ_POS), "r");
    if (!f || !fgets(buf, sizeof(buf), f)) {
        if (f) fclose(f);
        send_json(fd, 503, "Service Unavailable", "{\"error\":\"no position yet\"}");
        return;
    }
    fclose(f);
    if ((q = strstr(buf, "pan_deg="))) pan = atoi(q + 8);
    if ((q = strstr(buf, "tilt_deg="))) tilt = atoi(q + 9);
    if ((q = strstr(buf, "moving="))) moving = atoi(q + 7) != 0;
    snprintf(out, sizeof(out),
        "{\"pan_deg\":%d,\"tilt_deg\":%d,\"pan_max_deg\":%d,\"tilt_max_deg\":%d,"
        "\"moving\":%s}", pan, tilt, PAN_MAX_DEG, TILT_MAX_DEG, moving ? "true" : "false");
    send_json(fd, 200, "OK", out);
}

static void serve_ptz_post(int fd, const char *body)
{
    double pan = 0, tilt = 0;
    int rp, rt, home;
    char cmd[64];
    int n = 0, cfd;

    if (!ptz_alive()) {
        send_json(fd, 503, "Service Unavailable", "{\"error\":\"ptz not running\"}");
        return;
    }
    while (*body == ' ' || *body == '\t' || *body == '\r' || *body == '\n') body++;
    if (*body != '{') {
        send_json(fd, 400, "Bad Request", "{\"error\":\"JSON object expected\"}");
        return;
    }
    rp = json_num(body, "pan_deg", &pan);
    rt = json_num(body, "tilt_deg", &tilt);
    home = json_true(body, "home");
    if (rp < 0 || rt < 0 || (!rp && !rt && !home) || (home && (rp || rt))) {
        send_json(fd, 400, "Bad Request",
                  "{\"error\":\"send pan_deg and/or tilt_deg numbers, or {\\\"home\\\":true}\"}");
        return;
    }
    if ((rp > 0 && (pan < 0 || pan > PAN_MAX_DEG)) ||
        (rt > 0 && (tilt < 0 || tilt > TILT_MAX_DEG))) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"out of range\"}");
        return;
    }
    if (home)
        n = snprintf(cmd, sizeof(cmd), "home\n");
    else {
        if (rp > 0) n += snprintf(cmd + n, sizeof(cmd) - n, "pan %d\n", (int)(pan + 0.5));
        if (rt > 0) n += snprintf(cmd + n, sizeof(cmd) - n, "tilt %d\n", (int)(tilt + 0.5));
    }
    cfd = open(envdef("GP5_PTZ_CMD", PTZ_CMD), O_WRONLY | O_NONBLOCK);
    if (cfd < 0 || write(cfd, cmd, n) != n) {
        if (cfd >= 0) close(cfd);
        send_json(fd, 503, "Service Unavailable", "{\"error\":\"ptz command pipe unavailable\"}");
        return;
    }
    close(cfd);
    send_json(fd, 202, "Accepted", "{\"accepted\":true}");
}

/* ------------------------------------------------------------ /update */

static void upd_path(char *out, size_t sz, const char *name)
{
    snprintf(out, sz, "%s/%s", envdef("GP5_UPDATE_DIR", "/tmp"), name);
}

static void upd_state_read(char *out, size_t sz)
{
    char path[256];
    FILE *f;
    size_t n;
    snprintf(out, sz, "idle");
    upd_path(path, sizeof(path), "gp5_update.state");
    f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, sz, f)) {
        n = strlen(out);
        while (n && (out[n-1] == '\n' || out[n-1] == '\r')) out[--n] = 0;
        for (char *c = out; *c; c++)               /* keep the JSON valid */
            if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20) *c = '?';
    }
    fclose(f);
}

static void serve_update_get(int fd)
{
    char st[200], out[256];
    upd_state_read(st, sizeof(st));
    snprintf(out, sizeof(out), "{\"state\":\"%s\"}", st);
    send_json(fd, 200, "OK", out);
}

static void upd_state_write(const char *s)
{
    char path[256];
    FILE *f;
    upd_path(path, sizeof(path), "gp5_update.state");
    f = fopen(path, "w");
    if (f) { fputs(s, f); fputc('\n', f); fclose(f); }
}

/* hdr_end = first byte after the headers; `have` body bytes already in req. */
static void serve_update_post(int fd, const char *req, const char *body_start,
                              size_t have)
{
    char hv[64], md5[40], img[256], cmd[768], st[200], gotmd5[48];
    struct statvfs sv;
    long want;
    size_t got = 0;
    FILE *out;
    char buf[4096];
    unsigned char magic[4] = { 0 };

    upd_state_read(st, sizeof(st));
    if (!strncmp(st, "writing", 7) || !strncmp(st, "verifying", 9) ||
        !strncmp(st, "rebooting", 9) || !strncmp(st, "received", 8)) {
        send_json(fd, 409, "Conflict", "{\"error\":\"update already running\"}");
        return;
    }
    if (!header_value(req, "content-length:", hv, sizeof(hv)) ||
        (want = strtol(hv, NULL, 10)) < UPDATE_MIN) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"Content-Length missing or too small\"}");
        return;
    }
    if (want > UPDATE_MAX) {
        send_json(fd, 413, "Payload Too Large", "{\"error\":\"image larger than the app partition\"}");
        return;
    }
    if (want % 4096) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"size must be a multiple of 4096\"}");
        return;
    }
    if (!header_value(req, "x-image-md5:", md5, sizeof(md5)) || strlen(md5) != 32) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"X-Image-MD5 header (32 hex) required\"}");
        return;
    }
    for (char *c = md5; *c; c++) {
        if (!isxdigit((unsigned char)*c)) {
            send_json(fd, 400, "Bad Request", "{\"error\":\"X-Image-MD5 must be hex\"}");
            return;
        }
        *c = (char)tolower((unsigned char)*c);
    }
    upd_path(img, sizeof(img), "gp5_app.new");
    if (statvfs(envdef("GP5_UPDATE_DIR", "/tmp"), &sv) != 0 ||
        (unsigned long long)sv.f_bavail * sv.f_frsize < (unsigned long long)want + 262144ULL) {
        send_json(fd, 507, "Insufficient Storage", "{\"error\":\"not enough free space in /tmp\"}");
        return;
    }

    out = fopen(img, "w");
    if (!out) {
        send_json(fd, 500, "Internal Server Error", "{\"error\":\"cannot create image file\"}");
        return;
    }
    /* body bytes that arrived together with the headers, then the rest */
    if (have > (size_t)want) have = (size_t)want;
    g_body_left = (size_t)want - have;
    if (have && fwrite(body_start, 1, have, out) != have) goto werr;
    got = have;
    while (got < (size_t)want) {
        size_t chunk = (size_t)want - got;
        ssize_t n;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        n = read(fd, buf, chunk);
        if (n <= 0) {
            g_body_left = 0;
            fclose(out); remove(img);
            logf_("update: upload ended after %zu of %ld bytes", got, want);
            send_json(fd, 400, "Bad Request", "{\"error\":\"upload incomplete\"}");
            return;
        }
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) goto werr;
        got += (size_t)n;
        g_body_left = (size_t)want - got;
    }
    if (fclose(out) != 0) { remove(img); goto werr2; }

    /* squashfs magic */
    {
        FILE *f = fopen(img, "r");
        if (f) { if (fread(magic, 1, 4, f) != 4) magic[0] = 0; fclose(f); }
    }
    if (memcmp(magic, "hsqs", 4)) {
        remove(img);
        send_json(fd, 400, "Bad Request", "{\"error\":\"not a squashfs image\"}");
        return;
    }
    /* md5 of what actually landed */
    snprintf(cmd, sizeof(cmd), "md5sum %s", img);
    {
        FILE *p = popen(cmd, "r");
        gotmd5[0] = 0;
        if (p) { if (fscanf(p, "%32s", gotmd5) != 1) gotmd5[0] = 0; pclose(p); }
    }
    if (strcmp(gotmd5, md5)) {
        remove(img);
        logf_("update: md5 mismatch, image discarded");
        send_json(fd, 400, "Bad Request", "{\"error\":\"md5 mismatch\"}");
        return;
    }

    upd_state_write("received, starting write");
    logf_("update: %ld bytes verified (md5 ok), starting flash helper", want);
    send_json(fd, 202, "Accepted", "{\"accepted\":true,\"state\":\"writing\"}");

    /* Copy the helper + tools out of /app (about to be overwritten), then run
     * it detached: double fork + setsid so it survives this connection. */
    {
        const char *bin = envdef("GP5_APP_BIN", "/app/bin");
        const char *dir = envdef("GP5_UPDATE_DIR", "/tmp");
        snprintf(cmd, sizeof(cmd),
                 "cp %s/gp5_flash.sh %s/flashcp_static %s/mtdtool %s/ 2>/dev/null; "
                 "chmod 755 %s/gp5_flash.sh %s/flashcp_static %s/mtdtool 2>/dev/null",
                 bin, bin, bin, dir, dir, dir, dir);
        sh(cmd);
    }
    {
        char script[256], wantstr[24];
        pid_t pid = fork();
        snprintf(wantstr, sizeof(wantstr), "%ld", want);
        upd_path(script, sizeof(script), "gp5_flash.sh");
        if (pid == 0) {
            pid_t pid2;
            close(fd);
            pid2 = fork();
            if (pid2 == 0) {
                setsid();
                if (!freopen("/dev/null", "r", stdin)) _exit(126);
                execl("/bin/sh", "sh", script, img, md5, wantstr, (char *)NULL);
                _exit(127);
            }
            _exit(pid2 < 0 ? 1 : 0);
        } else if (pid > 0) {
            int status;
            waitpid(pid, &status, 0);
        }
    }
    return;
werr:
    fclose(out);
werr2:
    remove(img);
    send_json(fd, 500, "Internal Server Error", "{\"error\":\"write failed (out of space?)\"}");
}

/* ------------------------------------------------------------- server */

static void serve_bad(int fd, const char *why)
{
    char b[256];
    snprintf(b, sizeof(b), "HTTP/1.0 400 Bad Request\r\nContent-Type: text/plain\r\n"
             "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(why), why);
    wr(fd, b);
}

static void handle_conn(int fd)
{
    char req[REQ_MAX + 1];
    size_t used = 0, hlen = 0;
    char ip[INET_ADDRSTRLEN] = "?";
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    struct timeval tv = { 10, 0 };
    char *hdr_end = NULL;

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (getsockname(fd, (struct sockaddr *)&sa, &sl) == 0)
        inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip));

    /* read until the end of the headers */
    while (used < REQ_MAX && !hdr_end) {
        ssize_t n = read(fd, req + used, REQ_MAX - used);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = 0;
        hdr_end = strstr(req, "\r\n\r\n");
    }
    if (used == 0) return;
    if (!hdr_end) { serve_bad(fd, "bad request"); return; }
    hlen = (size_t)(hdr_end + 4 - req);

    char method[8] = "", path[64] = "";
    sscanf(req, "%7s %63s", method, path);

    if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strncmp(path, "/?", 2))) {
        serve_index(fd, ip);
        return;
    }

    {
        char cl[32];
        long w = 0;
        g_body_left = 0;
        if (header_value(req, "content-length:", cl, sizeof(cl))) w = strtol(cl, NULL, 10);
        if (w > 0 && (size_t)w > used - hlen)
            g_body_left = (size_t)w - (used - hlen);
        if (g_body_left > UPDATE_MAX) g_body_left = UPDATE_MAX;
    }

    /* everything below needs the token; check BEFORE reading any body */
    if (!strcmp(path, "/ptz") || !strcmp(path, "/wifi") || !strcmp(path, "/update")) {
        if (!authorized(req)) {
            logf_("401 %s %s", method, path);
            send_401(fd);
            drain_body(fd);
            return;
        }
    }

    if (!strcmp(method, "POST") && !strcmp(path, "/update")) {
        serve_update_post(fd, req, req + hlen, used - hlen);
        drain_body(fd);
        return;
    }

    /* small bodies: read the rest into the buffer */
    g_body_left = 0;
    {
        char cl[32];
        long want = 0;
        if (header_value(req, "content-length:", cl, sizeof(cl))) want = strtol(cl, NULL, 10);
        if (want < 0 || hlen + (size_t)want > REQ_MAX) { serve_bad(fd, "request too large"); return; }
        while (used < hlen + (size_t)want) {
            ssize_t n = read(fd, req + used, REQ_MAX - used);
            if (n <= 0) break;
            used += (size_t)n;
        }
        req[used] = 0;
    }

    if (!strcmp(method, "GET") && !strcmp(path, "/ptz"))
        serve_ptz_get(fd);
    else if (!strcmp(method, "POST") && !strcmp(path, "/ptz"))
        serve_ptz_post(fd, req + hlen);
    else if (!strcmp(method, "GET") && !strcmp(path, "/update"))
        serve_update_get(fd);
    else if (!strcmp(method, "POST") && !strcmp(path, "/wifi"))
        serve_wifi_post(fd, req + hlen);
    else
        serve_bad(fd, "not found");
}

int main(int argc, char **argv)
{
    int lfd, one = 1;
    struct sockaddr_in sa = { 0 };

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && argv[i + 1]) { g_port = atoi(argv[++i]); }
    }
    if (!g_port) {
        const char *e = getenv("GP5_WEBUI_PORT");
        g_port = (e && atoi(e)) ? atoi(e) : DEFAULT_PORT;
    }
    g_conf = getenv("GP5_WEBUI_CONF");
    if (!g_conf || !g_conf[0]) g_conf = DEFAULT_CONF;

    if (access("/conf/gp5_webui_disable", F_OK) == 0) {
        logf_("disabled via /conf/gp5_webui_disable, exiting");
        return 0;
    }

    lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { logf_("socket: %s", strerror(errno)); return 1; }
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons((unsigned short)g_port);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        logf_("bind :%d: %s", g_port, strerror(errno));
        return 1;
    }
    listen(lfd, 4);
    logf_("listening on :%d (conf %s)", g_port, g_conf);

    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            logf_("accept: %s", strerror(errno));
            sleep(1);
            continue;
        }
        handle_conn(cfd);
        close(cfd);
    }
}
