# I²C / LED Hardware Pass Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
>
> **Human-in-the-loop warning:** Tasks 3 and 4 are on-hardware investigation
> sessions. Task 4 (LED hunt) REQUIRES the user physically watching the board —
> do not run it from a subagent; run it inline with the user present.

**Goal:** Ship `src/i2ctool.c` (raw-ioctl I²C capability), identify the three unknown chips at 0x48/0x51/0x62 on `/dev/i2c-1`, and resolve what drives the white "LED" on the PCB.

**Architecture:** One self-contained board C tool (`i2ctool`) in the established `audio.c`/`ledblink.c` pattern — raw UAPI ioctls via `I2C_RDWR` combined transactions, no vendor libs. Then two evidence-gathering hardware sessions whose findings land in a dated research doc, CLAUDE.md, and (if a GPIO pin is confirmed) `ledblink.c` defaults.

**Tech Stack:** C (cross-compiled `arm-unknown-linux-musleabihf-gcc`), `linux/i2c.h` + `linux/i2c-dev.h` UAPI, ADB (preferred) / `bin/uai` (fallback) for board access.

Spec: `docs/superpowers/specs/2026-07-02-i2c-led-hardware-pass-design.md`

## Global Constraints

- Cross-compile flags, verbatim: `-O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard` (wrong float ABI silently faults on the board). Toolchain needs `/opt/homebrew/bin` on PATH.
- Board access order: `adb` (serial `20080411`) first; `./bin/uai` serial only as fallback. Only one process may hold the serial port.
- **Read-only on unknown I²C chips.** `i2ctool write` is never used on 0x48/0x51/0x62 in this pass. Address 0x3c (camera) is scan-presence only — never register-read (the ISP owns it).
- **GPIO hard-exclusion list — never toggle:** PE16/gpio-144 (camera reset), PE17/gpio-145 (camera pwdn), PH4/gpio-228 (wlan_regon), PH5/gpio-229 (LCD), PD21/gpio-117 (LCD), and any pin whose `sunxi_pinctrl` function reads as a peripheral (`twi*`, `uart*`, `lcd*`, `sdc*`, `spi*`, `pwm*`, `mipi*`, `ncsi*`).
- musl 1.1.16 time64 trap: no `clock_gettime`/`gettimeofday`/`nanosleep` direct calls in board code; if a delay is needed use the `__asm__("nanosleep")` alias idiom from `src/ledblink.c`. `i2ctool` needs no sleeps.
- Board kernel is 4.9: chips are `/dev/gpiochip1` = main PIO (base 0), `/dev/gpiochip0` = R_PIO (base 352).

---

### Task 1: `src/i2ctool.c` + Makefile targets

**Files:**
- Create: `src/i2ctool.c`
- Modify: `Makefile` (targets `i2ctool`, `deploy-i2ctool`; `.PHONY`; `clean`)

**Interfaces:**
- Produces: `bin/i2ctool` board binary. CLI (all numbers hex `0x..` or decimal):
  - `i2ctool scan [BUS]` — default bus 1; i2cdetect-style grid; rc 0.
  - `i2ctool dump BUS ADDR [FIRST LAST]` — default 0x00–0xFF, 16-byte rows; rows that NAK print `--`.
  - `i2ctool read BUS ADDR REG [N]` — N (default 1) bytes from REG, hex on one line.
  - `i2ctool write BUS ADDR REG BYTE...` — write REG then bytes; rc non-zero on NAK.
- Consumes: nothing from other tasks.

No host-side unit tests (per spec: thin ioctl wrapper, `audio.c`/`ledblink.c` precedent). The test cycle is: cross-compile clean, then on-hardware `scan` shows exactly the four known addresses.

- [ ] **Step 1: Write `src/i2ctool.c`**

