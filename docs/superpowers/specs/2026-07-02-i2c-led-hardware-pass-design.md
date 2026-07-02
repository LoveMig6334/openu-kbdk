# I²C / LED hardware pass — design

Date: 2026-07-02
Status: approved (brainstormed with user 2026-07-02)
Scope note: WiFi + MQTT connectivity was raised in the same conversation but is
**explicitly out of scope** here — it gets its own brainstorm/spec after this pass.

## Goal

Close the two remaining hardware gaps ahead of the publish milestone:

1. **I²C capability** — the CLAUDE.md capability table lists I²C as "ready, not yet
   written". Ship `src/i2ctool.c`, a raw-ioctl I²C tool in the toolkit's established
   style, and use it to **identify the three unidentified chips** on `/dev/i2c-1`
   (0x48, 0x51, 0x62 — no kernel driver bound, exact parts unconfirmed).
2. **LED pin confirmation** — `ledblink.c` ships placeholder defaults because the
   running device tree (generic M2Dock profile) declares no GPIO LED. The physical
   KidBright µAI **does** have a small white LED labeled "LED" on the PCB, observed
   to blink during UART uploads. Find out what drives it and record the answer.

Both results land in a dated research doc + updates to CLAUDE.md (capability table,
hardware inventory) and, if a GPIO pin is confirmed, `ledblink.c`'s defaults.

## Context / prior findings (do not re-derive)

- `docs/research/2026-06-21-led-gpio-investigation.md`: no `gpio-leds` DT node, no
  `/sys/class/leds`; every kernel-claimed GPIO line is a non-LED function. Claimed
  lines (hard-exclude from any toggling): **PE16/gpio-144 camera reset,
  PE17/gpio-145 camera power-down, PH4/gpio-228 wlan_regon, PH5/gpio-229 +
  PD21/gpio-117 LCD**. Main PIO bank (PA–PI) = `/dev/gpiochip1` base 0; R_PIO/PL =
  `/dev/gpiochip0` base 352.
- The white LED blinking on UART-upload activity suggests a **TX-activity LED**
  (hardwired via transistor) or a bootloader-driven GPIO — test cheapest first.
- I²C-1 also hosts the camera at 0x3c (driver `ov2685_mipi` bound) — presence-only
  in scans, never register-read.
- Board access: ADB preferred (serial 20080411), `bin/uai` serial fallback. Board
  kernel 4.9.118, musl 1.1.16 (time64 trap: bind plain symbols via `__asm__` alias
  if any time-related libc call is needed — see `aw_nanosleep` in `ledblink.c`).

## Deliverable 1 — `src/i2ctool.c`

A single self-contained board tool (pattern: `audio.c`, `ledblink.c` — raw UAPI
ioctls, no vendor libs, no alsa/i2c-tools heritage). Uses `linux/i2c.h` +
`linux/i2c-dev.h` from the sysroot.

### CLI

```
i2ctool scan [BUS]                 # default bus 1; read-probe 0x03..0x77, print map
i2ctool dump BUS ADDR [FIRST LAST] # register dump, default 0x00..0xFF
i2ctool read BUS ADDR REG [N]      # N bytes (default 1) from register REG
i2ctool write BUS ADDR REG B...    # write REG then data bytes (identified chips only)
```

All numeric args accept hex (`0x51`) or decimal. Exit code 0 on success, non-zero
on open/ioctl/NAK failures (composes with `uai exec` / `kbdk exec` rc capture).

### Implementation choices (settled)

- **`I2C_RDWR`** (`struct i2c_rdwr_ioctl_data`) for register access: one combined
  transaction — write the register pointer, repeated-START, read N bytes. This is
  what register-addressed RTCs/sensors require; plain write-then-read with a STOP
  in between is wrong for some parts.
- **Scan probes with a 1-byte read**, not a quick-write: SMBus quick-write probing
  is known to corrupt some chips (e.g. certain EEPROM write-enables). A read NAK is
  harmless. Addresses that NAK print `--`; ACK prints the address.
- `I2C_FUNCS` checked at open; requires `I2C_FUNC_I2C`.
- No sleeps/timing calls in the normal path (no time64 exposure). If a settle delay
  ever becomes necessary, use the `aw_nanosleep` `__asm__("nanosleep")` idiom.
- Build: `make i2ctool` / `make deploy-i2ctool` mirroring `ledblink` (CROSSFLAGS:
  `-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard`).

### Safety rules baked into the pass (procedure, not code)

- Unknown chips are **read-only** until identified. `write` exists in the tool but
  is used in this pass only if an identified chip needs a benign, documented poke
  (none anticipated).
