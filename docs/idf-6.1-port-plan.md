# Port plan: the Tab5 demo on ESP-IDF v6.1.1

Status: plan, not started (2026-12-06). The reference is tag `v0.1.0` (ESP-IDF
v5.5.3). That build stays as it is; this port is a separate line of work.

## Goal and acceptance

The same demo on v6.1.1: status screen, Wi-Fi picker, isolation test, NTP and
RTC, charger, tailnet, tilt maze, PPA display pipeline. It is done when all of
these hold on the device:

- **Feature parity:** every tile and overlay works, and touch drags work.
- **Bench parity:** `CONFIG_APP_BENCH` numbers are no worse than v0.1.0: full
  frame about 50 ms, swipe about 18 frames/s.
- **Network:** the isolation test passes on the guest SSID; the tailnet's
  DERP TLS handshake succeeds with hardware ECC; UDP echo is 30/30.
- **Soak:** one hour with the UI animating, with no freeze and no
  "PPA transaction not done" log line.
- **Boots:** 5 cold boots (power off for 5 s) and 5 warm resets are all
  clean.

## Layout (decided 2026-12-06)

Branch `idf-6.1`, created at `v0.1.0`, in a worktree at
`~/projects/m5stack-tab5-idf61`. `main` and `v0.1.0` stay on 5.5.3, and fixes
can be cherry-picked both ways.

## What changes

| Area | v0.1.0 (5.5.3) | v6.1.1 port | Notes |
|---|---|---|---|
| Toolchain | GCC 14.2, newlib, C gnu17 | GCC 15.2 (esp-15.2.0_20251204), picolibc, C gnu23; default warnings are errors; orphan sections are errors | CMake 3.22+, Python 3.10+ |
| P4 rev v1.3 | `ESP32P4_SELECTS_REV_LESS_V3=y` | same option, still supported | v1.3 parts are EOL (PCN202600801); v3.2 is not binary compatible |
| BSP `m5stack_tab5` | 1.3.4 | 1.3.4 (idf >=5.4; ST7121 "board version 3" supported) | on IDF 6 the BSP enables DMA2D through `esp_lcd_dpi_panel_enable_dma2d()` |
| `esp_lvgl_port` | ~2.8.0 | 2.9.2 | uses `on_frame_buf_complete` |
| LVGL | 9.6.0~1 | 9.6.0~1 | declares no IDF constraint |
| `esp_hosted` (host) | 1.4.0 | 3.1.0 (>=3.0.3 is needed for 6.1) | the `ESP32P4_TAB5_C6_BOARD` preset (since 3.0.2) sets our SDIO pins, including D1 = GPIO10 |
| `esp_wifi_remote` | 0.8.5 | removed | IDF 6.1 has it built in (`components/esp_wifi/remote`) |
| `ESP_HOSTED_HOST_USB_*` stubs | needed | remove | they only worked around esp_hosted 3.x's manifest under 1.4.0 |
| MicroLink | 2.3.0 | 2.3.0 | IDF 6 and mbedTLS 4 supported upstream; its CI builds 6.1.1 for S3 only, never P4 |
| mbedTLS | 3.6 (legacy APIs) | 4.x, PSA Crypto | drop `CONFIG_MBEDTLS_POLY1305_C` and `CONFIG_MBEDTLS_HKDF_C` (both gone); flash grows 30-40 KB; the CA bundle is pruned |
| PPA driver | project override (always-bypass, race fixes) | v6.1.1 has upstream's conditional fix and the race fixes | see risk 1 for whether to keep an override |
| DPI callbacks | `on_refresh_done` | `on_frame_buf_complete` (buffer reusable) and `on_vsync` | `disp_pipe.c` frees buffers on the real signal, not "vsync + 2" |
| ECC power | `ecc_mem_power_restore()` | compiles out (`< 5.5.5` guard) | v6.1.1 powers the ECC memory up itself |
| FreeRTOS | in IRAM | in flash by default (`CONFIG_FREERTOS_IN_IRAM` = n) | check our ISR callbacks (vsync, PPA done, touch) |
| I2C | `i2c_master` | same | a NACK now returns `ESP_ERR_INVALID_RESPONSE` instead of `INVALID_STATE`; check rtc, power and imu error paths |
| Components | `driver` pulls in everything | `driver` no longer pulls in `esp_driver_*` | list REQUIRES explicitly in `main/CMakeLists.txt` |
| lwIP | | TCP/IP task renamed `tiT` -> `tcpip`; `sntp.h` and `ping.h` removed | we already use `esp_netif_sntp.h`, which still exists |

