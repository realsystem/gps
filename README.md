# DIY Portable RTK Rover: Quectel LC29H(DA) + ESP8266 / ESP32 + Pixel 6

Two builds that bridge a dual-band (L1/L5) LC29H(DA) GNSS module to an Android phone running **SW Maps** or **GNSS Master**.

| Folder | Transport | Phone connects with |
|---|---|---|
| `option1_esp8266/` | Wi-Fi TCP bridge (UART0 swapped to GPIO13/15) | TCP client to `192.168.4.1:9000` (GNSS Master; SW Maps only if your version offers a TCP/Wi-Fi input) |
| `option2_esp32/` | Bluetooth Classic SPP (optional Wi-Fi TCP fallback via boot jumper) | Pair in Android settings, then Bluetooth / Generic NMEA in SW Maps or GNSS Master |

> **Status / honesty notes**
> - The firmware was written carefully against the Arduino-ESP8266 and Arduino-ESP32 APIs but has **not been compiled or run on hardware** by the author (the build sandbox could not reach the PlatformIO registry). Run `pio run` first; small API fixes between core versions are possible.
> - Quectel command numbers and defaults below are from memory of the LC29H protocol spec. **Verify against the "LC29H Series GNSS Protocol Specification" for your firmware version** before relying on them. Items to verify are marked ⚠.
> - Realistic accuracy: standalone L1/L5 is typically **0.5-1.5 m (2-5 ft)** in open sky; 1-2 ft is a best case. With a good RTCM3 stream and a fixed solution (GGA quality 4), expect **~1-3 cm (about 0.4-1.2 in)**, baseline under ~20 km.

---------------------------------------------------------------------

## 1. System overview

```
 [L1/L5 active antenna on ground plane]
            | SMA / u.FL
      [LC29H(DA) module] --UART (NMEA out, RTCM3 in, 3.3 V)-- [ESP8266 or ESP32]
                                                                   |  Wi-Fi TCP  or  Bluetooth SPP
                                                             [Pixel 6: SW Maps / GNSS Master]
                                                                   |  cellular data
                                                             [NTRIP caster / state CORS]
```
The phone's NTRIP client downloads RTCM3 over cellular and writes it back over the same link; the ESP forwards it byte-for-byte to the LC29H.

---------------------------------------------------------------------

## 2. Bill of materials (approximate USD, verify current prices)