- 0x3c (camera) is never dumped — the ISP owns it; a register read mid-stream could
  perturb capture. Scan-presence only.

## Deliverable 2 — chip identification (on-hardware session, read-only)

1. **Device-tree dump first**: `find /proc/device-tree -path '*i2c*'` + full
   `twi1`/`i2c@` node dump (`tr -d '\0'`) — the DT may name the parts outright even
   with no driver bound.
2. **Web check**: search for the KidBright µAI schematic / NECTEC hardware docs —
   the official BOM may name all three chips (and possibly the LED wiring, which
   would short-circuit Deliverable 3).
3. **Fingerprint with `i2ctool`** (priors, strongest first):
   - **0x51 → PCF8563 RTC** (0x51 is its fixed address): dump regs 0x00–0x0F twice
     ~2 s apart; ticking BCD seconds in reg 0x02 confirms.
   - **0x48 → temp sensor or ADC**: LM75 (temp in reg 0x00 plausible 20–45 °C,
     conf/thyst/tos at 0x01–0x03 with known defaults), TMP102 (config default
     0x60A0), ADS1115 (config default 0x8583), PCF8591 (no register semantics —
     reads return ADC stream). Distinguish by layout + defaults.
   - **0x62 → open**: full dump + match against candidates (MCP4725 DAC, light /
     gesture sensors, …); the schematic search is expected to do the heavy lifting.
4. Record: identified part numbers (or best-effort fingerprints with the evidence),
   in the research doc + CLAUDE.md hardware-inventory I²C row.

## Deliverable 3 — LED hunt (interactive; user watches the board)

Cheapest evidence first; stop at the first confirmation.

- **Phase 0 — UART-activity test** (free, safe): blast data out the console UART
  (a `bin/uai push` of a junk file, or `echo`-loop to `/dev/ttyS0` over ADB) while
  the user watches the white LED. Flicker ⇒ it's a **TX-activity LED**: document
  that it is not a GPIO, note that it *is* software-blinkable by writing to the
  UART, and stop. Also try RX-side (host→board vs board→host) to attribute the line.
- **Phase 1 — read-only pin re-check**: re-scan `/sys/kernel/debug/sunxi_pinctrl`
  for *unclaimed* pins muxed as GPIO-output (function == 1) whose data bit changes
  across a reboot/upload — candidates for a bootloader-driven LED the DT doesn't own.
- **Phase 2 — interactive GPIO sweep**: `ledblink [chip] [line]` (existing sweep
  mode, v1-handle fallback already built) over the vetted candidate list from
  phase 1, one line at a time, user calls "blinking!" or "nothing". Hard-excluded:
  PE16, PE17, PH4, PH5, PD21, and any pin whose pinctrl function reads as a
  peripheral (`twi*`, `uart*`, `lcd*`, `sdc*`, …).
- **Outcome recording**: whichever way it resolves —
  - GPIO found → set `ledblink.c` `LED_CHIP`/`LED_LINE` defaults (drop the
    `/* HW-CONFIRM */` markers), update CLAUDE.md GPIO row + hardware inventory,
    append the confirmed mapping to the 2026-06-21 investigation doc.
  - UART-activity LED → document in the investigation doc + CLAUDE.md (GPIO row
    stays "no GPIO LED"; note the UART-write blink trick).
  - Nothing found → negative result documented with the sweep list.

## Verification

- `i2ctool` verified on hardware: `scan 1` shows exactly {0x3c, 0x48, 0x51, 0x62};
  `dump`/`read` produce stable, sensible data on the identified chips; rc propagates
  through `kbdk exec`/`uai exec`.
- No host-side unit tests: the tool is a thin ioctl wrapper with no parseable logic
  worth extracting (consistent with `audio.c`/`ledblink.c` precedent). The BCD/
  fingerprint interpretation happens in the investigation write-up, not in code.
- LED result is user-witnessed (interactive session) and written down with evidence.
- Docs updated: new `docs/research/2026-07-02-i2c-device-identification.md`,
  updates to `docs/research/2026-06-21-led-gpio-investigation.md`, CLAUDE.md
  capability table (I²C row → ✅ done; GPIO row updated with the LED answer) and
  hardware inventory (I²C device names), README if the capability list appears there.

## Out of scope

- SPI tool (`/dev/spidev1.0`) — nothing known wired to it; separate small task.
- WiFi + MQTT connectivity — next brainstorm.
- Writing drivers/configuration for the identified chips (e.g. setting the RTC) —
  follow-up once identities are known.
