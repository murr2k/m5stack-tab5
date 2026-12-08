# m5stack-tab5: Claude Code Configuration

## What this is

Exploration and firmware for the M5Stack Tab5 (SKU C145; K145 = kit with
NP-F550 battery). ESP32-P4 HMI tablet: 5" 1280x720 MIPI-DSI touch panel,
2 MP MIPI-CSI camera, ESP32-C6 Wi-Fi 6 co-processor over SDIO. Firmware is in
`firmware/`; `README.md` covers features, build and tailnet setup. This file
holds the hardware reference, invariants and working notes.

Product page: https://docs.m5stack.com/en/core/Tab5
Schematic: https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/1132/Tab5_Schematics_PDF.pdf

Facts below come from the product page (fetched 2026-12-05). The page is
inconsistent in places (Thread/Zigbee, PI4IO pin positions); confirm against
the schematic before wiring or driving a pin. The unit has 2 external antenna
ports but no external antenna: always select the internal antenna.

Factory demo (M5Tab5-UserDemo) is a hardware-test launcher. Its only Wi-Fi
function is an open soft-AP `M5Tab5-UserDemo-WiFi` serving a static page at
http://192.168.4.1; it has no station mode. On this unit the image is project
`m5stack_tab5` V0.4-dirty, built 2026-09-15 with IDF v5.5.3-dirty (so not
reproducible from public source). Partitions: nvs 0x9000 24K, phy_init
0xf000 4K, factory app 0x10000 10M, human_face_det spiffs 0xa10000 400K,
storage spiffs 0xa74000 2M. A full 16 MB backup of the factory flash is in
`firmware-backup/` (gitignored; SHA-256 in project memory); restore with
`esptool write_flash 0 <file>`. Never commit it.

## Repo / publishing

Public repo: https://github.com/murr2k/m5stack-tab5 (MIT, published
2026-12-05). **This CLAUDE.md is public.** Personal specifics (unit MAC and
eFuse state, home network and gateway, tailnet IP and key expiry, backup hash)
live in the project memory store, which claude-env backs up privately; keep
them out of this file and `README.md`. Before every push, scan the outgoing
commits for the `secrets.h` values (count-only greps, never print them) and
for those specifics. Commit author is the GitHub-only address.

## Run / build / test

Toolchain: ESP-IDF v6.1.1, tools in `C:\esp6`; `env6.ps1` at the repo root
activates it (clean shell: `pwsh -NoProfile`). v6.1.1 is the floor for all new
code (user decision 2026-12-08; see the invariant). v0.1.0 is the last IDF
5.5.3 build, kept as a tag; its tools (`C:\esp\v5.5.3`, `C:\Espressif`) are
untouched. Firmware is hand-written ESP-IDF + BSP `espressif/m5stack_tab5` +
LVGL 9 in `firmware/` (decided 2026-12-05; LCD Wizard not used).

```powershell
. .\env6.ps1
cd firmware
copy main\secrets.h.example main\secrets.h   # first time; fill in, gitignored
idf.py build                                 # first full build ~10+ min
idf.py -p COM3 flash monitor
```

Maze generator host test (Git Bash, MinGW gcc 16 on this machine), from
`firmware/test_host`: `gcc -std=c11 -O2 -Wall -Wextra -Werror -I../main
test_maze.c ../main/maze.c -o test_maze && ./test_maze` (5000 mazes, expect
0 failures).

`main/secrets.h` (optional) holds `LAN_PROBE_SSID` (guest network name, no
password) and the LAN probe targets. Its `TS_AUTH_KEY` is no longer used
(2026-12-07): every value in it is readable in the image, and images now
travel on SD cards. The auth key goes over the USB console instead
(`tools/tailnet_key.py`, `tailnet_key_console_start`), never on the card
(user decision 2026-12-07). The user types or pastes it themselves: never ask
for it or handle it. `idf.py -DTAB5_SECRETS=OFF build` leaves secrets.h out
(cached; pass ON to restore) for images that go on a card. No Wi-Fi credentials are compiled in
(removed 2026-12-05); networks are added on screen. Never read it into a conversation
or commit it; check its shape with count-only greps. Globs such as `*.h` or a
recursive grep in `main/` match it too: exclude it explicitly
(`--exclude=secrets.h`, or list files with `git ls-files`).