| Item | Example / spec | ~Cost |
|---|---|---|
| LC29H(DA) board | Breakout/HAT with SMA or u.FL, 3.3 V UART, exposed TXD/RXD/VCC/GND (Waveshare LC29H(DA) HAT, Quectel EVB, or similar) | $35-60 |
| **Option 1** MCU | Wemos D1 mini / NodeMCU (ESP8266) | $4-8 |
| **Option 2** MCU | ESP32 DevKit (ESP32-WROOM-32, 30/38 pin). Not S3/C3 (no Classic BT). Not WROVER (uses GPIO16/17 for PSRAM) | $6-12 |
| Antenna | Active **multiband L1/L5-capable** (e.g. u-blox ANN-MB5, or a survey-grade L1/L2/L5 antenna). 3.3-5 V bias, SMA/TNC | $40-100 |
| Ground plane | 6-8 in (150-200 mm) aluminium or steel disc; magnet-mount antenna sits in the centre | $8-15 |
| RF cables | u.FL/IPEX-to-SMA pigtail (module side), SMA extension 1-3 m if needed. Keep short | $5-12 |
| Power bank | 10,000 mAh with a **low-current / always-on mode** (or use the keep-alive circuit) | $20-30 |
| Enclosure | IP65 ABS box ~100x68x50 mm + cable glands | $8-12 |
| Misc. | Perfboard, header pins, 3 LEDs + 330 ohm, 470 uF + 100 uF caps, 100 nF caps, optional logic-level N-MOSFET (2N7002/IRLML2502) + 33 ohm 0.5 W + 100 k, USB cable | $8-12 |
| Pole + phone mount | 2 m survey/carbon pole (5/8"-11 antenna thread), bipod optional, phone clamp | $40-120 |
| **Total** | | **~$150-300** |

Antenna and RF notes:
- The LC29H must see an **active** antenna powered either from the module's antenna-bias pin (check your breakout; many provide 3.3 V on the SMA centre pin) or an external bias-T. Don't connect an active antenna to a board with no bias unless you add a bias-T.
- Antenna as high and clear as possible, on the ground plane, away from the phone and ESP antenna (>= 20 cm if possible). Don't put the Wi-Fi/BT module right next to the GNSS cable.
- Pole: antenna on top, enclosure + power bank at chest height, phone clamped at eye level. Measure the antenna phase-centre-to-ground height and enter it as pole height in the app.

### Power bank auto-shutoff
Banks switch off below roughly 50-100 mA. ESP32 + LC29H + antenna draws ~150-250 mA, so it usually survives, but the ESP8266 build and quiet moments may not. Fixes, best first:
1. Bank with an "always-on / low-current" mode.
2. Firmware keep-alive pulse (both firmwares support it: set `KEEPALIVE_PIN`): GPIO to a logic-level N-MOSFET gate (100 k pull-down), drain to a 33 ohm 0.5 W resistor to +5 V, source to GND. That draws ~150 mA for 600 ms every 8 s (~7 mA average). If your bank still shuts off, lengthen the on-time or shorten the period.
3. Constant dummy load (47 ohm 2 W = ~100 mA) works but wastes battery.

---------------------------------------------------------------------

## 3. LC29H(DA) configuration

Connect to the module with a USB-UART adapter (3.3 V) or the ESP32 firmware's USB console (`$...` lines get checksum and CRLF appended automatically). Default ⚠: **460800 8N1**.

All commands need `*CS\r\n`. Precomputed:

| Purpose | Command |
|---|---|
| Firmware version / sanity check | `$PQTMVERNO*58` |
| Fix interval 1 Hz | `$PAIR050,1000*12` |
| Fix interval 5 Hz | `$PAIR050,200*21` |
| Fix interval 10 Hz ⚠ (RTK may be limited to a lower rate on some firmware) | `$PAIR050,100*22` |
| Enable GGA every fix | `$PAIR062,0,1*3F` |
| Enable GSA | `$PAIR062,2,1*3D` |
| Enable GSV (every fix) | `$PAIR062,3,1*3C` |
| GSV every 5th fix (saves bandwidth at 5 Hz) | `$PAIR062,3,5*38` |
| Enable RMC | `$PAIR062,4,1*3B` |
| Enable VTG | `$PAIR062,5,1*3A` |
| Try enabling GST (accuracy; see 6.1) ⚠ | `$PAIR062,8,1*37` |
| Constellations GPS+GLO+GAL+BDS, QZSS/NavIC off | `$PAIR066,1,1,1,1,0,0*3A` |
| Set UART baud 460800 / 115200 (apply with save + restart) | `$PAIR864,0,0,460800*16` / `$PAIR864,0,0,115200*1B` |
| **Save settings to flash** | `$PQTMSAVEPAR*5A` |
| Restore defaults | `$PQTMRESTOREPAR*13` |
| Hot start (restart) | `$PAIR004*3E` |
| Read receiver mode ⚠ | `$PQTMCFGRCVRMODE,R*32` |

Suggested sequence: `$PQTMVERNO*58`, then fix rate, GGA/RMC/GSA/GSV enables, constellations, `$PQTMSAVEPAR*5A`, `$PAIR004*3E`.
The `$PAIR062,<type>,<n>` type numbers (0 GGA, 1 GLL, 2 GSA, 3 GSV, 4 RMC, 5 VTG, 8 GST) ⚠ should be confirmed in the spec. Each module acknowledges a PAIR command with `$PAIR001,<cmd>,0` (0 = success).

**Bandwidth:** multi-constellation dual-band GSV is big (~1.5-2 KB per epoch). At 115200 baud (~11.5 KB/s) that's fine at 1 Hz, but at 5 Hz drop GSV to every 5th fix or move to 460800. Both firmwares work at 460800 (ESP8266 hardware UART, ESP32 UART2).

**Verifying RTCM3 input:** once the app is streaming corrections, GGA field 6 (fix quality) should move **1 -> 2 (DGPS) -> 5 (float) -> 4 (RTK fixed)** within seconds to a couple of minutes under open sky. The ESP32 firmware prints this every 5 s (`GGAq=`). If it stays at 1, the module is not accepting your RTCM (check mountpoint, wiring of RXD, and that bytes-to-GNSS is increasing).

**Corrections compatibility ⚠:** the LC29H(DA) is an L1/L5 receiver. Pick an NTRIP mountpoint that provides RTCM3 **MSM4/MSM7** for GPS+GLONASS+Galileo+BeiDou (not just legacy 1004/1012), nearest/VRS within ~20 km. Mountpoints whose base doesn't track L5/E5a/B2a may give only float or slower fixes. Free options: your state CORS network (most need free registration) or RTK2go community bases (free, port 2101).

---------------------------------------------------------------------

## 4. Option 1: ESP8266 (Wi-Fi TCP)

### 4.1 Wiring (Wemos D1 mini / NodeMCU)

| LC29H board | ESP8266 | Note |
|---|---|---|
| TXD | **GPIO13 (D7)** | UART0 RX after `Serial.swap()` |
| RXD | **GPIO15 (D8)** | UART0 TX after swap |
| VCC | 3V3 | Or the board's own 5 V input if it has a regulator; check the breakout |
| GND | GND | Common ground |
| Antenna | SMA / u.FL | via u.FL-to-SMA pigtail |

Power: power bank -> micro-USB on the D1 mini. Add 470 uF across 3V3/GND at the ESP and 100 uF + 100 nF at the GNSS board. ESP8266 TX bursts reach ~300 mA and can dip the rail; a noisy GNSS supply hurts sensitivity, so prefer the GNSS board's own regulator from 5 V if available, or add a ferrite bead + 10 uF.

Optional keep-alive: GPIO5 (D1) -> MOSFET gate (see section 2).

### 4.2 ESP8266 gotchas
- **GPIO15** must be **LOW at boot**. D1 mini/NodeMCU have a 10 k pull-down; the LC29H RXD must not pull it up hard (use >= 47 k pull-up or none; a 1 k series resistor is harmless).
- **GPIO0** low = flash mode; **GPIO2** must be high at boot (it drives the on-board LED, fine; don't pull it low). GPIO16 can't do PWM/I2C and is the deep-sleep wake pin. GPIO6-11 are flash, don't use.
- UART0 prints boot ROM text at **74880 baud** on GPIO1; that's why the bridge uses the swapped pins so garbage never reaches the GNSS and USB flashing never conflicts with it.
- **SoftwareSerial** is not suitable: unreliable above ~57600-115200 once Wi-Fi is active and cannot do 460800. Hardware UART at 460800 is OK on the ESP8266; 115200 is the safe fallback.
- After the swap, USB serial isn't usable for logs; use `Serial1` (TX only, GPIO2) with a USB-UART adapter if you need debug output.
- **Phone hotspot mode (`WIFI_MODE_AP 0`)**: the ESP8266 is **2.4 GHz only**. On the Pixel 6 turn on Settings -> Network -> Hotspot -> **Extend compatibility** (2.4 GHz). You must read the ESP's IP from the phone's connected-devices list (mDNS names don't resolve in these apps). Default AP mode has the fixed IP 192.168.4.1 and is recommended.

### 4.3 Firmware
`option1_esp8266/` (PlatformIO). Key behavior:
- Hardware UART0 swapped, 2 KB RX buffer, configurable baud (default 460800).
- Single TCP server on port 9000; the newest client replaces the old one.
- GNSS->TCP goes through a 4 KB ring (drops oldest when congested) and only writes what `availableForWrite()` allows, so the loop never blocks. TCP->GNSS reads only as much as the UART TX FIFO can take. Nagle disabled, Wi-Fi sleep off.
- LED: slow blink waiting, solid connected, flicker on traffic.

Build: `cd option1_esp8266 && pio run -t upload`. Edit the `USER CONFIG` block (SSID/password, baud, mode) first.

### 4.4 Phone setup (AP mode)
1. Pixel 6 -> Wi-Fi -> join **RTK-ROVER**. Tell Android to **stay connected** when it warns there's no internet. Keep mobile data on (NTRIP uses cellular). If Android drops the Wi-Fi, in Developer options leave "Mobile data always active" on.
2. GNSS Master: Settings -> connection type **TCP/IP (client)**, host `192.168.4.1`, port `9000`. In SW Maps, only use this if your version offers a TCP/Wi-Fi receiver input; otherwise choose the ESP32 build.
3. Configure NTRIP (section 6).

---------------------------------------------------------------------

## 5. Option 2: ESP32-WROOM-32 (Bluetooth Classic SPP)

### 5.1 Wiring

| LC29H board | ESP32 DevKit | Note |
|---|---|---|
| TXD | **GPIO16 (RX2)** | UART2 RX |
| RXD | **GPIO17 (TX2)** | UART2 TX |
| VCC | 3V3 | check breakout input range ⚠ |
| GND | GND | |
| Antenna | SMA | active, ground plane |

| Peripheral | Pin |
|---|---|
| BT-connected LED (blue) + 330 ohm to GND | GPIO25 |
| NMEA-flowing LED (green) + 330 ohm | GPIO26 |
| RTCM-receiving LED (yellow) + 330 ohm | GPIO27 |
| Keep-alive MOSFET gate (+100 k to GND) | GPIO33 |
| Wi-Fi mode jumper to GND at boot | GPIO4 |

Avoid: GPIO0, 2, 5, 12 (flash voltage strap), 15 (strapping); GPIO6-11 (flash); GPIO34-39 (input only). On **WROVER** modules GPIO16/17 are used by PSRAM, so use a WROOM-32.

Power: power bank -> micro-USB/USB-C. Budget at 5 V: ESP32 with BT ~100-150 mA (peaks ~250 mA), LC29H ~35-50 mA, active antenna ~10-20 mA, LEDs ~15 mA -> about 200-250 mA. Add 470 uF at the ESP32 3V3 pin to prevent brown-outs. The firmware lowers the CPU to 80 MHz to save power.

### 5.2 Firmware
`option2_esp32/` (PlatformIO, `huge_app.csv` partition required for the BT stack).
- `Serial2` at GPIO16/17, 8 KB RX buffer. **Baud:** preferred 115200, with **autobaud** at boot (tries preferred, 460800, 115200, 230400, 921600, accepts when 2 valid NMEA checksums are seen). Set `GNSS_BAUD_PREF` to 460800 for >2 Hz.
- `BluetoothSerial` SPP named **RTK-Rover**; Wi-Fi radio is never started in BT mode.
- GNSS->phone via an 8 KB ring that drops the oldest bytes if the phone stalls; BT writes are chunked at 512 B and only the bytes the stack accepted are removed (nothing blocks). Phone->GNSS in 128 B chunks.
- LEDs as in the table above; keep-alive pulse; USB console (`$PAIR...` with auto-checksum, `!baud N`, `!autobaud`); 5-second status line including GGA fix quality.
- **Wi-Fi fallback:** boot with GPIO4 tied to GND to run AP `RTK-ROVER` + TCP :9000 *instead of* Bluetooth. Running both radios together degrades SPP, so they're mutually exclusive by design.

Build: `cd option2_esp32 && pio run -t upload`.

### 5.3 Pairing
Android Settings -> Connected devices -> Pair new device -> **RTK-Rover** (no PIN with the default SSP, confirm the prompt).

---------------------------------------------------------------------

## 6. Pixel 6 app setup

### 6.1 SW Maps
1. Pair the ESP32 (above).
2. SW Maps -> Connect / Bluetooth GNSS -> choose **RTK-Rover**; for the instrument/receiver type pick **Generic NMEA** (or "Other" if listed). Menu names move between versions.
3. NTRIP: in the instrument/connection settings open **NTRIP client**; enter caster host, port (2101 typical), username/password, then fetch the sourcetable and choose a nearby **MSM** mountpoint (VRS if available). SW Maps sends the receiver's GGA to the caster and writes the RTCM3 back over Bluetooth; **GGA output must be enabled** on the LC29H.
4. Watch the status for fix type: Fixed/Float/DGPS. Set pole height to your measured value.
5. **GST / RMS limitation ⚠:** SW Maps shows horizontal/vertical RMS from the NMEA `GST` sentence. The LC29H often does not provide it (try `$PAIR062,8,1*37` and look for `$GNGST`). If it isn't output, SW Maps can't show real accuracy numbers (it may show blank or odd values), and accuracy-based "stop-and-go" filters won't work. Workarounds: use **fix type = Fixed** and HDOP/satellite count as your quality gate, average positions over time, and don't rely on the displayed RMS. (A possible future improvement is parsing `$PQTMEPE` on the ESP and synthesizing GST.)

### 6.2 GNSS Master (mock location)
1. Pixel 6: Settings -> About phone -> tap **Build number** 7 times -> Developer options -> **Select mock location app** -> **GNSS Master**.
2. GNSS Master -> Settings -> Connection: **Bluetooth** (Option 2) or **TCP client 192.168.4.1:9000** (Option 1), pick the device.
3. Enable **Mock location** in the app, and the NTRIP client with your caster details.
4. Other apps (Google Maps, QField, etc.) now see the external receiver as the phone location. Turn off "Improve location accuracy" interference if the position jumps back.

---------------------------------------------------------------------

## 7. Comparison

| | ESP8266 (Wi-Fi TCP) | ESP32-WROOM-32 (BT Classic SPP) |
|---|---|---|
| Rover battery (est., 10 Ah bank, ~30 Wh usable) | ~0.8-1.0 W -> ~30-35 h | ~1.0-1.3 W -> ~25-30 h (80 MHz CPU helps) |
| Phone battery | Higher: Wi-Fi link held up all day (worse if the phone is the hotspot) | Lower: BT link is cheap |
| Pixel 6 + cellular NTRIP | Phone Wi-Fi is occupied by a no-internet network; Android must keep it alive while NTRIP uses cellular, a known annoyance that sometimes needs "stay connected" | No conflict; Wi-Fi stays free, cellular carries NTRIP |
| Setup in apps | TCP client, fixed IP in AP mode; **SW Maps TCP support varies, GNSS Master works** | Native pairing and native SW Maps support |
| Range / interference | Wi-Fi 2.4 GHz, ~30 m, more tolerant of distance | BT ~10 m, can be flaky if body shadows the phone |
| Reconnect reliability | OK but depends on Android's network switching | Generally better; auto-reconnect from app |
| Debug / config | None over USB once swapped | USB console with auto-checksum, baud scan, status |
| Cost / complexity | Cheapest | Slightly pricier, more features |

Battery numbers are rough estimates from typical module currents; measure your own build. **Recommendation:** build **Option 2** for field work, since it's the better match for SW Maps and the Pixel's cellular NTRIP. Use Option 1 if you want Wi-Fi/GNSS Master and a bit more range.

---------------------------------------------------------------------

## 8. Field checklist / troubleshooting
- No NMEA on phone: check TX/RX not swapped, baud (ESP32 console shows autobaud result), common ground.
- NMEA OK but never RTK: `toGNSS` not increasing (NTRIP not connected, bad credentials, no GGA being sent), or the mountpoint isn't MSM / is too far away. Check cellular signal.
- Fix drops under trees: nothing to fix in electronics; L5 helps but canopy is canopy.
- Position noise at start: wait for 10+ satellites and fixed status; cold start can take a minute.
- Random BT disconnects (ESP32): improve the 3V3 supply (470 uF), keep the phone in line of sight, don't enable Wi-Fi mode.
- Bank turns off: enable the keep-alive pin.
- Always re-verify `$PAIR`/`$PQTM` commands against your module's firmware spec.
