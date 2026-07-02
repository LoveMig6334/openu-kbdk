# I²C device identification — KidBright µAI `/dev/i2c-1` (0x48, 0x51, 0x62)

Date: 2026-07-02
Method: read-only, on hardware over ADB (serial 20080411), using the new
`src/i2ctool.c` (raw `I2C_RDWR` combined transactions; read-probe scanning).
Board: KidBright µAI = carrier PCB + **Sipeed MAIX-II (M2Dock) V831 module** —
confirmed visually from the official leaflet's back-side photo (the module is a
separate castellated daughterboard) and consistent with the running device tree
being the generic M2Dock profile.

## Bus map (i2ctool scan, 2026-07-02)

```
bus 1: 0x3c (OV2685 camera, driver bound)  0x48  0x51  0x62   — 4 devices
bus 2: empty                                                   — 0 devices
```

Bus 2 (`twi@0x05002800`, status okay, no children) is most plausibly the
**external** I²C — the carrier exposes GROVE (4-pin) and KB-CHAIN (5-pin) I²C
ports for external sensors; nothing is attached, hence empty. Not yet traced
pin-to-pin.

## Device-tree evidence (live, `/proc/device-tree`)

- `soc@03000000/twi@0x05002400` (= `/dev/i2c-1`): status `okay`, **no child
  device nodes**.