```c
/*
 * i2ctool.c — raw I²C for the KidBright µAI (V831), no vendor libs, no i2c-tools.
 *
 * Talks straight to /dev/i2c-N with I2C_RDWR combined transactions
 * (write register pointer, repeated-START, read), which is what
 * register-addressed RTCs/sensors require.
 *
 *   i2ctool scan [BUS]                  probe 0x03..0x77 with a 1-byte read
 *   i2ctool dump BUS ADDR [FIRST LAST]  register dump (default 0x00..0xFF)
 *   i2ctool read BUS ADDR REG [N]       N bytes (default 1) from REG
 *   i2ctool write BUS ADDR REG BYTE...  write REG then data bytes
 *
 * Scan uses a read probe, not an SMBus quick-write: quick-write is known to
 * corrupt some parts (e.g. write-enable latches); a read NAK is harmless.
 * Exit code: 0 on success, 1 on usage/open/ioctl failure (composes with the
 * sentinel rc capture in uai/kbdk exec).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

static int open_bus(long bus)
{
    char path[32];
    unsigned long funcs = 0;
    int fd;

    snprintf(path, sizeof path, "/dev/i2c-%ld", bus);
    fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (ioctl(fd, I2C_FUNCS, &funcs) < 0) {
        fprintf(stderr, "I2C_FUNCS: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    if (!(funcs & I2C_FUNC_I2C)) {
        fprintf(stderr, "%s lacks plain-I2C transfers (funcs=0x%lx)\n", path, funcs);
        close(fd);
        return -1;
    }
    return fd;
}

/* 1-byte read probe: ACK = device present. */
static int probe_read(int fd, unsigned addr)
{
    unsigned char b;
    struct i2c_msg m = { (unsigned short)addr, I2C_M_RD, 1, &b };
    struct i2c_rdwr_ioctl_data x = { &m, 1 };
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

/* Combined transaction: write reg pointer, repeated-START, read n bytes. */
static int reg_read(int fd, unsigned addr, unsigned reg, unsigned char *buf, unsigned n)
{
    unsigned char r = (unsigned char)reg;
    struct i2c_msg m[2] = {
        { (unsigned short)addr, 0,        1,                  &r  },
        { (unsigned short)addr, I2C_M_RD, (unsigned short)n,  buf },
    };
    struct i2c_rdwr_ioctl_data x = { m, 2 };
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

static int reg_write(int fd, unsigned addr, unsigned reg, const unsigned char *data, unsigned n)
{
    unsigned char buf[1 + 32];
    struct i2c_msg m = { (unsigned short)addr, 0, (unsigned short)(1 + n), buf };
    struct i2c_rdwr_ioctl_data x = { &m, 1 };

    if (n > 32) {
        fprintf(stderr, "write: max 32 data bytes\n");
        return -1;
    }
    buf[0] = (unsigned char)reg;
    memcpy(buf + 1, data, n);
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

static unsigned long num(const char *s)   /* accepts 0x.. or decimal */
{
    return strtoul(s, NULL, 0);
}

static int cmd_scan(long bus)
{
    int fd = open_bus(bus);
    unsigned addr, found = 0;

    if (fd < 0)
        return 1;
    printf("bus %ld:  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n", bus);
    for (addr = 0x00; addr < 0x80; addr++) {
        if ((addr & 0x0f) == 0)
            printf("%02x:    ", addr);
        if (addr < 0x03 || addr > 0x77)
            printf("   ");
        else if (probe_read(fd, addr) == 0) {
            printf("%02x ", addr);
            found++;
        } else
            printf("-- ");
        if ((addr & 0x0f) == 0x0f)
            printf("\n");
    }
    printf("%u device(s)\n", found);
    close(fd);
    return 0;
}

static int cmd_dump(long bus, unsigned addr, unsigned first, unsigned last)
{
    int fd = open_bus(bus);
    unsigned row, i;

    if (fd < 0)
        return 1;
    for (row = first & ~0xfu; row <= last; row += 16) {
        unsigned char buf[16];
        printf("%02x:", row);
        if (reg_read(fd, addr, row, buf, 16) == 0) {
            for (i = 0; i < 16; i++) {
                if (row + i < first || row + i > last)
                    printf("   ");
                else
                    printf(" %02x", buf[i]);
            }
        } else {
            for (i = 0; i < 16; i++)
                printf(" --");
        }
        printf("\n");
    }
    close(fd);
    return 0;
}

static int cmd_read(long bus, unsigned addr, unsigned reg, unsigned n)
{
    int fd = open_bus(bus);
    unsigned char buf[256];
    unsigned i;

    if (fd < 0)
        return 1;
    if (n < 1 || n > sizeof buf) {
        fprintf(stderr, "read: N must be 1..256\n");
        close(fd);
        return 1;
    }
    if (reg_read(fd, addr, reg, buf, n) < 0) {
        fprintf(stderr, "read 0x%02x@0x%02x: %s\n", reg, addr, strerror(errno));
        close(fd);
        return 1;
    }
    for (i = 0; i < n; i++)
        printf("%02x%c", buf[i], (i + 1 == n) ? '\n' : ' ');
    close(fd);
    return 0;
}

static int cmd_write(long bus, unsigned addr, unsigned reg, char **argv, int n)
{
    int fd = open_bus(bus);
    unsigned char data[32];
    int i;

    if (fd < 0)
        return 1;
    if (n < 1 || n > 32) {
        fprintf(stderr, "write: 1..32 data bytes\n");
        close(fd);
        return 1;
    }
    for (i = 0; i < n; i++)
        data[i] = (unsigned char)num(argv[i]);
    if (reg_write(fd, addr, reg, data, (unsigned)n) < 0) {
        fprintf(stderr, "write 0x%02x@0x%02x: %s\n", reg, addr, strerror(errno));
        close(fd);
        return 1;
    }
    printf("ok\n");
    close(fd);
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: i2ctool scan [BUS]\n"
        "       i2ctool dump BUS ADDR [FIRST LAST]\n"
        "       i2ctool read BUS ADDR REG [N]\n"
        "       i2ctool write BUS ADDR REG BYTE...\n"
        "numbers are hex (0x..) or decimal; default BUS 1\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 1;
    }
    if (strcmp(argv[1], "scan") == 0)
        return cmd_scan(argc > 2 ? (long)num(argv[2]) : 1);
    if (strcmp(argv[1], "dump") == 0 && argc >= 4)
        return cmd_dump((long)num(argv[2]), (unsigned)num(argv[3]),
                        argc > 4 ? (unsigned)num(argv[4]) : 0x00,
                        argc > 5 ? (unsigned)num(argv[5]) : 0xff);
    if (strcmp(argv[1], "read") == 0 && argc >= 5)
        return cmd_read((long)num(argv[2]), (unsigned)num(argv[3]),
                        (unsigned)num(argv[4]),
                        argc > 5 ? (unsigned)num(argv[5]) : 1);
    if (strcmp(argv[1], "write") == 0 && argc >= 6)
        return cmd_write((long)num(argv[2]), (unsigned)num(argv[3]),
                         (unsigned)num(argv[4]), argv + 5, argc - 5);
    usage();
    return 1;
}
```

