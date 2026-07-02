# WiFi bring-up + board web server — design

Date: 2026-07-02
Status: approved (brainstormed with user 2026-07-02)
Sequence: this is the connectivity step **before MQTT** (which gets its own
spec). `/status.json` here deliberately defines the payload shape MQTT will
publish later.

## Goal

Get the KidBright µAI onto the user's WiFi and serve a web page **from the
board**: hardware status + a camera snapshot, reachable from any browser on the
LAN. First network capability of the toolkit; everything raw-syscall C plus the
board's existing WiFi userland.

## Board facts (probed 2026-07-02, don't re-derive)

- WiFi userland is complete and dormant: `/usr/sbin/wpa_supplicant`,
  `/usr/sbin/wpa_cli`, `/sbin/udhcpc` all present; nothing running.
- `/etc/wpa_supplicant.conf` exists with a stale network (`ssid="IoT"`) —
  proof the stock stack used exactly this path. `update_config=1`,
  `ctrl_interface=/var/run/wpa_supplicant`, `country=TH`.
- `wlan0` is UP (no IP), MAC f0:a8:82:0c:57:bd; `wlan1` down (second RTL8189FS
  interface, unused). Driver `8189fs` already loaded; **2.4 GHz b/g/n only**.
- `/etc/wifi/` has `udhcpc_wlan0` + wpa overlay confs (OpenWrt-style
  procd scripts — we do NOT use procd; we run the daemons directly).
- **No busybox `httpd` applet** — the web server must be ours.
- ADB (USB) and WiFi coexist; ADB stays the deploy channel.

## Deliverable 1 — `wifi` board script

`board/wifi.sh` in the repo, deployed to `/usr/bin/wifi` on the board
(`make deploy-wifi`, push + chmod via the md5-verified channel). BusyBox sh.

```
wifi join "SSID" "PSK"   # write config, start wpa_supplicant+udhcpc, print IP
wifi status              # association state, IP, RSSI
wifi off                 # kill daemons, flush wlan0
```

- `join`: rewrites `/etc/wpa_supplicant.conf` (plain `psk="..."`; WPA-PSK),
  kills stale `wpa_supplicant`/`udhcpc`, starts `wpa_supplicant -B -i wlan0 -c
  /etc/wpa_supplicant.conf`, then `udhcpc -i wlan0 -b -q`; polls `wpa_cli
  status` + `ifconfig wlan0` up to ~20 s; success prints `IP <addr>` and exits
  0. Failure prints the `wpa_cli status` output and exits non-zero (composes
  with `uai`/`kbdk exec` rc capture).
- Open networks (`key_mgmt=NONE`) supported via empty PSK.
- Credentials never enter the repo; they're arguments at run time.
- The script is idempotent (`join` twice = reconfigure + restart).

## Deliverable 2 — `webserv.c` board web server

Single-file raw-socket HTTP server (`src/webserv.c`), cross-compiled like the
other board tools. Port **8080**. Single-threaded sequential accept loop —
one request at a time is correct for a one-user LAN tool (no threads, no
fork; a slow client can't wedge the camera because writes are bounded by a
send timeout).

### Routes

| route | response |
| --- | --- |
| `/` | HTML status page: hostname, uptime, load, MemAvailable, SoC temperature, wlan0 IP + a `<img src="/camera.jpg">` and a Refresh button. Inline HTML string, no assets. |
| `/status.json` | same data as JSON: `{"hostname":..., "uptime_s":..., "load1":..., "mem_avail_kb":..., "temp_c":..., "ip":...}` — **this schema is the future MQTT payload**. |
| `/camera.jpg` | newest camera frame as JPEG (quality ~85, 320×240). |
| other | `404 text/plain`. |

Request parsing is minimal: read the request line, extract the path, ignore
headers (read-and-discard until CRLF CRLF with a timeout). HTTP/1.0-style
`Connection: close` on every response.

### Camera path (approach A — CPU JPEG, chosen over VENC hardware JPEG)