- `soc@03000000/twi@0x05002800` (= `/dev/i2c-2`): status `okay`, no children.
- `twi@0x05002000`, `twi@0x05002c00`, `twi@0x07081400`: disabled.
- There is also an SoC-internal `rtc@07000000` node (the V831's own RTC block),
  separate from any I²C RTC chip.

Conclusion: the DT names nothing — the three chips are KidBright-carrier (or
module) parts the generic M2Dock BSP does not describe. Identification must come
from documentation + register fingerprints.

## Official documentation evidence

Sources:
- INEX leaflet "เอกสารแนะนำ KidBright µAI" (KBmAI_Leaflet240518):
  https://inex.co.th/store/manual/KBmAI_Leaflet240518-opt.pdf
- CNX Software (TH) board article:
  https://th.cnx-software.com/2024/05/23/kidbright-µai-inex-board-ai-education/
- Product pages: https://inex.co.th/home/product/kidbright-μai/ ,
  https://www.nectec.or.th/innovation/innovation-software/kidbright-ai.html

Facts from the leaflet's component table (ตารางที่ 1) + photos:
- **#6 ตัวตรวจจับความเร่ง (accelerometer)** — CNX article: "MSA301 หรือเทียบเท่า"
  (MSA301 *or equivalent*).
- **#19 วงจรฐานเวลานาฬิกาจริง (RTC)** + **#20 CR1220 battery socket** ("ใส่แบตเตอรี่
  CR1220 สำหรับจ่ายไฟฟ้าให้กับวงจรฐานเวลานาฬิกาจริง") — a battery-backed I²C RTC chip.
- **#16 GROVE (4-pin) + #17 KB-CHAIN (5-pin) I²C ports** — external bus.
- Front silkscreen shows an indicator-LED column labeled **`LED TX RX SCL SDA`**
  (five discrete LEDs next to the UART/I²C wiring) — relevant to the separate
  LED investigation: TX/RX (and SCL/SDA) are activity indicators; the one
  labeled plain "LED" is a candidate user LED.
- The vendor IDE ships **I2C and MQTT plugins** (leaflet §2.6) — the stock
  platform also drives these chips over this bus.
- No onboard temperature/light sensor is listed (those are external add-ons),
  so 0x48 is *not* explained by the official parts list.

## Candidates table (priors before fingerprinting)

| addr | candidate | why | expected fingerprint |
| --- | --- | --- | --- |
| 0x51 | **PCF8563 RTC** | 0x51 is its fixed address; board has an RTC + CR1220 | regs 0x00–0x0F ACK; reg 0x02 bits6:0 = BCD seconds, ticking between dumps; VL bit7 set if battery was ever low. First read already saw reg 0x02 = `0x90` (VL=1, sec=10 BCD) |
| 0x62 | **MSA311 accelerometer** | leaflet says "MSA301 or equivalent"; MSA301 sits at 0x26 (absent), its sibling MSA311 sits at fixed **0x62** | reg 0x01 (part ID) = `0x13`; XYZ axis regs 0x02–0x07 vary with board orientation |
| 0x48 | LM75/TMP102 temp, ADS1115 ADC, PCF8591 ADC, or something else | 0x48 is the classic temp/ADC address; NOT in the official parts list | LM75: reg2 `4b 00`, reg3 `50 00`; TMP102: reg1 `60 a0`; ADS1115: reg1 `85 83`; PCF8591: no register semantics |

## Fingerprint results (on hardware, 2026-07-02)

### 0x51 = **PCF8563-compatible RTC** — CONFIRMED

Two dumps of regs 0x00–0x0F, 2 s apart:

```
00: 08 00 b0 16 10 30 02 03 02 80 80 80 80 80 03 00
00: 08 00 b2 16 10 30 02 03 02 80 80 80 80 80 03 00
```

- Reg 0x02 = `b0` → `b2`: VL flag (bit 7) set + BCD seconds 30 → 32, **ticking
  at exactly 1 Hz**. Regs 0x03–0x08 are valid BCD min/hour/day/weekday/month/year.
- Regs 0x09–0x0D = `0x80` (alarm AE bits set = alarms disabled), 0x0E/0x0F =
  CLKOUT/timer — the exact PCF8563 register layout.
- VL=1 means the clock lost power at some point and holds a bogus date (year
  '02): the CR1220 slot is likely empty or the cell is flat, and nothing in this
  MaixPy-based rootfs sets the clock. Writing the time (regs 0x02–0x08) clears it.

### 0x62 = **MSA311 accelerometer** — CONFIRMED

- Reg 0x01 (part ID) = `0x13` — the MSA-family ID, at MSA311's fixed address
  0x62 (MSA301 would sit at 0x26, which is absent). Resolves the leaflet's
  "MSA301 or equivalent".
- XYZ data regs 0x02–0x07 = `a0 ef 60 10 50 10` — a stable gravity vector
  consistent with the board's resting orientation.
- The board's own `/root/app/msa311.py` is a driver for exactly this part.

### 0x48 = **unidentified MCU-like device** — NOT CONFIRMED (needs schematic/chip marking)

Evidence gathered (all responses, not identities):

- ACKs reliably on scan; plain (no-pointer) reads return `0x00`.
- Register-style reads return all `0x00` across 0x00–0xFF **except** a volatile
  window at 0x50–0x5F whose contents differ between back-to-back identical
  reads (`04 00 50 00 04 …`, then `… 1f 05 20 00 18 12`, then `01 … 0c …`) —
  live/response data, not a register map.
- Rules out by register signature: LM75 (no temp/Thyst/Tos), TMP102 (no
  `60 a0` config), ADS1115 (no `85 83` config), PCF8591 (not a repeating ADC
  stream), INA219 (no `39 9f` config), LM73 (no `01 90` ID at reg 0x04).
- INEX's **iKB-1** I/O co-processor uses this exact address (0x48) — the
  board carries the vendor driver `/root/app/iKB1.py` (`IKB_1_ADDR = 0x48`),
  *but* that driver targets `/dev/i2c-2` (the external KB-CHAIN bus), and
  speaking the iKB-1 command protocol to bus-1 0x48 (reset, ADC-read commands
  via the board's own `pylibi2c`) returned only zeros.
- Best hypothesis: a carrier-board MCU/co-processor with a command protocol
  (iKB-1-compatible or KidBright-specific — possibly serving the digital I/O
  ports or the S1/S2 buttons). **Next step: read the physical chip marking on
  the carrier PCB / obtain the carrier schematic.**

### Protocol caution learned (bake into future probing)

For command-protocol devices (`iaddr_bytes=0` style, like the iKB-1), a
"register dump" is **not read-only**: the register-pointer byte is interpreted
as a command. `i2ctool dump`'s row-pointer writes sent bytes 0x00–0xF0 to the
0x48 device (0x00 = iKB-1 reset, benign; no visible side effects observed).
Prefer plain reads / documented ID commands when probing unknown chips that
may be MCUs.

### Rootfs note

This board runs what is essentially the stock **Sipeed MaixPy3 (M2Dock) image**
(`/home/startup.py` is the MaixPy QR splash) — not a KidBright-specific OS
image. The KidBright layer on this unit lives in `/root/app/` (iKB1, MSA311,
**paho-mqtt + NETPIE client** — relevant to future MQTT work) and the generic
M2Dock DT explains why no carrier chip is declared in the device tree.