- [ ] **Step 2: Add Makefile targets**

In `Makefile`, add `i2ctool` and `deploy-i2ctool` to the `.PHONY` line (line 29–32), then add after the `ledblink` rule (after line 59):

```makefile
# Raw I2C via /dev/i2c-N I2C_RDWR ioctls (scan/dump/read/write, no vendor lib).
# Read-probe scanning on purpose — SMBus quick-write probing can corrupt parts.
i2ctool: bin/i2ctool
bin/i2ctool: src/i2ctool.c | bin
	$(CROSS) $(CROSSFLAGS) -o $@ $<
```

And next to `deploy-ledblink` (after line 169):

```makefile
deploy-i2ctool: i2ctool
	$(UAI) push bin/i2ctool /tmp/i2ctool && $(UAI) exec "chmod +x /tmp/i2ctool"
	@echo 'run: ./bin/uai exec "/tmp/i2ctool scan 1"'
```

Add `bin/i2ctool` to the `clean` rule's file list (line 213–215).

- [ ] **Step 3: Cross-compile**

Run: `make i2ctool`
Expected: `arm-unknown-linux-musleabihf-gcc -O2 -mcpu=cortex-a7 ... -o bin/i2ctool src/i2ctool.c`, zero warnings, `bin/i2ctool` exists. Check ABI: `file bin/i2ctool` → `ELF 32-bit LSB executable, ARM, EABI5` (hard-float build like the other board tools; static or dynamic against musl are both fine — the board has the musl 1.1.16 loader). Check for time64 leaks: `arm-unknown-linux-musleabihf-nm -D -u bin/i2ctool 2>/dev/null | grep _time64` → no output.