- MPP VI + ISP initialised **once at startup**, exactly the proven `camcc.c`
  sequence (dlopen `/usr/lib/eyesee-mpp/{libmedia_mpp,libmpp_isp,libmpp_vi}.so`,
  `aw_dlsym` musl-1.1.16 binding, ISP_Run on its own thread, NV21M VirChn).
  Free-running capture keeps the ISP's 3A converged; the request handler takes
  the **latest** frame.
- Gray-world AWB per frame (port of `nnacam.cpp`'s `update_awb`) so snapshots
  aren't ISP-green.
- NV21→RGB (BT.601 full-range integer, as `camcc.c`) → JPEG via **vendored
  `vendor/tiny_jpeg/tiny_jpeg.h`** (Sergio Gonzalez, public domain — license
  header kept verbatim; encode to a memory buffer via its write-callback API).
  A 320×240 encode is tens of ms on the A7 — fine for snapshots; MJPEG
  streaming is explicitly out of scope (that's when VENC hardware JPEG becomes
  worth conquering).
- Skip black glitch frames (avg-Y gate like `cammpp.c`'s dump logic): if the
  candidate frame's sampled avg Y < 8, keep the previous good frame.
- **Graceful degradation**: if MPP init fails, the server still serves `/` and
  `/status.json`; `/camera.jpg` returns `503` and the page shows "camera
  unavailable". Camera state is a startup decision, not per-request.

### Status sources

`/proc/uptime`, `/proc/loadavg`, `/proc/meminfo` (MemAvailable),
`/sys/class/thermal/thermal_zone0/temp` (fall back to `n/a` if absent — same
sources kbdk-core::hwinfo uses), `ioctl(SIOCGIFADDR)` on wlan0 for the IP.
No time64-exposed libc calls: timing from `/proc/uptime`, socket timeouts via
`setsockopt(SO_RCVTIMEO/SO_SNDTIMEO)` (plain struct timeval is safe — musl
1.1 layout), `poll` not `select`.

### Lifecycle

- Foreground by default (log lines to stdout); backgrounding on the board uses
  the established `(webserv >/tmp/webserv.log 2>&1 &)` subshell idiom.
- SIGINT/SIGTERM → close listen socket, MPP teardown (DisableVirChn/Vipp,
  ISP_Stop/Exit, SYS_Exit), then `_exit(0)`.
- `SO_REUSEADDR` so restarts don't wait out TIME_WAIT.

### Build

- `make webserv` — `$(CROSS) $(CROSSFLAGS) $(MPPDEF) $(MPPINC) -o bin/webserv
  src/webserv.c -ldl -lpthread` (pattern: `camcc`).
- `make deploy-webserv` — push + chmod; run with
  `LD_LIBRARY_PATH=/usr/lib/eyesee-mpp:/usr/lib /tmp/webserv [port]`.

## Verification (on hardware, end to end)

1. `wifi join` on the user's 2.4 GHz network → prints an IP; `wifi status`
   shows COMPLETED + RSSI; ADB still works.
2. From the Mac browser: `http://<ip>:8080/` renders status + a recognizable,
   colour-corrected camera image; Refresh updates it.
3. `curl http://<ip>:8080/status.json | python3 -m json.tool` parses.
4. Soak: 100 sequential `curl /camera.jpg` — all 200s, and the server's
   `VmRSS` (via `/proc/<pid>/status`) is flat within noise afterwards (no
   fd/heap leak; also `ls /proc/<pid>/fd | wc -l` constant).
5. `wifi off` tears down cleanly; `wifi join` again reconnects.
6. Results recorded in `docs/research/2026-07-02-wifi-webserver-bringup.md` +
   CLAUDE.md capability table (**WiFi** row + **Web server** row) + README.

## Out of scope (deliberate)

- MJPEG / streaming (future; VENC hardware JPEG is the right vehicle then).
- HTTPS, auth, concurrent clients — this is a LAN demo/tool, documented as such.
- AP-mode provisioning, wlan1, WiFi at boot (rc script) — manual `wifi join`
  per session is fine for now (documented; easy follow-up if wanted).
- MQTT — next project; consumes this WiFi bring-up + the `/status.json` schema.