## C6 co-processor (decided 2026-12-06: factory firmware for now)

Per esp_hosted's `docs/migration.md`, a 3.x host with a 1.x co-processor is
"back-compatible". A host older than 3.x with a 3.x co-processor is
"unsupported". In practice 3.1.0 needs the esp-hosted-mcu#259 fix to work
with a pre-2.12 slave (risk 3).

- **Phase A (now):** leave the C6 on its factory slave 1.4.1.
  The v6 build runs host 3.1.0 in back-compat mode, and v0.1.0 keeps working
  unchanged on the same unit.
- **Phase B (optional, later):** a slave built by us from esp-hosted-mcu 3.x.
  - Prerequisite: back up the C6 flash over J1 with a 3.3 V USB-UART adapter.
  - Delivery: by host OTA over SDIO (the 1.4.1 slave handles OTA
    begin/write/end; images must fit the 1.5 MB OTA slots, verified from
    the C6 boot log 2026-12-06), or by J1.
  - Consequence: v0.1.0's host must move to esp_hosted 3.x (which supports
    IDF >=5.5), or the C6 has to be reverted before running v0.1.0.

## Separate environment

The v6 line gets its own ESP-IDF install, tools, Python venv, component cache
and IDE selection. Nothing it installs may touch what v0.1.0 uses.