- [ ] **Step 4: Deploy and verify scan on hardware**

Run: `adb push bin/i2ctool /tmp/i2ctool && adb shell "chmod +x /tmp/i2ctool && /tmp/i2ctool scan 1"`
Expected: the grid marks exactly `3c`, `48`, `51`, `62` (4 devices). Also run `/tmp/i2ctool scan 2` → `0 device(s)` (bus 2 is known-empty).
If adb is unavailable: `make deploy-i2ctool && ./bin/uai exec "/tmp/i2ctool scan 1"`.

- [ ] **Step 5: Verify rc propagation**

Run: `adb shell "/tmp/i2ctool read 1 0x51 0x02 1 && echo RC_OK"` → one hex byte then `RC_OK`.
Run: `adb shell "/tmp/i2ctool read 1 0x27 0x00 1 || echo RC_FAIL"` → error line then `RC_FAIL` (0x27 is a known-empty address; the read NAKs).

- [ ] **Step 6: Commit**

```bash
git add src/i2ctool.c Makefile
git commit -m "i2ctool: raw I2C_RDWR scan/dump/read/write board tool"
```

---

### Task 2: Device-tree + schematic evidence for the I²C chips

**Files:**
- Create: `docs/research/2026-07-02-i2c-device-identification.md` (started here, finished in Task 3)

**Interfaces:**
- Consumes: nothing (read-only board queries + web).
- Produces: the research doc skeleton with DT + schematic evidence; a candidate identity per address that Task 3 confirms or refutes by fingerprint.

- [ ] **Step 1: Dump the I²C nodes from the live device tree**

Run:
```bash
adb shell "find /proc/device-tree -type d -name 'twi*' -o -type d -name 'i2c*'"
adb shell "for d in /proc/device-tree/soc*/twi*; do echo == \$d; ls \$d; for c in \$d/*/; do echo -- \$c; cat \$c/compatible 2>/dev/null | tr -d '\0'; echo; cat \$c/reg 2>/dev/null | hexdump -C; done; done"
```
Expected: the `twi1` node exists (`status okay`); child nodes may name devices (`compatible` strings and `reg` values 0x48/0x51/0x62). The M2Dock DT likely has none besides the sensor — record either way.

- [ ] **Step 2: Search for the KidBright µAI schematic / BOM**

Web-search (host side): `KidBright µAI schematic`, `KidBright uAI NECTEC hardware`, `KidBright AI board V831 sensor RTC schematic`. NECTEC publishes KidBright hardware docs; the BOM may name all three chips and the LED wiring. Record findings (or their absence) with URLs.

- [ ] **Step 3: Start the research doc**

Create `docs/research/2026-07-02-i2c-device-identification.md` with: date, method (read-only, tool used), the DT evidence from step 1, the schematic/web evidence from step 2, and a "candidates" table for 0x48/0x51/0x62 (prior candidates from the spec: 0x51 → PCF8563 RTC; 0x48 → LM75/TMP102/ADS1115/PCF8591; 0x62 → SCD4x CO₂ (fixed 0x62) / MCP4725 DAC / schematic answer). Leave a "Fingerprint results" section header for Task 3.

- [ ] **Step 4: Commit**

```bash
git add docs/research/2026-07-02-i2c-device-identification.md
git commit -m "docs: I2C chip identification — DT + schematic evidence"
```

---

### Task 3: Register fingerprinting of 0x51 / 0x48 / 0x62

**Files:**
- Modify: `docs/research/2026-07-02-i2c-device-identification.md` (fingerprint results + verdicts)

**Interfaces:**
- Consumes: `/tmp/i2ctool` on the board (Task 1); candidates table (Task 2).
- Produces: identified part numbers (or documented best-effort fingerprints) for the three addresses — Task 5 copies these into CLAUDE.md.

All reads only. Never touch 0x3c.

- [ ] **Step 1: 0x51 — PCF8563 RTC check (ticking BCD seconds)**

