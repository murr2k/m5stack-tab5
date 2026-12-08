# m5stack-tab5

ESP-IDF firmware for the [M5Stack Tab5](https://docs.m5stack.com/en/core/Tab5)
(ESP32-P4 + ESP32-C6) that turns it into a node on a Tailscale tailnet, with a
live status screen.

- **Wi-Fi** through the on-board ESP32-C6 (ESP-Hosted over SDIO), station mode,
  with up to 8 saved networks. Tap the Wi-Fi tile to open a picker: scan,
  enter a password on the on-screen keyboard, switch networks or forget one.
  A switch that gets no IP within 20 s falls back to the previous network;
  repeated drops move to the strongest saved network in range.
- **Device name** (default `M5STACK-TAB5`): the DHCP hostname your router
  shows and the tailnet name (Tailscale shows it in lowercase). Tap the name
  at the top left, or the System tile, to edit it; saving restarts the device.
- **Time:** NTP sync, written to the RX8130CE RTC and restored from it at boot
  (RTC times older than the build are rejected).
- **LAN isolation self-test:** while on the network named in `LAN_PROBE_SSID`
  it tries TCP connects to hosts on your private LAN and expects every one to
  fail. Meant for running the device on a guest network; on other networks the
  tile shows N/A.
- **Battery:** enables the IP2326 charger (left disabled by the BSP) and
  reports pack voltage and current from the INA226; with a microSD card in, it
  logs them to `power/<date>.csv`.
- **Firmware picker:** tap the System tile. It lists both OTA slots and the
  `.bin` images in the card's `firmware/` folder (and its root), installs one
  into the other slot and restarts into it. A new image that does not run for
  30 s with the screen up is rolled back at the next restart. Put images on
  the card over the USB cable, no card reader needed:
  ```powershell
  python tools/sdcard.py COM3 put build/tab5_tailnet.bin   # to firmware/
  python tools/sdcard.py COM3 ls firmware
  python tools/sdcard.py COM3 rm firmware/old.bin
  ```
- **Status screen:** 1280x720 LVGL 9 dashboard with clock, Wi-Fi, battery,
  isolation test, system and tailnet tiles. Swipe left for the maze.
- **Display pipeline:** LVGL draws 24-row strips; the PPA (2D DMA) rotates
  each one into one of three DSI frame buffers while LVGL draws the next, and
  the finished frame is flipped without a copy. No tearing; a full 1280x720
  frame takes about 50 ms and tile swipes run at about 18 frames/s.
- **Tilt maze:** roll a ball through a maze to the drain by tilting the device
  (BMI270 accelerometer). Every maze is generated (randomized depth-first
  search, so there is exactly one path) with the drain on the cell farthest
  from the start; each solved level makes the cells smaller. *Zero tilt* takes
  the current angle as level.
- **Tailnet:** joins a tailnet with [MicroLink](https://github.com/CamM2325/microlink),
  an independent Tailscale-compatible client for ESP-IDF, and serves a UDP
  echo on port 9000.

Tested on one unit: ESP32-P4 rev v1.3, ST7121 panel variant, ESP-IDF v6.1.1,
C6 running its factory ESP-Hosted slave 1.4.1.

## Build

Requirements: [ESP-IDF v6.1.1](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32p4/get-started/index.html)
(older releases are refused at configure time, newer ones untested; tag
v0.1.0 is the last ESP-IDF 5.5.3 build),
a Tab5 and a USB-C data cable. The target (`esp32p4`) and all settings come
from `firmware/sdkconfig.defaults`; the component manager fetches the BSP,
LVGL, ESP-Hosted and MicroLink on the first build.

```sh
git clone https://github.com/murr2k/m5stack-tab5
cd m5stack-tab5/firmware
cp main/secrets.h.example main/secrets.h   # optional; gitignored
idf.py build
idf.py -p PORT flash monitor               # e.g. COM3 or /dev/ttyACM0
```

On first boot there is no saved network: tap the Wi-Fi tile and pick one.

`sdkconfig` is generated from `sdkconfig.defaults` once and then wins. After
changing the defaults, delete `firmware/sdkconfig` to regenerate it.

### Configuration

Wi-Fi networks are only added on the screen; no Wi-Fi credentials are
compiled in. `main/secrets.h` (copy of `secrets.h.example`) is optional:

| Define | Meaning |
|---|---|
| `LAN_PROBE_SSID` | Name (no password) of the guest network the isolation test belongs to. |
| `LAN_PROBE_TARGETS` | `host:port` pairs on your private LAN that must be unreachable from the device. Probed only while on `LAN_PROBE_SSID`. |

The tailnet auth key is not compiled in (see [Tailnet setup](#tailnet-setup));
a `TS_AUTH_KEY` left in an older `secrets.h` is ignored.

`idf.py menuconfig`, menu **Tab5 app**: time zone (`APP_TZ`, POSIX format),
two NTP servers, and the default device name (`APP_DEVICE_NAME`; a name saved
on screen overrides it). Menu
**MicroLink V2 Configuration**: `ML_DERP_REGION` is the home relay region;
MicroLink does no latency-based selection, so set the one nearest you
(`PreferredDERP` in `tailscale netcheck --format=json`; the default here is 10,
Seattle).

### Flashing

The USB-C port is the P4's native USB-Serial-JTAG. While this firmware runs,
`idf.py flash` resets into the bootloader by itself. If the device runs other
firmware or none, use download mode: hold the power button until the green
LED blinks, then release. After flashing from download mode, power-cycle once
(double-click power to turn off, wait 5 s, click to turn on): the power
controller holds the boot strap until then, so a reset lands back in ROM. With
the firmware running, the green LED is off and the status screen is up.

## Tailnet setup

In the Tailscale admin console:

1. **Access controls:** add a tag, and a rule that lets your own devices reach
   it. Tagged devices then cannot start connections to anything.
   ```jsonc
   "tagOwners": { "tag:tab5": ["autogroup:admin"] },
   // in "grants":
   {"src": ["autogroup:member"], "dst": ["tag:tab5"], "ip": ["*"]},
   // or, in "acls":
   {"action": "accept", "src": ["autogroup:member"], "dst": ["tag:tab5:*"]},
   ```
   If your policy still has the default allow-all rule (`"src": ["*"]`),
   narrow its `src` to `autogroup:member`, or the Tab5 can reach everything.
2. **Settings > Keys > Generate auth key:** reusable off (it is used once),
   ephemeral off (an ephemeral node is deleted whenever the device is off),
   pre-approved on (if offered), tag `tag:tab5`.
3. With the firmware running and no serial monitor open, send the key over
   USB from the ESP-IDF shell, pasting it at the prompt (it is not shown):
   ```powershell
   python tools/tailnet_key.py COM3
   Get-Clipboard | python tools/tailnet_key.py COM3   # or straight from the clipboard
   ```
   The Tab5 stores the key in NVS and restarts. After its first join it
   erases the key, and from then on its node key logs it in. With neither,
   the Tailnet tile reads "Needs a key". After an NVS erase the device needs a
   new key.

The key is never compiled in or written to the card. An erased NVS entry stays
readable in flash until its page is reused, which is why the key should be
single-use: once used, a leftover copy is worthless.

The Tailnet tile shows the state, the tailnet IP and up to three peers. Test
from another device on the tailnet:

```sh
tailscale ping <tab5-ip>
python -c "import socket as S; s=S.socket(S.AF_INET,S.SOCK_DGRAM); s.settimeout(2); s.sendto(b'hi',('<tab5-ip>',9000)); print(s.recv(64))"
```

## Hardware notes

Things that cost time and are not in the vendor docs:

- **P4 silicon revision.** ESP-IDF 5.5 defaults to rev v3.x; this unit is
  v1.3, and the bootloader refuses it. `sdkconfig.defaults` sets
  `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`. Check yours with
  `esptool.py chip_id` and remove that line on v3.x silicon; the two are not
  binary compatible.
- **Touch on the ST712x panels.** The BSP registers touch in LVGL event mode
  (read only when TP_INT fires). The ST7121 raises INT on press and release,
  not while a finger moves, so taps work and swipes never register. The
  firmware replaces it: a task sleeps until the interrupt, then reads the
  controller every 10 ms until the finger lifts, and LVGL reads its copy.
- **IMU axes.** Flat and face up the BMI270 reads z = -1 g (+z points into
  the screen); in the landscape UI, screen-right is sensor +y and screen-down
  is sensor -x.
- **C6 power.** The C6 sits behind a load switch on PI4IOE5V6408 #2 (I2C
  0x44, P0), low at cold boot. It must be powered before `esp_wifi_init()`,
  which is where ESP-Hosted 1.4.0 resets and probes it once.
- **SDIO D1 is GPIO10.** Set `CONFIG_ESP_HOSTED_SDIO_PRIV_PIN_D1_4BIT_BUS=10`.
  The non-`PRIV` symbol is derived and silently ignored in esp_hosted 1.4.0; D1
  then defaults to GPIO15, the C6 reset line, and SDIO init times out.
- **ESP-Hosted versions.** The C6 ships with slave 1.4.1, so the host side is
  pinned to esp_hosted 1.4.0 and esp_wifi_remote 0.8.5. The three
  `ESP_HOSTED_HOST_USB_*` stubs in `main/Kconfig.projbuild` work around the
  component manager evaluating esp_hosted 3.x's manifest.
- **Charger enable.** On expander 0x44, drive P5 low, wait 50 ms, then drive
  P7 (charger EN) high. P5 switches the fake NTC divider: low is the normal
  band at full rate; floating reads as "hot" and halves the charge rate. The
  expander driver resets every pin to high-Z, so each output also needs
  `esp_io_expander_set_output_mode(..., PUSH_PULL)`; without it EN stays low
  and nothing charges. Charging runs at about 1 A to 8.4 V. After a completed
  charge it restarts only once the pack drops below 8.0 V.
- **Tailnet MTU is 1280.** Peers IP-fragment UDP payloads over 1252 bytes, so
  `CONFIG_LWIP_IP4_REASSEMBLY=y` is required; without it they are dropped.
- **Panel reset before touch.** The ST7121 is a TDDI part: touch and display
  share one controller, so LCD_RST must be released before the touch probe and
  the BSP's board-version read; otherwise that read asserts and the board boot
  loops.
- **PPA scale-rotate hang.** Up to ESP-IDF v5.5.6 the PPA's 90-degree rotation
  can stop without raising its done interrupt, and a blocking call then waits
  forever. `firmware/components/esp_driver_ppa` overrides the driver; its
  README lists the changes and when to drop it.
- **ECC across ESP-IDF versions.** Images from v5.5.5 on power the ECC
  accelerator's memory down after use, and the register survives the reset
  after flashing. An older image flashed over one then fails every hardware
  ECDSA verify (TLS: "ECP - The signature is not valid"); `main.c` restores
  the register at boot when built with IDF < 5.5.5.
- **Wi-Fi power save** is turned off (`WIFI_PS_NONE`). Modem sleep held
  inbound packets until the next beacon: tailnet median RTT went from 107 ms
  to 32 ms without it.

## Security notes

- No tailnet key is compiled in; the auth key arrives over USB and is erased
  after the first join. Wi-Fi
  passwords saved on screen and MicroLink's node keys are stored in NVS
  unencrypted; flash encryption is off. Treat the device as holding those
  credentials. An image built with `secrets.h` still names your guest network
  and the LAN probe targets.
- The C6 performs the WPA handshake, so it holds the Wi-Fi password and sits
  on the LAN. Tailnet traffic is encrypted on the P4: the C6 only carries
  WireGuard packets and the encrypted control connection.
- MicroLink enforces the tailnet's access policy on the device too.
- MicroLink's INFO logs include your tailnet's user or domain name in the map
  dump. Check serial logs before sharing them.

## Layout

| Path | Contents |
|---|---|
| `firmware/main/main.c` | Boot order: board init, RTC restore, UI, Wi-Fi, isolation test, NTP, tailnet |
| `firmware/main/wifi_sta.c` | Station mode over ESP-Hosted: connect, scan, switch with fallback, roaming |
| `firmware/main/wifi_store.c` | Saved networks in NVS, most recently used first |
| `firmware/main/lan_probe.c` | LAN isolation self-test |
| `firmware/main/rtc_rx8130.c` | RX8130CE RTC driver |
| `firmware/main/power.c` | Charger enable, INA226 sampling |
| `firmware/main/tailnet.c` | MicroLink start, status polling, UDP echo, auth key in NVS |
| `firmware/main/console.c` | USB console commands: tailnet key, SD card file transfer |
| `firmware/main/ui.c` | Display and touch bring-up, LVGL status screen |
| `firmware/main/disp_pipe.c` | LVGL display: PPA rotation into three frame buffers, flips, stale-area repair |
| `firmware/main/touch.c` | ST712x touch: own task, woken by the touch interrupt |
| `firmware/main/perf.c` | Optional per-second UI and CPU stats (`CONFIG_APP_PERF_TRACE`) |
| `firmware/main/bench.c` | Optional scripted display benchmark (`CONFIG_APP_BENCH`) |
| `firmware/components/esp_driver_ppa` | ESP-IDF PPA driver override (hang workaround, upstream race fixes) |
| `firmware/main/ui_wifi.c` | Wi-Fi picker: scan list, password entry, on-screen keyboard |
| `firmware/main/ui_devname.c` | Device name editor |
| `firmware/main/ui_common.c` | Widget helpers shared by the overlays |
| `firmware/main/devname.c` | Device name in NVS, validation |
| `firmware/main/game_maze.c` | Tilt maze: canvas drawing, ball physics, levels |
| `firmware/main/maze.c` | Maze generator (plain C) |
| `firmware/main/imu.c` | BMI270 reader task |
| `firmware/test_host/test_maze.c` | Host test for the generator (gcc, no ESP-IDF) |
| `firmware/main/status.c` | Shared state between the tasks and the UI |

## Known gaps

- Charging to full (termination) is not yet observed; the 1 A phase is.
- On a client-isolated guest network the tailnet path is relayed (DERP), not
  direct.
- Maze best times are kept only until restart.
- The picker lists networks by SSID only: hidden networks cannot be added,
  and the built-in fonts show non-ASCII SSID characters as boxes.

## License

MIT, see [LICENSE](LICENSE). Bundled: the Montserrat font, SIL Open Font
License 1.1 (`firmware/main/fonts/Montserrat-OFL.txt`). Fetched at build time
under their own licenses: ESP-IDF and the Espressif components (Apache-2.0),
LVGL (MIT), MicroLink (MIT) with wireguard-lwip (BSD-3-Clause).

Not affiliated with M5Stack, Espressif or Tailscale. Tailscale is a trademark
of Tailscale Inc.