Wi-Fi picker (`ui_wifi.c`, verified on the device 2026-12-05): tap the Wi-Fi
tile; scan list, password entry on the LVGL keyboard, switch with 20 s
fallback, forget. Saved networks: NVS namespace `wifi_nets`, max 8, most
recent first. Touch needs no extra mapping: LVGL rotates pointer input with
`LV_DISPLAY_ROTATION_90` (a tap at 1004,161 hit the Wi-Fi tile).

Maze game (`game_maze.c`, `maze.c`, `imu.c`; working on the device
2026-12-05): second tile of an LVGL tileview, swipe left. Maze is redrawn
into a 1280x636 RGB565 canvas (about 1.6 MB PSRAM) once per game; the ball is
a separate object, so frames only redraw around it. Display refresh and the
maze timer run at 16 ms. IMU: Espressif `bmi270` driver (pulled in by the
BSP, Apache-2.0, carries Bosch's config blob), read at 100 Hz by its own task
only while the maze shows.

Display pipeline (`disp_pipe.c`; async version verified 2026-12-06): LVGL
renders in partial mode into two 1280x24 RGB565 strip buffers (internal RAM,
PSRAM if under 100 KB would be left). Each strip goes to the PPA SRM unit
(90 degree rotation, always non-blocking, completion callback) straight into
one of three DPI frame buffers (`CONFIG_BSP_LCD_DPI_BUFFER_NUMS=3`) while
LVGL draws the next. The last strip ends the frame, which is flipped without
a copy (`draw_bitmap` with a pointer into the buffer). A buffer is reused two
vsyncs after it was last shown; areas it missed are repaired with PPA
angle-0 copies first. Measured: full frame about 50 ms, tile swipe about
18 frames/s; small-update p95 about 45 ms, mostly that repair (the
esp_lvgl_adapter variant gets 15 ms there). `CONFIG_APP_PERF_TRACE` logs
per-second UI stats; `CONFIG_APP_BENCH` runs a scripted benchmark 20 s after
boot (two passes, `BENCH` log lines). Both default off.

Device name (`devname.c`, `ui_devname.c`): default `CONFIG_APP_DEVICE_NAME`
= `M5STACK-TAB5`, saved in NVS namespace `device`; used as the DHCP hostname
(`esp_netif_set_hostname` before DHCP starts; lwIP's default was `espressif`)
and the MicroLink device name. Edited by tapping the header; saving
restarts, since both consumers read it once at boot.

SD card (`sdcard.c`, `powerlog.c`): SDMMC slot 0, 4-bit, on-chip LDO 4. The
C6 link is slot 1 of the same controller; IDF 6.1 hands the controller
esp_hosted created back to the BSP mount, so mounting resets nothing (Wi-Fi
joined normally after it, 2026-12-06). No card-detect pin: mounted at boot
and by the firmware picker's Rescan, whose CMD13 probe notices a swapped
card. FAT32 only (FatFs exFAT is off). File users hold `sdcard_lock()`. The
battery log appends `time,uptime_s,volts,milliamps,chg_stat` every 10 s to
`/sdcard/power/YYYY-MM-DD.csv`, opening and closing the file per row.

Firmware picker (`fwupdate.c`, `ui_firmware.c`): tap the System tile.
Lists `.bin` app images in the card's root and `/firmware`, checked for chip,
chip revision, size and project name (`tab5_tailnet` only), writes the chosen
one to the slot not running (A = ota_0 at 0x20000, B = ota_1 at 0x720000,
7 MB each) and restarts into it; it can also restart into the other slot as
it is. Bootloader rollback is on: a new image is on trial until it confirms
itself 30 s after its screen is up (`fw_confirm_later`). One that crashes
first, or cannot confirm (anything built before the picker, such as v0.1.0),
runs until the next reset; then the last confirmed image boots (verified
2026-12-07: v0.1.0 installed from the card, one reset, slot A back and slot B
"rolled back"). Images carry a marker (`fw_desc_t`, IDF's
`.rodata_custom_desc`, file offset 288) saying they have the picker; files and
slots without it are tagged "No picker", and their confirm screen says first,
in amber, how to come back (restart). Images built before 2026-12-08 have no
marker, so a picker build from that window also shows as "No picker". Over USB use
`idf.py flash`, not `app-flash`: app-flash writes slot A only, so after a
picker install the bootloader would go on booting slot B. `flash` rewrites
otadata too, which selects slot A.

USB console (`console.c`): the firmware reads command lines on the
USB-Serial-JTAG console (COM3) while it runs. `tools/sdcard.py COM3
put|ls|rm` moves files to and from the card without a card reader (`.bin` goes
to `firmware/` by default), and `tools/tailnet_key.py` sends the auth key.
Both open the port with DTR/RTS low (no reset), so close `idf.py monitor`
first. Replies are `@sd ...` lines among the log lines. sd-put sends 4 KB
chunks, each acknowledged, checks the whole file's CRC-32 on the device, and
renames `<name>.part` only when it matches. Measured 2026-12-07: about
580 KB/s (a 2.4 MB image in 4 s); bad checksum, bad path and a stalled host
(5 s) all leave no file and the console answering. The write buffer is 64 KB
of PSRAM: the P4's SDMMC DMAs from PSRAM, and a 16 KB internal block was
once unavailable (internal RAM at runtime: about 96 KB free, largest block
31 KB, steady over repeated transfers). The picker's install buffer falls
back from 16 to 8 to 4 KB internal for the same reason.

Tailnet (MicroLink 2.3.0, `tailnet.c`): joins under the device name
(Tailscale lowercases it; the node was named `tab5` before 2026-12-05), tag `tag:tab5`
(address and home DERP region in project memory). Key: reusable, not ephemeral,
pre-approved, tagged, 90-day expiry (MicroLink sends it on every
registration). Policy: `tagOwners` gives `tag:tab5` to `autogroup:admin`; one
rule `autogroup:member -> tag:tab5` (all ports); tagged devices may start
nothing. UDP echo on port 9000; test from the laptop with
`tailscale ping <tab5-ip>` or a UDP send to :9000. Path is DERP, not
direct (guest isolation, no hairpin); verified 2026-12-05: 30/30 echoes,
median RTT 32 ms, 1400-byte datagrams intact. MicroLink logs at INFO include
the tailnet's user/domain name in the MapResponse dump.

Network: the Tab5 joins the **2.4 GHz guest SSID** (client isolation), never
the primary SSID, while the C6 runs unverified factory firmware. The firmware
runs a LAN isolation self-test after connecting (`lan_probe.c`). Gateway
settings are read-only for us; gateway model and subnets are in project
memory. Verified 2026-12-05: both probes blocked, NTP sync and
RTC write OK, C6 reports ESP-Hosted slave 1.4.1. After a warm reset the first
one or two joins fail (reason 208 then 205, about 10 s) while the AP's PMF
SA query for the old association times out; expected, not a bug.

Flashing: USB-C (native USB-Serial-JTAG, enumerates as COM3,
`VID_303A&PID_1001`). Download mode: hold power button until the green LED
blinks, release. After flashing from that mode, power-cycle once (double-click
off, wait 5 s, single click on): U28 keeps the boot strap low until then, so an
RTS reset lands back in ROM. Green LED off with the status screen up is our
firmware running normally. esptool: `C:\esp6\tools\python\v6.1.1\venv\Scripts\esptool.exe`
(5.7.0); IDF shell: `env6.ps1`. The serial tools in `tools/` also run on v0.1.0's
Python (`C:\Espressif\tools\python\v5.5.3\venv`), which has pyserial.

Unit: ESP32-P4 rev v1.3, 16 MB flash (MAC and security/eFuse state in
project memory).

## Hardware map

**SoC:** ESP32-P4NRW32, 2x RISC-V HP @ 360 MHz + LP core @ 40 MHz, 16 MB
flash, 32 MB octal PSRAM.

**Internal I2C (SDA G31, SCL G32)**, shared by everything below and exposed on
M5-Bus pins 17/18:

| Addr | Device |
|---|---|
| 0x10 | ES8388 codec (DAC to NS4150B 1 W amp, 3.5 mm jack) |
| 0x14 | GT911 touch (ILI9881C panel variant only) |
| 0x32 | RX8130CE RTC (supercap backed) |
| 0x40 | ES7210 mic ADC / AEC (dual mic) |
| 0x41 | INA226 power monitor |
| 0x43 | PI4IOE5V6408 #1 (BSP `bsp_io_expander_init`): P0 antenna select (1 = external MMCX), P1 SPK_EN, P2 EXT5V_EN, P4 LCD_RST, P5 TP_RST, P6 CAM_RST, P7 HP_DET |
| 0x44 | PI4IOE5V6408 #2 (BSP `bsp_io_expander1_init`, schematic U7): P0 WLAN_PWR_EN (C6 load switch), P1/P2 NC, P3 USB5V_EN, P4 PWROFF_PULSE, P5 nCHG_QC_EN, P6 CHG_STAT (IP2326 LED pin via 5.1k), P7 CHG_EN; nINT not connected |
| 0x55 | ST7123 / ST7121 integrated touch (newer panel variants) |
| 0x68 | BMI270 IMU |
| (SCCB) | SC2356 camera, MCLK G36 |

**Display:** three panel variants by build date: ILI9881C+GT911 (2025-05),
ST7123 (2025-10), ST7121 (2026-04). **This unit: ST7121** (BSP "board
version 3", ST712x touch at 0x55, touch FW 1; the BSP auto-detects). Panel is
720x1280 portrait; the status screen rotates to 1280x720 with
`LV_DISPLAY_ROTATION_90` (as the factory did). Backlight G22, TP_INT G23.

**I2S (codec + ADC):** MCLK G30, SCLK G27, LRCK G29, DSDIN G26 (to ES8388),
ASDOUT G28 (from ES7210).

**ESP32-C6 (SDIO2):** D0 G11, D1 G10, D2 G9, D3 G8, CMD G13, CLK G12,
RESET G15, IO2 G14. Power gated by WLAN_PWR_EN on PI4IO #2.

**microSD:** SDIO D0-D3 G39-G42, CLK G43, CMD G44 (SPI: MISO G39, CS G42,
SCK G43, MOSI G44).

**RS485 (SIT3088, HC1.25-6P):** RX G21, TX G20, DIR G34; switchable 120 ohm
termination.

**PORT.A (HY2.0-4P):** G53 (yellow), G54 (white), 5 V switched by EXT5V_EN.

**M5-Bus (rear 30-pin):** 2 G16, 4 G17, 7 G18 (MOSI), 8 G45, 9 G19 (MISO),
10 G52, 11 G5 (SCK), 13 G38 (RXD0), 14 G37 (TXD0), 15 G7, 16 G6,
17 G31, 18 G32, 19 G3, 20 G4, 21 G2, 22 G48, 23 G47, 24 G35, 26 G51;
1/3/5 GND, 6 EN, 12 3V3, 28 5V, 25/27/29 HVIN, 30 BAT.

**Power (schematic p5):** NP-F550 7.4 V 2S pack (kit only), 6.0 V cutoff.
Pack -> Q5 reverse-polarity FET -> R39 5 mOhm shunt (INA226 0x41) ->
SYS_BAT_2S -> SY8113 buck (EN = MPWR_EN) -> SYS_5VBUS. USB-C VBUS feeds
SYS_5VBUS through the U34 ideal diode, so on USB the pack carries no load.
MPWR_EN also enables U23 (LPW5209, SYS_5VBUS -> SYS_INT5V), which feeds the
SoC's 3.3 V buck (U4 SY8089) and the EXT/USB 5 V switches, so power-off cuts
the SoC on USB too (2026-12-06: a power-cycle on USB logged a brownout).
IP2326 boost charger: input USB_5VIN (or PRE_5V) via Schottky, output
SYS_BAT_2S. MP4560 is a buck from SYS_VIN (external DC in) to PRE_5V, not
from the pack. INA226 current: positive = discharging (verified: +78 mA
unplugged, no display).

**USB / boot (verified in schematic):** USB-C goes to the P4 full-speed PHY
on GPIO24/25 (USB-Serial-JTAG in ROM). USB-A goes to the high-speed OTG
controller as a host port. U28, a PMS150G-U06 power controller (factory-
programmed, 6-pin), reads the power button and drives MPWR_EN (main power),
the green LED and BOOT_GPIO35. So download mode is a hardware strap at
power-up: the P4 boots mask ROM and no flash code runs. Button: single press
when off = on; **double** press = off; a single press while on power-cycles
the unit (back on a few seconds later; seen 2026-12-06, easy to mistake for
a wake bug). U28 also powers on when its PA6 (nINT_STAT_TRIG, shared with the
green LED) is pulled low through E_TRG by: the RX8130 nIRQ (Q11/Q12, on
VDD_STBY), PWROFF_PLUSE (expander 0x44 P4, via D12/Q3A), or 5 V appearing
while the SoC is off (Q3/Q4/C129 latch: USB plug-in powers it on). The RTC's
wake interrupts are off on this unit; `rtc_rx8130.c` logs them at boot and
clears any it finds. The CH9102F USB-UART
footprint (U32) is not fitted. No USB connection from the C6 was found.

**C6 programming (verified in schematic):** J1 "C6_ISP", six plated holes
beside the C6 module, reached with the rear cover off (location from
M5Stack's C6 Wi-Fi restore guide photo). Pins: 1 WLAN_3.3V (switched C6 rail,
leave unconnected), 2 C6 TXD0, 3 C6 RXD0, 4 C6 EN (10K pull-up, 1K from P4
GPIO15, 1 uF), 5 C6 IO9 (boot strap, 10K pull-up), 6 GND; 3.3 V logic. The
C6's IO9 is not wired to the P4, so the P4 cannot put
the C6 into ROM download mode; the only paths are J1 with a 3.3 V USB-UART
adapter (ROM, no C6 firmware involved) or ESP-Hosted OTA through the running
C6 firmware. M5Stack's `flash.sh` is a plain `esptool write_flash 0x0`, so
J1 is how they program it. The C6 does the WPA handshake: it holds the Wi-Fi
password (persisted in its own NVS, `wifi:config NVS flash: enabled`) and has
direct LAN access.

**C6 console (verified 2026-12-06):** J1 pin 2 to a 3.3 V USB-UART RX, GND to
pin 6, 115200 baud; a Waveshare CH347 adapter enumerates as two ports, UART B
carries it. The slave logs RPC traffic, 5 s stats, and SSID/BSSID/MAC on
connect (scrub before posting). Boot banner: C6 rev v0.2, 4 MB flash,
`network_adapter` 96bea3a built 2025-04-17 with IDF v5.5-dev, ESP-Hosted-MCU
slave 1.4.1, SDIO streaming mode (`SDIO_SLAVE_SEND_STREAM`, RxQ 20), BLE
over SDIO. Partitions: nvs 0x9000 16K, otadata 0xd000 8K, phy_init 0xf000
4K, ota_0 0x10000 1.5M (running), ota_1 0x190000 1.5M. A P4 reboot restarts
the C6 twice (two POWERON boots about 2.4 s apart).

## Invariants & "do not regress"

- ESP-IDF v6.1.1 or newer, never older (user decision 2026-12-08; checked
  at configure time by `firmware/CMakeLists.txt`; the manifest stays at
  `>=6.1`, since raising it re-solves and bumps dependencies). **Why:** the Tab5's
  bootloader, partition table and rollback are v6.1.1's, and the picker writes
  apps only. An older app still runs from the picker for one boot (rollback),
  but nothing older than 6.1.1 is maintained. "Newer" is a deliberate bump,
  one release at a time, not a range to float in. Before one: P4 v1.x still
  listed in IDF's `COMPATIBILITY.md`; the `components/esp_driver_ppa` and
  esp_hosted overrides re-derived from the new release (a stale copy silently
  replaces the newer driver); MicroLink and the BSP rebuilt and retested.
  First image of a new release: install from the card on the v6.1.1
  bootloader, let it confirm, then soak.
- `sdkconfig.defaults` must set `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`.
  **Why:** IDF 5.5 and 6.1 default to P4 rev >= v3.01 and the bootloader
  refuses this rev v1.3 chip; v3.x and v1.x silicon are not binary
  compatible.
- Power the C6 (`bsp_feature_enable(BSP_FEATURE_WIFI, true)`) before
  `esp_wifi_init()`. **Why:** ESP-Hosted 1.4.0 resets the C6 and runs
  `sdmmc_card_init` once, inside `esp_wifi_init()`; if the C6 is unpowered
  the SDIO task exits and Wi-Fi never comes up. At cold boot the expander
  pin defaults low, so the C6 starts off.
- ESP-Hosted host is 3.1.0 plus the esp-hosted-mcu#259 fix (generated into
  `overrides/esp_hosted` by `tools/esp_hosted_259/make_override.py`, run from
  `firmware/CMakeLists.txt`) while the C6 runs its factory slave 1.4.1.
  **Why:** 3.1.0 as released stalls with a pre-2.12 streaming slave
  (reproduced 2026-12-06: every RPC times out after the first long read).
  Drop the override once a release carries the fix. IDF 6.1 has the Wi-Fi
  remote layer built in (no esp_wifi_remote component).
- `power_init()` enables charging at boot in the factory order: 0x44 P5 low,
  50 ms, P7 high. **Why:** undriven, R59 holds IP2326 EN low (no charging).
  P5 is not a quick-charge switch: it changes the fake NTC divider (no
  thermistor on the pack); low = 49.9k = normal band, full rate;
  high/floating = 24.95k = "hot", half rate. The charger's QC pins (DP/DM)
  are unconnected.
- Every expander output we drive needs `esp_io_expander_set_output_mode(...,
  IO_EXPANDER_OUTPUT_MODE_PUSH_PULL)` after `set_dir`/`set_level`. **Why:**
  esp_io_expander_pi4ioe5v6408 (1.0.1) resets the chip to all outputs high-Z
  with pull-downs. Without it CHG_EN never left low and the Tab5 never
  charged, on every build up to 2026-12-07 (v0.1.0 included). Once the mode
  was set, a pack that had cut out in protection (1.08 V at the node) charged
  at -988 mA. `power_init` logs the 0x44 registers it reads back.
- IP2326 (vendor datasheet V1.6): 50 mA below 3.7 V, 100 mA to 6 V, then
  1.0 A (R64 91K) to 8.4 V CV; it stops 30 s after the CV current falls under
  200 mA and, with USB still present, restarts only below 8.0 V. VIN (after
  the D17 Schottky) is held at 4.25 V (R60 1K) by cutting the charge current,
  so a weak USB port charges slowly. Timeout 24 h (TIME_SET open). CHG_STAT
  is BAT_STAT and LED tied together: L while charging.
- Only flash images we built ourselves. The factory and LCD Wizard images
  were erased 2026-12-05 (`erase-flash`); if a third-party image is ever put
  back, return to connecting only in download mode (power off, lock the PC,
  plug in, hold power until green blinks), where only the mask ROM runs.
- SDIO pins come from esp_hosted 3.x's Tab5 preset
  (`CONFIG_ESP32P4_TAB5_C6_BOARD=y`; D1 = 10). **Why:** D1 = 15, the C6
  reset GPIO, makes the SDIO card init time out (abort, reboot loop); seen
  with esp_hosted 1.4.0, where `..._SDIO_PIN_D1` was silently ignored in
  sdkconfig.defaults. Check D1 in `sdkconfig` after any esp_hosted bump.
- `partitions.csv`: nvs stays at 0x9000 (24K) and phy_init at 0xf000.
  **Why:** NVS holds the saved Wi-Fi networks and MicroLink's node keys; a
  table that moves it loses both (the Tab5 boots with no network and joins
  the tailnet as a new node). The two-slot table kept them in place.
- The SD card and the C6 share the SDMMC controller: never call
  `sdmmc_host_deinit()` (it removes both slots); unmount with
  `bsp_sdcard_unmount()`, which removes slot 0 only (`SDMMC_HOST_FLAG_DEINIT_ARG`).
  **Why:** a full host deinit takes the C6's slot, and with it Wi-Fi, down
  too.
- `CONFIG_LWIP_IP4_REASSEMBLY=y`. **Why:** the tailnet MTU is 1280, so a peer
  IP-fragments UDP payloads above 1252 bytes; with reassembly off (the IDF
  default) lwIP drops them silently (measured: 1252 OK, 1253 lost).
- `esp_wifi_set_ps(WIFI_PS_NONE)` after `esp_wifi_start()`. **Why:** default
  modem sleep holds inbound packets until DTIM; tailnet echo median RTT was
  107 ms (max 312) with it, 32 ms without.
- Start the tailnet after the clock is valid (NTP or RTC): MicroLink verifies
  DERP TLS certificates by date. With neither an auth key in NVS nor a
  MicroLink node key it stays off ("Needs a key"), and a NEEDS_LOGIN from the
  control plane stops it: MicroLink would otherwise wait on an interactive
  login.
- All Wi-Fi control calls (connect, disconnect, set_config, scan) go through
  the `wifi_mgr` task in `wifi_sta.c`. **Why:** a scan is refused while a
  connection attempt runs, and `set_config` right after a disconnect returns
  `ESP_ERR_WIFI_STATE` until the C6 has left the AP; one task serializes them.
  It ignores DISCONNECTED with reason 8 (`ASSOC_LEAVE`): those come from our
  own `esp_wifi_disconnect()`.
- Wi-Fi networks live only in NVS. `erase-flash` (or an NVS erase) clears
  them and MicroLink's node keys: the Tab5 then boots with no network (pick
  one on screen) and re-registers as a new tailnet node.
- The isolation test runs once per connection and only on `LAN_PROBE_SSID`
  (`ISO_NA` elsewhere). **Why:** the probe targets are on the home LAN; on any
  other network they are unreachable anyway and a PASS would mean nothing.
- `espefuse summary` (4.12.dev1) crashes on P4 v1.x (`KeyError` on
  `WAFER_VERSION_MAJOR_HI`). Use `esptool get_security_info` instead.
- `app_main` calls `ecc_mem_power_restore()` first (built only on IDF
  < 5.5.5, so compiled out since the 6.1.1 floor; it matters if v0.1.0 is
  flashed over USB after a newer image, and v0.1.0 has it). **Why:** images from IDF v5.5.5 on power the ECC accelerator's
  memory down after each use (`HP_SYSTEM_ECC_PD_CTRL_REG` = 0x4), and the
  register survives the USB-UART reset that follows flashing. v5.5.3 never
  powers it up, so after a newer image every hardware ECDSA verify failed
  (DERP TLS "ECP - The signature is not valid"). Measured 2026-12-06: the
  boot log read 0x4, and TLS passed once the register was restored.
- Keep the `components/esp_driver_ppa` override across IDF upgrades until its
  README's removal criteria are met. It is a copy of v6.1.1's driver: on an
  IDF bump, re-derive it from the new release. **Why:** no release up to
  v5.5.6 has the SRM-hang fix or the transaction race fixes, and v6.1.1
  still stalls (esp-idf#19462). The UI froze once (LVGL task
  blocked, network alive) on v5.5.6 with upstream's conditional bypass
  (e106b16b). That cause is not confirmed; the override bypasses
  macro-block order on every transfer.
- The USB-Serial-JTAG driver is installed only for the length of an sd-put
  (`console.c`); otherwise the console runs without it and commands are read by
  polling the 64-byte FIFO. **Why:** the driver's RX interrupt drops bytes that
  do not fit its ring buffer, and its rings take internal RAM, which the
  display strip buffers need. Do not read stdin for binary data: the VFS turns
  CR into LF.
- Touch on the ST712x panels comes from `touch.c`, not the BSP's LVGL input
  device. A task sleeps on TP_INT (falling edge), reads the controller over
  I2C, and keeps reading every 10 ms while a finger is down. LVGL's read
  timer (10 ms) only copies the latest sample. **Why:** the ST7121 raises INT
  only on press and release. In the BSP's event mode LVGL saw taps but no
  drags (no swipes, no list scrolling; verified 2026-12-05), and this keeps
  I2C out of the LVGL lock. GT911 panels fall back to `lvgl_port_add_touch`.
- Bring-up order in `ui.c`: release LCD_RST (`bsp_feature_enable(
  BSP_FEATURE_LCD, true)`) before `bsp_touch_new` and the board-version read.
  **Why:** the ST7121 is a TDDI part; with the panel held in reset the touch
  probe fails, and `bsp_get_board_version` asserts (boot loop, 2026-12-06).
- Maze tilt mapping: screen-right = sensor +y, screen-down = sensor -x; flat
  face up reads z = -1 g. **Why:** measured and confirmed by play
  2026-12-05; the two signs must differ because both frames are
  right-handed.
- Never call the `bmi270` driver from the LVGL task. **Why:** it uses I2C
  timeout -1 (wait forever); a hung bus would freeze the UI. `imu.c` reads it
  in its own task and the game reads a cached sample.
- LCD_RST (PI4IO #1 P4): drive low as push-pull/open-drain, release high as
  input with pull-up. **Why:** driving it high push-pull destabilises the
  shared I2C bus (vendor note; fixed in M5Unified 0.2.23 / M5GFX 0.2.30).
- Every on-board peripheral, including touch and camera SCCB, sits on the one
  G31/G32 bus. **Why:** a hung slave or a bad expander config takes down
  display reset, touch, audio, charger control and Wi-Fi power together.
- After an abrupt power cut, wait 5 s before power-on. **Why:** vendor note,
  BMI270 may otherwise fail to initialise.
- Charging only runs once the firmware has booted and initialised the
  charger path. Below 6 V the pack enters protection: remove, reset, reinsert,
  charge over USB-C.

## Open questions / known gaps

- Tailnet key provisioning: rejoin with the stored node key only was verified
  2026-12-07 (no auth key in NVS or the image: registered, Connected, peers
  listed). Not yet run on the device: `tools/tailnet_key.py` end to end, the
  erase after the first join, a refused key, and a fresh node ("Needs a key").
- Charging: the CC phase was verified 2026-12-07 (about -1 A from 6.1 V).
  Termination and the CHG_STAT level when full (expected Z) are not yet
  observed.
- Firmware picker: the list view, an install from the card (v0.1.0) and the
  one-boot rollback were verified on the device 2026-12-07. The 30 s confirm
  of a new image, restart into the other slot, a card swap and the "No
  picker" warning on screen are not yet tested.
- PI4IO #2 (0x44) read from the schematic 2026-12-05. #1 (0x43) P1 SPK_EN and
  P2 EXT5V_EN come from factory code, not yet checked on the schematic.
- Camera part: product page says SC2356, LCD Wizard preset says SC202CS.
  Check the sensor ID at runtime.
- C6 firmware: runs ESP-Hosted slave 1.4.1 (reported at runtime 2026-12-05,
  unchanged by the LCD Wizard flash; boot banner above); current esp_hosted
  hosts (2.x) need it updated, and 3.1.0 needs the esp-hosted-mcu#259 fix
  for its streaming mode. Prefer our own build of Espressif's slave firmware, pushed from
  the P4 over SDIO, over third-party prebuilt updaters.