Run: `adb shell "/tmp/i2ctool dump 1 0x51 0x00 0x0f; sleep 2; /tmp/i2ctool dump 1 0x51 0x00 0x0f"`
Expected if PCF8563: 16 registers ACK; reg 0x02 low 7 bits are BCD seconds (0x00–0x59, only digits 0–9 per nibble) and **advance by ~2 between dumps**; regs 0x03–0x08 are plausible BCD minutes/hours/day/weekday/month/year; regs 0x09+ are alarm/CLKOUT/timer. Record both dumps verbatim and the verdict.

- [ ] **Step 2: 0x48 — distinguish temp sensor vs ADC by register layout**

Run: `adb shell "/tmp/i2ctool read 1 0x48 0x00 2; /tmp/i2ctool read 1 0x48 0x01 2; /tmp/i2ctool read 1 0x48 0x02 2; /tmp/i2ctool read 1 0x48 0x03 2"`
Decision table (record which row matched):
- LM75: reg0 ≈ `1a 00`–`2d 80` (26–45 °C, MSB=degrees), reg1 `00 ..`, reg2 `4b 00`, reg3 `50 00`.
- TMP102: reg0 plausible temp, reg1 ≈ `60 a0` (config default).
- ADS1115: reg1 ≈ `85 83` (config default), reg0 arbitrary ADC value.
- PCF8591 (no register semantics): all four reads return similar single-stream bytes; also `dump` rows look uniform. Repeat reads to check.
- None of the above: full `dump 1 0x48` and record for later identification.

- [ ] **Step 3: 0x62 — dump and match**

Run: `adb shell "/tmp/i2ctool dump 1 0x62 0x00 0xff"` (twice, 2 s apart).
Decision guide: SCD4x CO₂ sensors sit at fixed 0x62 but speak a 16-bit-command protocol — plain register reads typically NAK or return `ff`; a NAK-on-reg-read but ACK-on-scan pattern is itself evidence (record it). MCP4725 returns its DAC/EEPROM state on plain reads (repeating 5-byte pattern). If the Task 2 schematic named the part, verify consistency with what the dump shows.

- [ ] **Step 4: Write verdicts into the research doc**

For each address: identified part (or "unconfirmed — best-effort fingerprint") + the raw evidence + what a driver/toolkit user would need next (e.g. "PCF8563: time can be read/set via regs 0x02–0x08"). Commit:

```bash
git add docs/research/2026-07-02-i2c-device-identification.md
git commit -m "docs: I2C chip fingerprints — 0x48/0x51/0x62 verdicts"
```

---

### Task 4: LED hunt (INTERACTIVE — user at the board)

**Files:**
- Modify: `docs/research/2026-06-21-led-gpio-investigation.md` (append outcome)
- Modify: `src/ledblink.c:88-90` (`LED_CHIP`/`LED_LINE`/`LED_ACTIVE_LOW` defaults — only if a GPIO pin is confirmed)

**Interfaces:**
- Consumes: `bin/ledblink` (existing; sweep CLI `ledblink [chip] [line] [period_ms] [count]`).
- Produces: the LED verdict (UART-activity / GPIO chip+line / unresolved) — Task 5 copies it into CLAUDE.md.

Stop at the first confirmed phase. The user watches the white "LED" the whole time and calls flicker/blink/nothing.

- [ ] **Step 1: Phase 0a — board-TX burst (user watching)**

Run: `adb shell "i=0; while [ \$i -lt 200 ]; do cat /proc/cpuinfo > /dev/ttyS0 2>/dev/null; i=\$((i+1)); done; echo done"`
(Bursts ~10 s of data out the console UART TX.) Ask the user: did the white LED flicker during this? If **yes** → it's a TX-activity LED; skip to Step 4 with verdict "UART TX activity LED".

- [ ] **Step 2: Phase 0b — host-to-board RX burst (user watching)**

Only if 0a was negative. The user reported blinking during *uploads* (host→board = board RX). Run a serial upload while they watch: `./bin/uai push models/imagenet1000_labels.txt /tmp/junk_led_test` (slow octal-escape push = sustained RX traffic; ensure no other process holds the serial port first). Flicker ⇒ "UART RX activity LED"; go to Step 4. (Either UART verdict means the LED is hardwired to serial traffic, not a GPIO — still software-drivable by writing to the UART.)