**What v0.1.0 depends on (do not modify):**
- `C:\esp\v5.5.3`, and `C:\esp\v5.5.6` for the 5.5.6 comparison builds.
- Everything under `C:\Espressif`: `tools\` holds the toolchains, OpenOCD,
  the per-version venvs, the activation profiles, `eim_idf.json` and
  `espidf.constraints.v5.5.txt`; `dist\` holds the downloads.
- esptool 4.12.dev1 in the v5.5.3 venv. The command lines in CLAUDE.md use
  its syntax.
- No user- or machine-level `IDF_*` variables are set (checked 2026-12-06).
  Each shell gets its environment from a profile, so separate roots stay
  separate.

**v6 layout, all under one new root, `C:\esp6`** (short and space-free, for
Windows path limits):

| Path | Holds |
|---|---|
| `C:\esp6\v6.1.1\esp-idf` | ESP-IDF v6.1.1 |
| `C:\esp6\tools` | `IDF_TOOLS_PATH`: GCC esp-15.2.0, OpenOCD, CMake >=3.22, ninja, ccache, the Python venv (system Python 3.13.6 as base), its own `eim_idf.json`, `espidf.constraints.v6.1.txt` and activation profile |
| `C:\esp6\dist` | downloads |
| `C:\esp6\cache\components` | `IDF_COMPONENT_CACHE_PATH` |
| `C:\esp6\cache\ccache` | `CCACHE_DIR` |

**Install** with EIM, non-interactive, from `tools/eim_config.esp6.toml`.
Every path in it is under `C:\esp6`; it was derived from the config EIM
saved for the v5.5.6 install. Check its keys against the EIM version used.

**Activate** only in clean shells (`pwsh -NoProfile`), through a script in the
worktree, `env6.ps1`:

```powershell
$env:IDF_COMPONENT_CACHE_PATH = 'C:\esp6\cache\components'
$env:CCACHE_DIR = 'C:\esp6\cache\ccache'
. 'C:\esp6\tools\Microsoft.v6.1.1.PowerShell_profile.ps1'  # name to confirm after install
```

**Guard** (`check-envs.ps1` in the worktree), run before and after every v6
tool install or update:
1. Snapshot SHA-256 of every file directly in `C:\Espressif\tools`, plus the
   venv `pyvenv.cfg` files.
2. Run `idf.py --version` and `esptool version` under the v5.5.3, v5.5.6
   and v6.1.1 profiles.
3. Afterwards, diff the snapshot. Any change to a v5.5 file is restored from
   the snapshot, then the v0.1.0 build is rerun (`idf.py build`, incremental)
   before anything else.

**Tool differences to remember:**
- The v6 venv has esptool v5, which uses dashed subcommands (`write-flash`,
  `read-mac`).
- Flash and serial scripts take the venv's Python explicitly, never the
  first one on `PATH`.
- If VS Code is used, select the IDF per workspace. Do not change the global
  `idfSelectedId`.

**Shared hardware:** one Tab5 and one COM3. Flashing either line switches the
device.
- The C6 stays on 1.4.1, so both lines run on it.
- Flashing v0.1.0 after v6 is covered by its ECC power restore.
- Back to v0.1.0: flash its build. Nothing else changes.

**Removal:** delete `C:\esp6` (a literal path) and the worktree. Nothing
outside them was written, which the guard confirms.

## Debug infrastructure (v6 line)

- **JTAG:** OpenOCD and GDB over the same USB-C cable (USB-Serial-JTAG,
  `board/esp32p4-builtin.cfg`) via `idf.py openocd` / `idf.py gdb`. Attach to
  a hung device without resetting it. The state of the v5.5.6 freeze was lost
  because the only option then was reflashing.
- **Hang to core dump:** in a debug build (a new Kconfig, `APP_DEBUG_HANGS`):
  - `ppa_wait()` dumps the PPA and 2D-DMA registers, then aborts, after 1 s.
  - The LVGL task is subscribed to the task watchdog (5 s).
  - A `coredump` partition, read with `idf.py coredump-info`.
- **C6 console and flash backup (J1, `C6_ISP`):**
  - J1 is six plated holes beside the C6 module. The rear cover has to come
    off; M5Stack's restore guide shows it with their ESP32 Downloader
    pressed in. Pinout (schematic p1):

    | J1 | Net | To a 3.3 V USB-UART adapter |
    |---|---|---|
    | 1 | WLAN_3.3V (C6 rail, switched by WLAN_PWR_EN) | not connected; meter check only |
    | 2 | C6 TXD0 | adapter RX |
    | 3 | C6 RXD0 | adapter TX, only when the C6 is powered |
    | 4 | C6 EN (10k pull-up, 1k to P4 GPIO15, 1 uF) | download mode only |
    | 5 | C6 IO9 (10k pull-up, boot strap) | download mode only |
    | 6 | GND | adapter GND |

  - Logic is 3.3 V and the console runs at 115200 baud (verified
    2026-12-06 with a Waveshare CH347 adapter, UART B;
    `tools/c6listen.py` logs it, optionally resetting the P4 first). The Tab5 powers the
    C6 (our firmware switches the rail on at boot); the adapter never does.
  - Download mode: IO9 to GND while EN is pulsed low. The P4 also drives EN
    through 1k and ESP-Hosted resets the C6 at init. So for the backup, a
    small P4 app powers the C6, starts no Wi-Fi and releases GPIO15
    (`tools/c6_isp`, to write). Its on-screen button pulses EN while IO9 is
    jumpered to GND.
  - The backup (`flash-id` first: the MINI-1U module comes with 4 or 8 MB,
    then `read-flash` of all of it) may hold the C6's saved Wi-Fi
    credentials: keep it in `firmware-backup/` (gitignored) only.
- **Captures:** move `serlog.py` (serial log with timestamps and optional
  reset) into the worktree's `tools/`. Keep logs out of the repo.

## Risk work: reproduce, fix, contribute

### Risk 1: PPA SRM stall (esp-idf#19462)

- **Prediction:**
  - Rev v1.x fixes the macro block at 16x16; RGB565 gives a 64-pixel width
    divisor. A tail is unsafe on stock IDF at exactly 96 pixels (1536 bits).
  - Our 90-degree strips hit that when the area is wider than 16 px and
    rows x (width mod 16) = 96: 6 rows with width a multiple of 16, or
    8 and 12, 12 and 8, 16 and 6, 24 and 4. That is 1.3% of strip
    geometries.
  - 0.7% of angle-0 repair rectangles also hit it.
  - Full-width strips and the bench patterns never do. Small widget
    updates (labels, the clock) are the likely trigger.
  - Calculator: `dig734_tails.py`, to move into the worktree's `tools/`.
- **Reproduce:** a stress app (`tests/ppa_stress`) runs those geometries,
  1000 copies each, rotated and plain, into a frame buffer under DPI
  scanout. It runs three times: stock v6.1.1, with `<=`, and with
  always-bypass. A stall is reported with the transfer geometry and a
  register dump. Then rerun the v5.5.6 image from the comparison
  (v5.5.6 + e106b16b) with the same geometries, to confirm the old freeze.
- **Fix in our tree:** keep an override until a stock release has the fix.
  Prefer `<=` (upstream's direction) over always-bypass, if the stress app
  shows both clean.
- **Upstream:**
  1. Comment on #19462 with a second board (Tab5, ST7121, RGB565, rev v1.3)
     and the RGB565 geometries. Ask whether the reporter plans a PR.
  2. If not, open a PR against `master`: `fix(ppa): ...` with the `<=`
     change and a `test_apps/` case covering 1536-bit tails for RGB565 and
     RGB888.
  3. #19472: measure DPI frame gaps (`on_frame_buf_complete` timestamps)
     while PPA work and NVS writes run. Add data to the issue only if we see
     drops; we keep one transaction queued, not several.

### Risk 2: MicroLink on IDF 6.x (microlink#48, esp-idf#19263)

- **Reproduce on hardware:** v6.1.1 with `CONFIG_LWIP_PPP_SUPPORT` unset
  should panic as the tunnel comes up. This would be the first P4 hardware
  test (#48 was QEMU on an S3).
- **Fix 1, ESP-IDF (root cause):**
  - In `netif_callback_fn()`, dereference the pointer only when
    `esp_netif_is_netif_listed()` says it is ours. The same file already
    does that elsewhere (line 528 in v6.1.1).
  - Apply the same guard to `esp_netif_internal_dhcpc_cb()` (esp-idf#18574).
  - On #19263 a contributor said on 2026-10-19 that they would open a PR;
    none has appeared. Ask there first, offering the patch and the P4 test.
    Open our own PR only if they have stopped.
- **Fix 2, MicroLink (works on every shipped IDF 6.x):**
  - The 15 casts of `netif->state` in vendored `wireguardif.c` become one
    accessor, and `state` is left NULL once the device exists, so IDF skips
    the netif.
  - PR against `CamM2325/microlink` per its template:
    - host unit tests pass;
    - `examples/basic_connect` builds for esp32s3;
    - hardware: ESP32-P4 + C6 Wi-Fi + Tailscale;
    - no personal data in code, logs or commits.
- **Also test:** DERP and control TLS against v6.1.1's pruned CA bundle,
  with hardware ECC.

### Risk 3: esp_hosted 3.1.0 with the 1.4.1 slave (esp-hosted-mcu#259)

- **Matrix**, all on the C6's factory 1.4.1:
  - host 3.1.0 stock: expect the #259 stall; confirms the issue on a Tab5;
  - 3.1.0 with the accepted fix, as a project override until it ships;
  - optionally 2.13.1, if it builds on 6.1.
- **Each run:**
  - scan, join, switch with fallback, forget;
  - warm resets, with the expected PMF SA-query delay;
  - throughput (iperf);
  - 1 h idle and 1 h traffic, counting RPC timeouts;
  - internal-RAM low-water.
- **When the fix merges:** pin the merged commit (a git dependency) or the
  first release that has it, and drop the override.
- **Upstream:** report the Tab5 result on #259, with the slave version, host
  version and logs. File new issues for anything else, with C6-side logs if
  the J1 adapter is available.

## Upstream contribution workflow

- **Agreements:**
  - ESP-IDF PRs need Espressif's Individual Contributor Agreement; the PR
    process prompts for it.
  - Its terms require employer approval when a contribution is made as part
    of employment. **Your call.**
  - Expect the same agreement on esp-hosted-mcu. MicroLink is MIT with no
    agreement.
- **Forks:** under your GitHub account, created only when a patch is ready.
  Each fork is public, so ask first.
- **Commits:**
  - Author: the same GitHub-only address as this repo. No Claude attribution
    (your rule; ESP-IDF's contribute docs have no AI policy as of v6.1.1).
  - Follow each project's conventions. ESP-IDF: conventional messages
    (`fix(ppa): ...`), its pre-commit hook installed from the v6 venv, one
    logical change per PR, `master` as the base, the issue linked.
- **Privacy:**
  - Scrub every log, backtrace and patch before posting: MAC, IP addresses,
    SSIDs, tailnet and host names, and nothing from `secrets.h`.
  - MicroLink's INFO logs carry the tailnet name.
  - Run the count-only scan used before pushes to this repo.
- **Approval:** each issue comment or PR is drafted locally and posted only
  after you approve that text.

## Phases

Each phase ends with a check on the device.

0. **Environment.** Build the separate v6 environment and run its guard
   checks (see "Separate environment"). Create the branch and worktree.
   Check that OpenOCD and GDB attach over the USB-C cable.
1. **Boot skeleton.**
   - A minimal app with the rev-v1.x option; check 32 MB PSRAM and 16 MB
     flash.
   - 5 cold boots and 5 warm resets.
   - Watch for esp-idf#18899 (non-monotonic `esp_timer`, interrupt WDT on
     v1.3).
2. **Board, display, touch.**
   - BSP 1.3.4.
   - Keep the bring-up order: LCD_RST released before the touch probe.
   - Port `disp_pipe.c` to `on_frame_buf_complete` / `on_vsync`; port
     `touch.c`.
   - Settle the PPA override (risk 1 work below).
   - Run the bench against v0.1.0, then the 1 h soak.
3. **Wi-Fi.**
   - esp_hosted 3.1.0 with the Tab5 preset, plus the esp-hosted-mcu#259
     fix until a release carries it (risk 3 work below). Drop
     esp_wifi_remote and the Kconfig stubs.
   - Keep `wifi_mgr` serialization and `WIFI_PS_NONE`.
   - Check: scan, join, switch with fallback, forget; isolation test PASS.
4. **Time, RTC, charger, IMU, maze, device name.**
   - Check the I2C NACK error-code change, NTP sync and the RTC write.
   - Flash v6 over v0.1.0 and confirm the NVS data survives: saved networks,
     device name, MicroLink keys.
5. **Tailnet.**
   - MicroLink 2.3.0 and `CONFIG_LWIP_IP4_REASSEMBLY=y`.
   - Apply the microlink#48 workaround or our fix (risk 2 work below).
   - Check: DERP handshake, UDP echo 30/30, 1400-byte datagrams.
6. **Parity and decision.**
   - Run the bench on both builds; compare internal-RAM low-water and image
     size.
   - Then decide: make `idf-6.1` the main line, or keep both.

## Results on the device (2026-12-06)

Build under test: v6.1.1, esp_hosted 3.1.0 plus `eh259.patch`, PPA override
in ALWAYS mode, `CONFIG_LWIP_PPP_SUPPORT=y`. The user was remote for most of
it: no cold boots, no on-screen Wi-Fi checks.

- **Build:** clean; 22 warnings (18 LVGL 9.6 `lv_obj_*_flag` deprecations,
  2 `stringop-truncation`, 2 unused). Image 2,218,864 bytes, v0.1.0
  2,172,448.
- **Boot:** about ten warm resets over USB, all clean. Flashed over v0.1.0,
  the NVS data carried over: 2 saved networks, device name, MicroLink keys
  (same tailnet node).
- **Bench (two passes) against v0.1.0:**

  | Scenario | v6.1.1 | v0.1.0 |
  |---|---|---|
  | full frame, median | 49.9 / 49.4 ms | about 50 ms |
  | swipe | 18.0 / 18.2 frames/s | about 18 |
  | small update, p95 | 45.1 / 44.8 ms | about 45 ms |

- **Heap, same day, tailnet up:** internal free/minimum 110.4 / 92.7 KB on
  v6, 112.6 / 96.4 KB on a 5.5.3 build; largest block 40.9 KB on v6, 31.7 KB
  on 5.5.3.
- **Maze:** all three accelerometer axes track; flat reads z = -1.01 g as on
  v0.1.0. One session on the bench image, after its scripted swipes, lost an
  axis; not reproduced after a reset, cause unknown.
- **Risk 3 (Wi-Fi):** stock 3.1.0 reproduced #259 on the Tab5:
  `SDIO RX read (4608 bytes) exceeds staging target (1536 bytes)` at the
  first large streamed read (the tailnet MapResponse), then every RPC timed
  out every 10 s. The C6 console showed the slave still answering each RPC,
  its host-bound queue backing up and its heap falling. With `eh259.patch`:
  no stall, no RPC timeout. Isolation test PASS 2/2, NTP sync, RTC write.
- **Risk 2 (tailnet):** with the PPP workaround, no crash; DERP TLS OK (TLS
  1437 ms; v0.1.0 logs 1.2 to 2.8 s). UDP echo 120/120 including 1253- and
  1400-byte datagrams. Over DERP, single-frame echoes are slower than
  fragmented ones (medians 77 to 93 ms against 36 to 40 ms); a 5.5.3 build
  shows the same pattern the same evening (115 to 124 against 65 to 67 ms),
  so it is not a port regression.
- **ECDSA log noise:** IDF 6.1's PSA driver for the ECDSA peripheral logs
  `ECDSA peripheral not supported on this chip revision` four times per TLS
  handshake on rev v1.3, then the PSA core falls back to the built-in path
  (ECC accelerator). `sdkconfig.defaults` now turns
  `MBEDTLS_HARDWARE_ECDSA_VERIFY` off; verified on a clean rebuild: no
  error lines, DERP TLS 1501 ms, UDP echo 90/90, no RPC timeouts.
- **Risk 1 (PPA), `tests/ppa_stress`, 1000 copies per case:**
  - stock `<`: case 1 (90 degrees, 1280x6 RGB565, tail 1536 bits) stalls in
    10 of 10 runs, within 2 to 9 copies; the other 26 cases pass, ten other
    1536-bit tails included.
  - `<=`: case 1 passes 10 of 10 runs (10,000 copies); all 27 cases pass.
  - always: not run separately; it bypasses every multi-unit transfer, a
    superset of `<=` for these cases, and the firmware (which uses it) ran
    the bench and maze play without a stall.

Still to do: cold boots, the 1 h soak, the Wi-Fi screens (scan, switch,
forget), iperf, and the upstream reports.

## Risks, most likely first

1. **PPA SRM stall on 6.1.1** (esp-idf#19462, open, no PR). The DIG-734
   workaround tests `tail < FIFO depth`. A tail of exactly 1536 bits is not
   bypassed and can stall for good. v5.5.6 has the same check, so this is the
   leading suspect for v0.1.0's one freeze there (unconfirmed). Also open:
   esp-idf#19472 (PPA and 2D-DMA ISR code in flash makes the DPI panel drop
   frames; Espressif has the repro).
2. **MicroLink crashes on IDF 6.x** (microlink#48; same cause filed against
   ESP-IDF as esp-idf#19263, open). IDF 6 added a netif status block to
   `netif_callback_fn()` that casts `netif->state` of every lwIP netif to
   `esp_netif_t`. wireguard-lwip keeps its device there, so bringing the
   tunnel up panics. Workaround: `CONFIG_LWIP_PPP_SUPPORT=y`. Its DERP and
   control TLS also need testing against the pruned CA bundle.
3. **esp_hosted 3.1.0 host with the 1.4.1 slave stalls**
   (esp-hosted-mcu#259). A co-processor older than 2.12.0 sends no
   `SDIO_MODE` TLV, so the 3.1.0 host preallocates 1536-byte RX staging
   buffers. It then skips the first multi-frame read, and every RPC times
   out 10 to 20 s after boot. Our C6 is exactly that case: its boot log
   (2026-12-06) shows slave 1.4.1 in `SDIO_SLAVE_SEND_STREAM` mode.
   Espressif accepted the suggested fix on 2026-11-23; it is not in a
   release yet. Related open issues: #243
   (skipped reads stall RX), #240 (C6 wedged after TRANSPORT_FAILURE until
   a power cycle).
4. **GCC 15 / C23 / warnings as errors** in managed components
   (wireguard-lwip, MicroLink, LVGL). We may need per-component
   `-Wno-error=` as we do now for stringop-truncation.
5. **FreeRTOS in flash.** Checked against v6.1.1 on 2026-12-06: no change
   needed. `FREERTOS_PLACE_ISR_FUNCTIONS_INTO_FLASH` defaults to n, so the
   `...FromISR` calls in our callbacks (DPI vsync, PPA done, touch INT) stay
   in IRAM; and neither the DSI ISR (`LCD_DSI_ISR_CACHE_SAFE` n) nor the GPIO
   ISR service (flags 0) runs while the cache is disabled.
6. **Internal RAM.** PSA crypto and esp_hosted 3.x may cost more. v0.1.0's
   lowest free internal RAM was 62-110 KB.
7. **Silicon lifetime.** v1.3 is EOL. Watch future IDF releases for
   `ESP32P4_SELECTS_REV_LESS_V3` going away.

## Decisions (2026-12-06)

1. Layout: branch plus worktree.
2. C6: factory 1.4.1 for now.
3. Contributor agreement: signable personally (an open-source hobby
   project, done at home with no employer resources).
4. C6 adapter: a 3.3 V USB-UART adapter on J1 (pinout above).
5. Forks and posts: approved one at a time, on the exact text.

## Decisions for later

- `esp_lvgl_adapter` 0.8.0 supports 6.1, but `disp_pipe.c` matched or beat it
  on 5.5.6. Revisit only if small-update latency matters; the eager-repair
  idea is cheaper.
- Rebuild the DPI flip on v6.1's panel hooks (`esp_lcd_dpi_panel_register_hooks`)
  only if it simplifies `disp_pipe.c`.

## Sources

- ESP-IDF migration guides 6.0 and 6.1 (`docs/en/migration-guides/release-6.x`
  at tag v6.1.1). Release notes:
  https://github.com/espressif/esp-idf/releases/tag/v6.1.1
- esp_hosted 3.1.0 `docs/migration.md` (compatibility table, OTA), and the
  CHANGELOG for 3.0.2 (Tab5 preset) and 3.0.3 (IDF 6.1 fix).
- MicroLink v2.3.0 release notes; issues #42 and #48:
  https://github.com/CamM2325/microlink
- ESP-IDF issues #19462, #19472, #19263, #18574, #19226 and #19108;
  esp-hosted-mcu issues #259, #243 and #240.
- Component registry pages for m5stack_tab5, esp_lvgl_port,
  esp_lvgl_adapter, esp_wifi_remote, bmi270, esp_lcd_st7123,
  esp_codec_dev, esp_video and i2c_bus: https://components.espressif.com
- ESP32-P4 PCN202600801 v2: https://documentation.espressif.com/pcn202600801.pdf
