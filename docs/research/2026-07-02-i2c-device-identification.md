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

## Fingerprint results

(Filled in by the fingerprinting session — see next section.)
