# WiFi Bring-up + Board Web Server Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
>
> **Human-in-the-loop warning:** Task 5 needs the user's 2.4 GHz WiFi
> credentials and their browser — run it inline with the user present.

**Goal:** Join the KidBright µAI to WiFi with a board-side `wifi` script and serve a status page + camera snapshot from a raw-socket C web server on port 8080.

**Architecture:** WiFi reuses the board's dormant userland (`wpa_supplicant` + `udhcpc`) wrapped in one BusyBox-sh script with a deterministic DHCP hook. The web server is a single cross-compiled C file: sequential-accept HTTP loop, `/proc`-sourced status, and a background MPP capture thread (the proven `camcc.c` dlopen path + `nnacam.cpp` gray-world AWB) feeding a latest-frame RGB buffer that requests encode with the vendored public-domain `tiny_jpeg.h`.

**Tech Stack:** BusyBox sh, C (arm-unknown-linux-musleabihf-gcc), Allwinner MPP via dlopen, tiny_jpeg (public domain), ADB + `adb forward` for pre-WiFi testing.

Spec: `docs/superpowers/specs/2026-07-02-wifi-webserver-design.md`

## Global Constraints

- Cross flags verbatim: `-O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard`; MPP builds add `$(MPPDEF) $(MPPINC)` and link `-ldl -lpthread`. `/opt/homebrew/bin` on PATH.
- musl 1.1.16 time64 rules: bind `dlsym`/`nanosleep` via `__asm__` aliases where needed, `poll` not `select`, timing from `/proc/uptime`; `setsockopt(SO_RCVTIMEO/SO_SNDTIMEO)` with plain `struct timeval` is safe.
- Board access: `adb` (serial 20080411) preferred; `./bin/uai -p <port>` serial fallback. Backgrounding on the board: `(cmd >/log 2>&1 &); echo started` subshell idiom (adbd kills process groups; a trailing bare `&` breaks uai's markers).
- Run `webserv` with `LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib`.
- Port **8080**. WiFi credentials are runtime arguments only — never committed.
- The camera may be black-glitching (avg Y≈0): keep the previous good frame when sampled avg Y < 8.

---

### Task 1: `board/wifi.sh` + DHCP hook + `make deploy-wifi`

**Files:**
- Create: `board/wifi.sh`
- Create: `board/wifi-dhcp.script`
- Modify: `Makefile` (`.PHONY` + `deploy-wifi` target, next to `deploy-i2ctool`)

**Interfaces:**
- Produces: `/usr/bin/wifi` on the board — `wifi join "SSID" "PSK"` (prints `IP <addr>`, rc 0), `wifi status`, `wifi off`. `/usr/bin/wifi-dhcp.script` — udhcpc hook. Task 5 consumes `wifi join`.
- Consumes: nothing.

- [ ] **Step 1: Write `board/wifi.sh`**

```sh
#!/bin/sh
# wifi — join/status/off for the KidBright µAI (RTL8189FS).
# Wraps the board's stock wpa_supplicant + udhcpc; 2.4 GHz b/g/n only.
# Deployed to /usr/bin/wifi by `make deploy-wifi`.

CONF=/etc/wpa_supplicant.conf
IFACE=wlan0
DHCP_SCRIPT=/usr/bin/wifi-dhcp.script

die() { echo "wifi: $*" >&2; exit 1; }

get_ip() { ifconfig $IFACE 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p'; }

case "$1" in
join)
    SSID=$2
    PSK=$3
    [ -n "$SSID" ] || die 'usage: wifi join "SSID" "PSK"   (empty PSK = open network)'
    ifconfig $IFACE up 2>/dev/null
    killall wpa_supplicant 2>/dev/null
    killall udhcpc 2>/dev/null
    sleep 1
    {
        echo "ctrl_interface=/var/run/wpa_supplicant"
        echo "update_config=1"
        echo "country=TH"
        echo ""
        echo "network={"
        echo "    ssid=\"$SSID\""
        if [ -n "$PSK" ]; then
            echo "    psk=\"$PSK\""
            echo "    key_mgmt=WPA-PSK"
        else
            echo "    key_mgmt=NONE"
        fi
        echo "}"
    } > $CONF
    wpa_supplicant -B -i $IFACE -c $CONF >/dev/null 2>&1 \
        || die "wpa_supplicant failed to start"
    n=0
    state=
    while [ $n -lt 20 ]; do
        state=$(wpa_cli -i $IFACE status 2>/dev/null | sed -n 's/^wpa_state=//p')
        [ "$state" = "COMPLETED" ] && break
        n=$((n+1))
        sleep 1
    done
    if [ "$state" != "COMPLETED" ]; then
        wpa_cli -i $IFACE status >&2
        die "association timeout (state=${state:-unknown})"
    fi
    udhcpc -i $IFACE -s $DHCP_SCRIPT -n -q -t 8 -T 2 >/dev/null 2>&1
    n=0
    IP=
    while [ $n -lt 10 ]; do
        IP=$(get_ip)
        [ -n "$IP" ] && break
        n=$((n+1))
        sleep 1
    done
    [ -n "$IP" ] || die "associated but no DHCP lease"
    echo "IP $IP"
    ;;
status)
    if ! wpa_cli -i $IFACE status 2>/dev/null; then
        echo "wpa_supplicant not running"
    fi
    wpa_cli -i $IFACE signal_poll 2>/dev/null | sed -n 's/^RSSI=/rssi=/p'
    IP=$(get_ip)
    echo "ip=${IP:-none}"
    ;;
off)
    killall wpa_supplicant 2>/dev/null
    killall udhcpc 2>/dev/null
    ifconfig $IFACE 0.0.0.0 2>/dev/null
    echo "wifi off"
    ;;
*)
    echo 'usage: wifi join "SSID" "PSK" | wifi status | wifi off' >&2
    exit 1
    ;;
esac
```

- [ ] **Step 2: Write `board/wifi-dhcp.script`** (deterministic udhcpc hook — don't rely on the rootfs having a default.script)

```sh
#!/bin/sh
# udhcpc hook for /usr/bin/wifi — applies the DHCP lease. Deployed to
# /usr/bin/wifi-dhcp.script by `make deploy-wifi`.
[ -n "$1" ] || exit 1
case "$1" in
deconfig)
    ifconfig "$interface" 0.0.0.0
    ;;
bound|renew)
    ifconfig "$interface" "$ip" netmask "${subnet:-255.255.255.0}"
    if [ -n "$router" ]; then
        route del default 2>/dev/null
        route add default gw "$router"
    fi
    if [ -n "$dns" ]; then
        for d in $dns; do echo "nameserver $d"; done > /etc/resolv.conf
    fi
    ;;
esac
exit 0
```

- [ ] **Step 3: Add `deploy-wifi` to the Makefile**

Add `deploy-wifi` to the `.PHONY` list, then after the `deploy-i2ctool` rule:

```makefile
# Board WiFi helper (wraps the stock wpa_supplicant + udhcpc; 2.4 GHz only).
# Credentials are runtime args: ./bin/uai exec 'wifi join "SSID" "PSK"'  (or adb shell)
deploy-wifi:
	adb push board/wifi.sh /usr/bin/wifi
	adb push board/wifi-dhcp.script /usr/bin/wifi-dhcp.script
	adb shell "chmod +x /usr/bin/wifi /usr/bin/wifi-dhcp.script && wifi status"
```

- [ ] **Step 4: Deploy and verify the non-join paths on hardware**

Run: `make deploy-wifi`
Expected: pushes succeed; `wifi status` prints `wpa_supplicant not running` and `ip=none` (nothing running yet).
Run: `adb shell "wifi; echo rc=\$?"`
Expected: usage line + `rc=1`.
Run: `adb shell "wifi off"`
Expected: `wifi off` (idempotent, rc 0 even with nothing running).

- [ ] **Step 5: Commit**

```bash
git add board/wifi.sh board/wifi-dhcp.script Makefile
git commit -m "wifi: board-side join/status/off script + udhcpc hook"
```

---

### Task 2: Vendor `tiny_jpeg.h` + host encode smoke test

**Files:**
- Create: `vendor/tiny_jpeg/tiny_jpeg.h` (verbatim upstream, public domain)

**Interfaces:**
- Produces: `tje_encode_with_func(tje_write_func*, void* ctx, int quality /*1..3*/, int width, int height, int num_components /*3=RGB*/, const unsigned char* data)` — Task 4 consumes it with quality 3.
- Consumes: nothing.

- [ ] **Step 1: Fetch the header (pinned upstream)**

```bash
mkdir -p vendor/tiny_jpeg
curl -fsSL https://raw.githubusercontent.com/serge-rgb/TinyJPEG/master/tiny_jpeg.h -o vendor/tiny_jpeg/tiny_jpeg.h
head -40 vendor/tiny_jpeg/tiny_jpeg.h
```
Expected: the file starts with serge-rgb's header stating the public-domain/CC0 license grant. Verify the license text is present and record the fetched commit: `curl -fsSL "https://api.github.com/repos/serge-rgb/TinyJPEG/commits?path=tiny_jpeg.h&per_page=1" | grep '"sha"' | head -1` — put that sha in the commit message.

- [ ] **Step 2: Host smoke test (scratchpad, not committed)**

Write `<scratchpad>/tjpeg_test.c`:

```c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TJE_IMPLEMENTATION
#include "tiny_jpeg.h"

static unsigned char out[1 << 20];
static size_t outlen;

static void wr(void *ctx, void *data, int n)
{
    (void)ctx;
    memcpy(out + outlen, data, (size_t)n);
    outlen += (size_t)n;
}

int main(void)
{
    enum { W = 64, H = 64 };
    static unsigned char rgb[W * H * 3];
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            rgb[(y * W + x) * 3 + 0] = (unsigned char)(x * 4);
            rgb[(y * W + x) * 3 + 1] = (unsigned char)(y * 4);
            rgb[(y * W + x) * 3 + 2] = 128;
        }
    if (!tje_encode_with_func(wr, NULL, 3, W, H, 3, rgb)) {
        fprintf(stderr, "encode failed\n");
        return 1;
    }
    if (outlen < 100 || out[0] != 0xFF || out[1] != 0xD8 ||
        out[outlen - 2] != 0xFF || out[outlen - 1] != 0xD9) {
        fprintf(stderr, "bad JPEG framing (len=%zu)\n", outlen);
        return 1;
    }
    printf("ok %zu bytes\n", outlen);
    return 0;
}
```

- [ ] **Step 3: Compile and run on the host**

```bash
cc -I vendor/tiny_jpeg -o <scratchpad>/tjpeg_test <scratchpad>/tjpeg_test.c && <scratchpad>/tjpeg_test
```
Expected: `ok <N> bytes` (N a few KB), exit 0 — SOI/EOI framing correct.

- [ ] **Step 4: Cross-compile check (header must build for the board too)**

```bash
arm-unknown-linux-musleabihf-gcc -O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -I vendor/tiny_jpeg -c -x c - -o /dev/null <<'EOF'
#define TJE_IMPLEMENTATION
#include "tiny_jpeg.h"
EOF
echo rc=$?
```
Expected: `rc=0`, no warnings that indicate float-ABI or musl trouble.

- [ ] **Step 5: Commit**

```bash
git add vendor/tiny_jpeg/tiny_jpeg.h
git commit -m "vendor: tiny_jpeg.h (public domain, upstream sha <sha>)"
```

---

### Task 3: `webserv.c` v1 — HTTP + status page + JSON (no camera yet)

**Files:**
- Create: `src/webserv.c`
- Modify: `Makefile` (`webserv`, `deploy-webserv` targets; `.PHONY`; `clean`)

**Interfaces:**
- Produces: `bin/webserv`; routes `/` (HTML), `/status.json` (JSON), `/camera.jpg` (503 until Task 4), else 404. Functions Task 4 extends: `handle_camera(int c)` (the 503 stub), `send_resp(int c, int code, const char *ctype, const void *body, size_t len)`, `struct status` + `read_status(struct status *st)`.
- Consumes: nothing from other tasks (camera comes in Task 4).

- [ ] **Step 1: Write `src/webserv.c`**

```c
/*
 * webserv.c — raw-socket HTTP server for the KidBright µAI (port 8080).
 *
 * Routes:  /             HTML status page (+ camera snapshot once Task 4 lands)
 *          /status.json  the same numbers as JSON (future MQTT payload shape)
 *          /camera.jpg   latest camera frame (503 stub until the camera task)
 *
 * Single-threaded sequential accept — one LAN client at a time is the use
 * case; per-socket SO_RCVTIMEO/SO_SNDTIMEO keep a stalled client from wedging
 * the loop. HTTP/1.0-style: every response carries Connection: close.
 * Status sources are /proc + sysfs (same as kbdk-core::hwinfo) — no libs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

/* ---------- status ---------- */

struct status {
    char hostname[64];
    double uptime_s;
    double load1;
    long mem_avail_kb;
    double temp_c;   /* -1000 = n/a */
    char ip[32];     /* "none" if no address */
};

static int read_text(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    ssize_t r;
    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0)
        return -1;
    buf[r] = 0;
    return 0;
}

static void iface_ip(const char *ifname, char *out, size_t n)
{
    struct ifreq ifr;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    snprintf(out, n, "none");
    if (fd < 0)
        return;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sa = (struct sockaddr_in *)&ifr.ifr_addr;
        snprintf(out, n, "%s", inet_ntoa(sa->sin_addr));
    }
    close(fd);
}

static void read_status(struct status *st)
{
    char buf[512];

    memset(st, 0, sizeof *st);
    st->temp_c = -1000;
    if (gethostname(st->hostname, sizeof st->hostname) != 0)
        snprintf(st->hostname, sizeof st->hostname, "unknown");
    if (read_text("/proc/uptime", buf, sizeof buf) == 0)
        st->uptime_s = atof(buf);
    if (read_text("/proc/loadavg", buf, sizeof buf) == 0)
        st->load1 = atof(buf);
    if (read_text("/proc/meminfo", buf, sizeof buf) == 0) {
        char *p = strstr(buf, "MemAvailable:");
        if (p)
            st->mem_avail_kb = atol(p + 13);
    }
    if (read_text("/sys/class/thermal/thermal_zone0/temp", buf, sizeof buf) == 0)
        st->temp_c = atof(buf) / 1000.0;
    iface_ip("wlan0", st->ip, sizeof st->ip);
}

/* ---------- http ---------- */

static int send_all(int c, const void *data, size_t len)
{
    const char *p = data;
    while (len > 0) {
        ssize_t w = write(c, p, len);
        if (w <= 0)
            return -1;
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

static int send_resp(int c, int code, const char *ctype,
                     const void *body, size_t len)
{
    char head[256];
    const char *msg = code == 200 ? "OK" :
                      code == 404 ? "Not Found" :
                      code == 503 ? "Service Unavailable" : "Error";
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n", code, msg, ctype, len);
    if (send_all(c, head, (size_t)n) < 0)
        return -1;
    return send_all(c, body, len);
}

/* Task 4 replaces this stub with the real camera route. */
static int g_cam_ok = 0;
static void handle_camera(int c)
{
    static const char msg[] = "camera unavailable\n";
    send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
}

static void handle_root(int c)
{
    struct status st;
    char cam[256], page[4096];
    int n;

    read_status(&st);
    if (g_cam_ok)
        snprintf(cam, sizeof cam,
            "<p><img src=\"/camera.jpg\" width=\"320\" alt=\"camera\"></p>");
    else
        snprintf(cam, sizeof cam, "<p><em>camera unavailable</em></p>");
    n = snprintf(page, sizeof page,
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<title>KidBright uAI</title></head><body>"
        "<h1>KidBright uAI — %s</h1>"
        "<ul>"
        "<li>uptime: %.0f s</li>"
        "<li>load(1m): %.2f</li>"
        "<li>mem available: %ld kB</li>"
        "<li>temp: %.1f C</li>"
        "<li>wlan0: %s</li>"
        "</ul>%s"
        "<p><a href=\"/\">Refresh</a> · <a href=\"/status.json\">status.json</a></p>"
        "</body></html>",
        st.hostname, st.uptime_s, st.load1, st.mem_avail_kb,
        st.temp_c <= -999 ? 0.0 : st.temp_c, st.ip, cam);
    send_resp(c, 200, "text/html", page, (size_t)n);
}

static void handle_json(int c)
{
    struct status st;
    char body[512];
    int n;

    read_status(&st);
    n = snprintf(body, sizeof body,
        "{\"hostname\":\"%s\",\"uptime_s\":%.0f,\"load1\":%.2f,"
        "\"mem_avail_kb\":%ld,\"temp_c\":%.1f,\"ip\":\"%s\",\"camera\":%s}\n",
        st.hostname, st.uptime_s, st.load1, st.mem_avail_kb,
        st.temp_c <= -999 ? 0.0 : st.temp_c, st.ip,
        g_cam_ok ? "true" : "false");
    send_resp(c, 200, "application/json", body, (size_t)n);
}

static void handle_client(int c)
{
    char req[1024], path[256];
    ssize_t r = read(c, req, sizeof req - 1);

    if (r <= 0)
        return;
    req[r] = 0;
    /* request line: METHOD SP PATH SP VERSION */
    if (sscanf(req, "%*s %255s", path) != 1)
        return;
    if (strcmp(path, "/") == 0)
        handle_root(c);
    else if (strcmp(path, "/status.json") == 0)
        handle_json(c);
    else if (strcmp(path, "/camera.jpg") == 0)
        handle_camera(c);
    else
        send_resp(c, 404, "text/plain", "not found\n", 10);
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 8080;
    int s, one = 1;
    struct sockaddr_in addr;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(s, 4) < 0) { perror("listen"); return 1; }
    printf("webserv: listening on :%d\n", port);
    fflush(stdout);

    while (!g_stop) {
        struct timeval tv = { 5, 0 };
        int c = accept(s, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        handle_client(c);
        close(c);
    }
    close(s);
    printf("webserv: bye\n");
    return 0;
}
```

- [ ] **Step 2: Add Makefile targets**

`.PHONY` += `webserv deploy-webserv`. After the `camcc` rule (MPP flags ready for Task 4; harmless now):

```makefile
# Board web server: status page + camera snapshot over HTTP :8080.
# MPP camera resolved at runtime via dlopen (Task 4); tiny_jpeg vendored.
webserv: bin/webserv
bin/webserv: src/webserv.c | bin
	$(CROSS) $(CROSSFLAGS) $(MPPDEF) $(MPPINC) -Ivendor/tiny_jpeg -o $@ $< -ldl -lpthread

deploy-webserv: webserv
	adb push bin/webserv /tmp/webserv
	adb shell "chmod +x /tmp/webserv"
	@echo 'run: adb shell "(LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib /tmp/webserv >/tmp/webserv.log 2>&1 &); echo started"'
```

Add `bin/webserv` to `clean`.

- [ ] **Step 3: Cross-compile**

Run: `make webserv`
Expected: clean build, zero warnings. `file bin/webserv` → ARM EABI5.

- [ ] **Step 4: Run on the board and curl through `adb forward` (no WiFi needed)**

```bash
make deploy-webserv
adb shell "(LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib /tmp/webserv >/tmp/webserv.log 2>&1 &); echo started"
adb forward tcp:18080 tcp:8080
curl -s http://127.0.0.1:18080/ | head -5
curl -s http://127.0.0.1:18080/status.json
curl -s -o /dev/null -w '%{http_code}\n' http://127.0.0.1:18080/camera.jpg
curl -s -o /dev/null -w '%{http_code}\n' http://127.0.0.1:18080/nope
```
Expected: HTML with `KidBright uAI`; JSON with `"camera":false` and plausible numbers (`uptime_s` > 0, `mem_avail_kb` > 10000); `503`; `404`.

- [ ] **Step 5: Stop the server, remove the forward**

```bash
adb shell "kill $(adb shell pidof webserv) 2>/dev/null; echo stopped"
adb forward --remove tcp:18080
```
Expected: `stopped`; `/tmp/webserv.log` ends with `webserv: bye`.

- [ ] **Step 6: Commit**

```bash
git add src/webserv.c Makefile
git commit -m "webserv: raw-socket HTTP status server (camera stub)"
```

---

### Task 4: Camera route — MPP capture thread + AWB + tiny_jpeg

**Files:**
- Modify: `src/webserv.c` (replace the `handle_camera` stub; add the capture thread)

**Interfaces:**
- Consumes: `send_resp` / `g_cam_ok` from Task 3; `tje_encode_with_func` from Task 2; the MPP capture sequence from `src/camcc.c` (dlopen bindings + `SYS_Init`/ISP thread/VI VirChn NV21M) and the gray-world AWB from `src/nnacam.cpp` (`update_awb`).
- Produces: `/camera.jpg` returning a colour-corrected 320×240 JPEG; `g_cam_ok=1` on successful MPP init (page + JSON flip automatically).

Implementation notes (the MPP details live in the repo — port, don't reinvent):
1. Copy from `src/camcc.c`: the `aw_dlsym` binding (`extern void *aw_dlsym(...) __asm__("dlsym")`), the dlopen of `/usr/lib/eyesee-mpp/{libmedia_mpp,libmpp_isp,libmpp_vi}.so`, the exact init order `AW_MPI_SYS_SetConf(nAlignWidth=32)` → `SYS_Init` → `ISP_Init` + `ISP_Run(0)` **on its own pthread** → `VI_CreateVipp(0)`/`SetVippAttr`(320×240 NV21M, MPLANE, MMAP, 5 bufs, 2 planes)/`EnableVipp` → `CreateVirChn(0,0,NULL)`/`EnableVirChn`, and the teardown order. Keep every struct and constant identical to camcc.c — they encode hardware trial-and-error.
2. Copy `update_awb` (gray-world gains, `<<8` fixed point, EMA, clamp 0.4×–2.5×) from `src/nnacam.cpp` and camcc.c's integer NV21→RGB, folding the AWB gains into the per-pixel conversion.
3. New glue (write fresh):

```c
/* Latest colour-corrected RGB frame, produced by the capture thread. */
enum { CAM_W = 320, CAM_H = 240 };
static unsigned char g_rgb[CAM_W * CAM_H * 3];
static pthread_mutex_t g_rgb_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_rgb_valid = 0;

/* capture thread body: forever { GetFrame(500ms); if avgY(sampled)>=8 {
 *   update_awb(...); nv21_to_rgb_awb(y, vu, tmp_rgb); lock; memcpy(g_rgb);
 *   g_rgb_valid=1; unlock; } ReleaseFrame; } — exits when g_stop is set. */

/* JPEG buffer callback for tiny_jpeg */
struct jbuf { unsigned char *p; size_t len, cap; };
static void jbuf_write(void *ctx, void *data, int n)
{
    struct jbuf *b = ctx;
    if (b->len + (size_t)n <= b->cap) {
        memcpy(b->p + b->len, data, (size_t)n);
        b->len += (size_t)n;
    }
}

static void handle_camera(int c)
{
    static unsigned char rgb[CAM_W * CAM_H * 3];
    static unsigned char jpg[256 * 1024];
    struct jbuf b = { jpg, 0, sizeof jpg };
    int ok;

    pthread_mutex_lock(&g_rgb_mu);
    ok = g_rgb_valid;
    if (ok)
        memcpy(rgb, g_rgb, sizeof rgb);
    pthread_mutex_unlock(&g_rgb_mu);
    if (!ok || !g_cam_ok) {
        static const char msg[] = "camera unavailable\n";
        send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
        return;
    }
    if (!tje_encode_with_func(jbuf_write, &b, 3, CAM_W, CAM_H, 3, rgb) ||
        b.len == 0) {
        static const char msg[] = "encode failed\n";
        send_resp(c, 503, "text/plain", msg, sizeof msg - 1);
        return;
    }
    send_resp(c, 200, "image/jpeg", b.p, b.len);
}
```

4. `main`: attempt MPP init before the accept loop; on success set `g_cam_ok=1` and start the capture pthread; on failure log to stdout and continue serving (spec: graceful degradation). On shutdown (`g_stop`): join the thread, MPP teardown in camcc.c's order, then `_exit(0)` after closing sockets.
5. `#define TJE_IMPLEMENTATION` + `#include "tiny_jpeg.h"` once at the top of webserv.c.

- [ ] **Step 1: Implement the camera path per the notes above** (port camcc.c MPP init/teardown + nnacam.cpp AWB; add the thread, jbuf, and real `handle_camera`)

- [ ] **Step 2: Cross-compile**

Run: `make webserv`
Expected: clean build. `arm-unknown-linux-musleabihf-nm -D -u bin/webserv | grep _time64` → empty (dlsym bound via asm alias; no time64 leaks).

- [ ] **Step 3: On-hardware snapshot test via adb forward**

```bash
make deploy-webserv
adb shell "(LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib /tmp/webserv >/tmp/webserv.log 2>&1 &); echo started"
sleep 4   # ISP 3A convergence
adb forward tcp:18080 tcp:8080
curl -s http://127.0.0.1:18080/status.json    # expect "camera":true
curl -s -o /tmp/snap.jpg -w '%{http_code} %{size_download}\n' http://127.0.0.1:18080/camera.jpg
file /tmp/snap.jpg
open /tmp/snap.jpg   # eyeball: recognizable scene, not green-cast, upright
```
Expected: `"camera":true`; `200` with 10–60 KB; `JPEG image data, JFIF`; the picture looks right.

- [ ] **Step 4: Mini-soak + leak check**

```bash
for i in $(seq 1 20); do curl -s -o /dev/null -w '%{http_code} ' http://127.0.0.1:18080/camera.jpg; done; echo
adb shell "grep -E 'VmRSS' /proc/\$(pidof webserv)/status; ls /proc/\$(pidof webserv)/fd | wc -l"
```
Expected: twenty `200`s; VmRSS stable (~ a few MB + MPP buffers) and fd count constant (≈ 6–10) — record both numbers for the Task 5 soak comparison.

- [ ] **Step 5: Stop server, remove forward, commit**

```bash
adb shell "kill $(adb shell pidof webserv) 2>/dev/null"
adb forward --remove tcp:18080
git add src/webserv.c
git commit -m "webserv: MPP camera thread + AWB + tiny_jpeg /camera.jpg"
```

---

### Task 5: End-to-end over WiFi (INTERACTIVE) + docs

**Files:**
- Create: `docs/research/2026-07-02-wifi-webserver-bringup.md`
- Modify: `CLAUDE.md` (capability table: new **WiFi** row + new **Web server** row; "Board-side programs" bullet for `webserv.c`/`wifi`), `README.md` (What-works table + a `## WiFi + web server` section + tree/build lines)

**Interfaces:**
- Consumes: `wifi join` (Task 1), the full server (Task 4), the user's 2.4 GHz SSID/PSK (asked at run time, never committed).
- Produces: verified capability + docs. This closes the spec.

- [ ] **Step 1: Join WiFi (ask the user for SSID/PSK at the prompt)**

```bash
adb shell 'wifi join "<SSID>" "<PSK>"'
adb shell 'wifi status'
```
Expected: `IP <addr>` printed; status shows `wpa_state=COMPLETED`, an `rssi=` line, `ip=<addr>`. ADB still works (USB link unaffected).

- [ ] **Step 2: Start the server; user opens it in the Mac browser**

```bash
adb shell "(LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib /tmp/webserv >/tmp/webserv.log 2>&1 &); echo started"
```
Ask the user to open `http://<addr>:8080/` — expected: status page renders with live numbers and a recognizable camera image; Refresh updates the image. Also `curl -s http://<addr>:8080/status.json | python3 -m json.tool` from the Mac parses.

- [ ] **Step 3: Soak — 100 snapshots over WiFi**

```bash
for i in $(seq 1 100); do curl -s -o /dev/null -w '%{http_code}\n' http://<addr>:8080/camera.jpg; done | sort | uniq -c
adb shell "grep VmRSS /proc/\$(pidof webserv)/status; ls /proc/\$(pidof webserv)/fd | wc -l"
```
Expected: `100 200`; VmRSS/fd match Task 4's numbers (no leak).

- [ ] **Step 4: Teardown/rejoin cycle**

```bash
adb shell 'wifi off'      # expect: wifi off; server's /status.json ip flips to "none"
adb shell 'wifi join "<SSID>" "<PSK>"'   # expect: IP again (often the same lease)
```

- [ ] **Step 5: Write the research doc**

`docs/research/2026-07-02-wifi-webserver-bringup.md`: date, what shipped, measured numbers (association time, DHCP time, RSSI, snapshot latency over WiFi via `curl -w '%{time_total}'`, JPEG sizes, VmRSS), plus any gotchas hit during Tasks 1–4 (each with symptom → cause → fix).

- [ ] **Step 6: Update CLAUDE.md and README**

CLAUDE.md capability table gains:
- **WiFi** row: ✅ done — `board/wifi.sh` → `/usr/bin/wifi` (`join/status/off`, wraps stock wpa_supplicant+udhcpc with our own dhcp hook, 2.4 GHz only, prints IP; credentials never in the repo).
- **Web server** row: ✅ done — `webserv.c` raw-socket HTTP :8080 (`/`, `/status.json`, `/camera.jpg` — MPP capture thread + gray-world AWB + vendored public-domain tiny_jpeg; camera failure degrades to 503; `/status.json` is the future MQTT payload shape).
README: What-works rows + `## WiFi + web server` section with the three commands (deploy-wifi, wifi join, start server) + src-tree and build lines.

- [ ] **Step 7: Commit**

```bash
git add docs/research/2026-07-02-wifi-webserver-bringup.md CLAUDE.md README.md
git commit -m "docs: WiFi + web server verified end-to-end on hardware"
```