- [ ] **Step 3: Phase 1 + 2 — pinctrl re-check, then GPIO sweep (user watching)**

Only if both UART tests were negative.

Phase 1 — derive candidate pins (read-only). Brute-scan every pin in banks PA/PC/PD/PE/PF/PG/PH for GPIO-output mux (`function` containing `gpio_out`), same method as the 2026-06-21 investigation:
```bash
adb shell "for b in A C D E F G H; do n=0; while [ \$n -lt 23 ]; do p=P\$b\$n; echo \$p > /sys/kernel/debug/sunxi_pinctrl/sunxi_pin 2>/dev/null && f=\$(cat /sys/kernel/debug/sunxi_pinctrl/function) && d=\$(cat /sys/kernel/debug/sunxi_pinctrl/data) && echo \"\$p \$f \$d\"; n=\$((n+1)); done; done" | grep -i 'gpio_out\|gpio out'
```
Candidates = the output-muxed pins minus the hard-exclusion list (PE16, PE17, PH4, PH5, PD21) minus anything whose function is a peripheral. Cross-check each against `/sys/kernel/debug/gpio` (a claimed line with a named owner is excluded).

Phase 2 — deploy and sweep (one line at a time, ~6 s each, auto-releases on exit):
```bash
make ledblink && adb push bin/ledblink /tmp/ledblink && adb shell chmod +x /tmp/ledblink
adb shell "/tmp/ledblink /dev/gpiochip1 <LINE> 250 12"   # per candidate; user calls it
```
The line number for bank pins is `bank_index*32 + pin` (A=0 … I=8) on gpiochip1. After each candidate ask the user: blinking / nothing / anything else odd (screen, camera, wifi)? Abort the sweep immediately if anything besides an LED reacts.

- [ ] **Step 4: Record the outcome**

Append a dated "2026-07-02 follow-up" section to `docs/research/2026-06-21-led-gpio-investigation.md` with the verdict and evidence:
- **GPIO found** → also edit `src/ledblink.c:88-90`: set `LED_CHIP`/`LED_LINE`/`LED_ACTIVE_LOW` to the confirmed values and delete the `/* HW-CONFIRM */` placeholder wording; rebuild (`make ledblink`) and re-verify the default invocation blinks: `adb shell "/tmp/ledblink"` after re-push.
- **UART-activity LED** → document which direction (TX/RX) triggers it and the "blink it by writing to the UART" recipe; `ledblink.c` defaults stay placeholders with a comment pointing at the verdict.
- **Unresolved** → document the swept list and the negative result.

- [ ] **Step 5: Commit**

```bash
git add docs/research/2026-06-21-led-gpio-investigation.md src/ledblink.c
git commit -m "docs: LED hunt verdict (+ ledblink defaults if pin confirmed)"
```

---

### Task 5: CLAUDE.md / README updates

**Files:**
- Modify: `CLAUDE.md` — capability table I²C/SPI row (split: I²C → ✅ done with `i2ctool.c`; SPI stays "headers ready, not yet written"), GPIO row (LED verdict), hardware inventory I²C row (replace "unidentified devices at 0x48, 0x51, 0x62" with the identified parts), and the "Board-side programs" section (add an `i2ctool.c` bullet with the I2C_RDWR/read-probe facts).
- Modify: `README.md` — only if it lists capabilities/tools (check first; mirror the CLAUDE.md changes if so).

**Interfaces:**
- Consumes: verdicts from Tasks 3 and 4.
- Produces: docs consistent with hardware truth — the publish-milestone prerequisite this pass exists for.

- [ ] **Step 1: Update CLAUDE.md**

Apply the four edits above, copying exact part numbers/verdicts from the research docs. Keep each edit in the established voice/format of the surrounding rows.

- [ ] **Step 2: Check and update README**

Run: `grep -n -i "i2c\|gpio\|capab" README.md` — update matching sections to mirror CLAUDE.md; skip if no capability list exists.

- [ ] **Step 3: Commit**

```bash
git add CLAUDE.md README.md
git commit -m "docs: I2C capability done + chip identities + LED verdict"
```
