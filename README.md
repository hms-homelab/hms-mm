# hms-mm

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1.1-blue.svg?logo=espressif)](https://docs.espressif.com/projects/esp-idf/)

Dual ESP32-C3 proxy bridge for WiFi SD cards and Wellue O2Ring oximeters. The mule connects to your home WiFi and runs an HTTP server. When a client requests a file, the mule forwards the request to the miner over UART. The miner connects to the SD card's WiFi AP or O2Ring via BLE, fetches the data, and streams it back chunk by chunk.

Solves the "two WiFi networks" problem: WiFi SD cards create their own AP, so a single-radio device can't be on both the SD card's network and your home network simultaneously. Two ESP32-C3s, connected by UART, each handle one network. The miner also supports BLE connections to a Wellue O2Ring or O2Ring-S for oximetry data (SpO2, heart rate, stored session files).

For a ResMed AirSense 11 there is no card to read: in **AirSense 11 mode** the miner talks to the machine over its own Bluetooth link, and the mule streams the night to your hms-cpap as it happens.

## What to use it with

[hms-cpap](https://github.com/hms-homelab/hms-cpap) is the companion this was
built for. An ezShare card is invisible to your network because it is its own
access point; hms-mm puts it on your LAN over HTTP, and hms-cpap polls that
address to collect and parse the CPAP data. Set its `CPAP_SOURCE=ezshare` and
point `EZSHARE_BASE_URL` at the mule.

Anything that can speak HTTP works too — the mule answers `/dir` and
`/download` the way the card itself would.

With an AirSense 11 the direction flips: the mule connects to hms-cpap (5.8.0
or newer) and pushes the stream to it. See [AirSense 11 mode](#airsense-11-mode).

## The device page

Point a browser at the mule for status, the SD card, firmware updates, recent
logs and the maintenance actions. No app, no account, no cloud.

<img src="docs/img/device-page.png" alt="hms-mm device page" width="380">

## Architecture

```
WiFi SD Card AP       UART, newline JSON       Home Network
(192.168.4.1)            TX/RX crossed           (your router)
    |                                                 |
    v  WiFi                                     WiFi  v
+------------------+   GPIO 2/3 UART  +------------------+
|  Miner (ESP32-C3)|  <------------>  |  Mule (ESP32-C3) |
|                  |                  |                  |
|  Connects to SD  |  proxy_req -->   |  HTTP server :80 |
|  card WiFi on    |  <-- proxy_meta  |  Forwards /dir & |
|  demand, streams |  <-- proxy_chunk |  /download to    |
|  chunks back     |  chunk_ack -->   |  miner via UART  |
|                  |  o2ring_req -->  |                  |
|  Connects to     |  <-- o2ring_*   |  /o2ring/* API   |
|  O2Ring via BLE  |                  |                  |
+------------------+                  +------------------+
       ^                                    |
       |  BLE                               v  HTTP
  O2 Ring                             Browser / App
```

**Request flow:**

1. Client sends `GET /dir?dir=A:DATALOG` to the mule
2. Mule takes the link lock and sends `proxy_req` over UART
3. Miner connects to the ezShare WiFi on demand and fetches from the card
4. Miner sends `proxy_meta` (status, length), then `proxy_chunk` frames
5. Mule verifies each chunk, streams it to the HTTP client, and replies
   `chunk_ack`
6. Mule refuses to finalise the response unless the byte count matches the
   length the card promised

The miner joins the ezShare WiFi at boot and holds it, retrying in the
background if it drops; a request never waits for a join.

## AirSense 11 mode

An AirSense 11 is read over Bluetooth, so the miner needs no card and joins no
WiFi in this mode. The mule still serves its device page and API on your
network.

```
AirSense 11   BLE    Miner   UART: as11_*    Mule   ws://   hms-cpap
(therapy)  ------->         ------------->         ------>  :8894
                     one CDS1 block a       10 s blocks,
                     second                 held until acked
```

1. Turn on **AirSense 11 mode** on the device page, or
   `POST /api/config {"as11_enabled":true}`. The miner restarts into it.
2. Give the mule your hms-cpap: `POST /api/config
   {"hms_url":"192.168.1.10","hms_port":8894}`. The address is an IP or
   hostname only, no scheme or path; 8894 is hms-cpap's `sleep_bridge.port`.
3. Pair from hms-cpap. It sends the pairing request through the mule; the
   machine shows a code, which goes back through hms-cpap. Type it right away:
   the machine's window is under a minute.

From then on the miner looks for the machine and, while it is in therapy,
hands the mule one second of the stream at a time. The mule merges the seconds
into 10 s blocks and sends them to hms-cpap, holding up to 40 KB (about five
minutes) of blocks hms-cpap has not acknowledged and sending them again on
reconnect. An O2Ring, if you use one, is read every 30 s during therapy and
goes into the same blocks. The spool download and forgetting the machine are
also commands from hms-cpap.

Neither board gives up: a machine that is not advertising (off, out of range,
or held by another phone) is looked for again after 30 s, 60, 120, 240, then
every 5 min while the mode is on. hms-cpap that cannot be reached is retried
from 10 s, backing off to every 5 min.

The protocol on the hms-cpap side is in hms-cpap's
[`docs/MULE_LOCAL_STREAM.md`](https://github.com/hms-homelab/hms-cpap/blob/master/docs/MULE_LOCAL_STREAM.md).

## Install

Two boards, so two images. The quickest route needs nothing installed:

**[Web flasher: hms-homelab.github.io/hms-mm](https://hms-homelab.github.io/hms-mm/)** — Chrome or Edge on a desktop.

1. Plug the **mule** into its native USB port, pick "Mule" on the page, and flash.
2. Move the cable to the **miner**, pick "Miner", and flash.
3. Plug the mule back in and fill in the settings form: home WiFi, plus the SD card's
   own WiFi (`ez Share` / `88888888` on a stock ezShare). The page writes them down the
   USB cable into the mule's NVS; the mule passes the card credentials to the miner at
   the next boot.
4. The mule joins your network and serves the card at `http://cpapdash.local/`.

Nothing typed there leaves the machine — it goes over the USB cable, not to a server.
The settings step needs mule firmware 1.0.1 or newer; the `MM-Setup-XXXX` portal is
unchanged and still works for anything older, see
[Configure WiFi](#4-configure-wifi-captive-portal-or-usb).

To install by hand from a [release](https://github.com/hms-homelab/hms-mm/releases)
instead — the merged image covers bootloader, partition table and app at once:

```bash
esptool.py --chip esp32c3 write_flash 0x0 mule-<version>-merged.bin
esptool.py --chip esp32c3 write_flash 0x0 miner-<version>-merged.bin
```

## Setup

### 1. Install ESP-IDF

Requires [ESP-IDF v6.1.1](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c3/get-started/).
5.x no longer builds it.

```bash
. ~/esp/esp-idf-v6.1.1/export.sh
```

If another ESP-IDF is already in your shell, `export.sh` keeps that
`IDF_PATH` and its Python environment. Open a fresh shell, or set
`IDF_PATH` to the 6.1.1 tree before sourcing it, and check with
`idf.py --version`.

### 2. Wire UART

Connect miner and mule with 2 signal wires + ground. Both boards use the same
pins (TX = GPIO2, RX = GPIO3); cross them so each board's TX reaches the other's RX:

| Miner | Mule | Signal |
|-------|------|--------|
| GPIO 3 (RX) | GPIO 2 (TX) | Mule TX -> Miner RX |
| GPIO 2 (TX) | GPIO 3 (RX) | Miner TX -> Mule RX |
| GND | GND | Common ground |
| 3V3 | 3V3 | Shared power rail (power either board) |

Tie the two 3V3 pins together and you can power the whole bridge from a single
USB-C on either board. GPIO2 is a strapping pin, but it is always the TX line
(which idles high), so it stays boot-safe. Prefer the
[3D-printed board](hardware/3d-pcb/) below, which does the TX/RX crossover and the
3V3/GND rails for you in copper.

> **If you have built this before, delete `sdkconfig` first.** ESP-IDF only reads
> `sdkconfig.defaults` when `sdkconfig` does not already exist, so an existing
> build directory silently ignores new defaults. That is not cosmetic here: it
> is how OTA rollback protection came to be switched off on a board whose
> firmware reported it as enabled. Verify after building:
>
> ```bash
> grep CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE mule/sdkconfig miner/sdkconfig
> ```

### 3. Build and Flash

```bash
# Flash miner
cd miner
idf.py set-target esp32c3
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash

# Flash mule (separate USB port)
cd ../mule
idf.py set-target esp32c3
idf.py build
idf.py -p /dev/cu.usbmodemYYYY flash
```

**Boards.** The chip is the build target, and the board follows from it
(`idf.py menuconfig` → *hms-mm board*):

| Target | Board | UART (TX / RX) | WiFi TX power |
|---|---|---|---|
| `esp32c3` | ESP32-C3 SuperMini | mule 2 / 3, miner 2 / 3 (crossed by the tape board) | 11 dBm, for its antenna |
| `esp32s3` | M5Stack AtomS3 | mule 2 / 1, miner 1 / 2 | 20 dBm, the radio default |

Build both boards of a pair for the same target. Releases publish both: the
AtomS3 images carry `-atom-s3` in their names, and the web flasher picks the
right one for the chip it finds. AtomS3 support started from a patch by
@ghulands (issue #2).

### 4. Configure WiFi (Captive Portal or USB)

The [web flasher](#install) does this over USB and is the easier route. The captive
portal below is the fallback, and the only route for a mule on firmware older than
1.0.1.


<img src="docs/img/setup-portal.png" alt="hms-mm setup portal" width="300">


On first boot (or after `idf.py erase-flash`), the mule creates an open WiFi AP:

**AP name:** `MM-Setup-XXXX` (last 4 chars of device serial)

1. Connect to the AP from your phone or laptop
2. A setup page opens automatically (or go to `http://192.168.4.1`)
3. Enter your **home WiFi** credentials (SSID + password)
4. Enter the **SD card WiFi** credentials (e.g. `ez Share` / `88888888` for ezShare cards)
5. Save

On save:
- Mule stores home WiFi credentials in NVS
- Mule sends SD card WiFi credentials to miner over UART
- Miner stores SD card credentials in NVS
- Both devices reboot with the new credentials

Credentials persist across reboots. To re-enter setup, use **Reset Wi-Fi** on the
device page (or `POST /api/reset`), which keeps the card settings. `idf.py
erase-flash` also works and forgets everything.

### 5. Test

```bash
# Check mule is up
curl "http://<MULE_IP>/api/status"
# {"serial":"MM-4F2A","fw":"2026.0.6","miner_fw":"2026.0.6","wifi":true,...}

# List root directory
curl "http://<MULE_IP>/dir?dir=A:"

# List DATALOG subdirectory
curl "http://<MULE_IP>/dir?dir=A:DATALOG"

# List files in a date folder
curl "http://<MULE_IP>/dir?dir=A:DATALOG%5C20260329"

# Download a file
curl "http://<MULE_IP>/download?file=DATALOG%5C20260329%5Cfile.edf" -o file.edf

# Download with Range (partial content)
curl -H "Range: bytes=1024-" "http://<MULE_IP>/download?file=STR.EDF" -o str_partial.edf
```

## HTTP API

Everything is served from one HTTP server on port 80. Point a browser at the
mule's address for a device page with status, the SD card links, the O2 Ring
switch, recent logs and the maintenance actions.

### Device and control

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/` | GET | Device page |
| `/api/status` | GET | JSON device status (below) |
| `/api/logs?n=120` | GET | Recent log lines as plain text. `n` tails the last N lines. |
| `/api/reboot` | POST | Restart. Body `{"target":"mule"\|"miner"\|"both"}`, default `mule`. Config is kept. |
| `/api/reset` | POST | Forget the home WiFi and return to the setup portal. Resets the miner too. The ezShare credentials and the serial are kept. |
| `/api/config` | POST | `{"wifi_ssid","wifi_pass","ez_ssid","ez_pass"}` to write credentials, or `{"o2_enabled":bool}` on its own to toggle the O2 Ring without touching anything else. `{"hms_url","hms_port"}` sets where the AirSense 11 stream goes, and `{"as11_enabled":bool}` switches the miner in or out of AirSense 11 mode (it restarts; the mule does not). |

### Firmware update

<img src="docs/img/firmware-page.png" alt="hms-mm firmware page" width="300">

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/api/update` | GET | Update page |
| `/api/ota` | POST | `{"target":"mule"\|"miner","url":"..."}`. The device fetches and installs it, so the address must be reachable **from the device**. Returns `202`; follow progress in `/api/status`. |
| `/api/update/mule` · `/api/update/miner` | POST | Raw `.bin` in the body. Needs no network at all. |
| `/api/cancel_update` | POST | Abandon a URL pull in progress |

Nothing polls for updates. The device contacts a server only when you hand it a
URL. `https://` is verified against the bundled root certificates, because this
installs executable code; `http://` from a NAS or a laptop skips TLS and is the
lighter path on a LAN.

While an update runs, every route that drives the miner or changes
configuration answers `503` with `Retry-After`. `/api/status`, `/api/logs` and
`/api/cancel_update` stay available, since those are how you watch an update
and how you stop one.

### ezShare SD card

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/dir?dir=A:path` | GET | HTML directory listing (proxied from the card) |
| `/download?file=path` | GET | Raw file download, supports `Range` header |

**`/api/status` response:**
```json
{"serial":"MM-4F2A","fw":"2026.0.6","miner_fw":"2026.0.6","state":"proxy",
 "wifi":true,"uptime":"01:23:45","rssi":-58,"free_heap":54321,
 "largest_block":18000,"min_free":41000,"o2_enabled":false,
 "as11":{"mode":false,"streaming":false,"hms_url":"","hms_port":8894,
         "connected":false,"blocks_sent":0,"blocks_acked":0,"blocks_held":0,
         "seconds_dropped":0},
 "ezshare":{"assoc":false,"rssi":0,"reason":201,"age_s":42}}
```

`as11` is the [AirSense 11 mode](#airsense-11-mode): `mode` is the miner's
mode, `streaming` that the machine is in therapy and sending, `connected` that
hms-cpap took the mule's hello, and `blocks_held` the blocks waiting for
hms-cpap's acknowledgement.

`fw` and `miner_fw` can legitimately differ: the two boards version
independently. `largest_block` is the largest contiguous free block and matters
more than `free_heap` on a C3, where an allocation fails from fragmentation
long before memory actually runs out. The `ezshare` object is the miner's view
of the card from its last reported error, and is absent until something has
failed, so it answers "why did that request fail" rather than acting as a live
probe.

**`/download` Range support:**
```
GET /download?file=STR.EDF HTTP/1.1
Range: bytes=1024-2047

HTTP/1.1 206 Partial Content
Content-Range: bytes 1024-2047/75264
Accept-Ranges: bytes
```

### O2Ring Oximetry (BLE)

The miner connects to a Wellue O2Ring via BLE. The ring must be in standby mode (off-wrist) for file operations. Live readings require the ring to be on-finger and recording.

The **O2Ring-S** (T8520, advertising as `S8-AW` or `T8520`) speaks a different protocol and works through the same routes. Its files are `<YYYYMMDDhhmmss>.o2s` instead of `.vld`, and a download that loses the link resumes where it stopped.

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/o2ring/status` | GET | BLE connection state + device info |
| `/o2ring/files` | GET | List stored .vld session files on the ring |
| `/o2ring/files?name=FILE.vld` | GET | Download a .vld file from the ring |
| `/o2ring/live` | GET | Live SpO2/HR reading (ring must be on-finger) |

**`/o2ring/status` response:**
```json
{"connected":true,"model":"O2Ring","serial":"20243041276","battery":74,"file_count":2}
```

**`/o2ring/files` response:**
```json
{"files":["20260412065307.vld","20260413231500.vld"],"battery":74}
```

**`/o2ring/live` response:**
```json
{"spo2":97,"hr":62,"motion":5,"vibration":0,"valid":true}
```

**`/o2ring/files?name=...` response:** Binary `.vld` file download (`application/octet-stream`). Typical size: 30-50 KB per 8-hour session. Download time: ~15-30 seconds over BLE.

WiFi and BLE share the ESP32-C3 radio. The ring's link is held beside the ezShare link, and the miner drops the ring's stack before every card transfer and after three minutes without a ring request, so the card always has the heap it needs.

## UART Protocol

Newline-delimited JSON, one frame per line, so the link stays readable in a
serial monitor. Both boards must run the same baud (`UART_BAUD_RATE`).

| Message | Direction | Purpose |
|---|---|---|
| `proxy_req` | mule -> miner | Fetch an ezShare path. Carries `id`, `path`, and `rs`/`re` for Range |
| `proxy_meta` | miner -> mule | HTTP status and length, once, before the chunks |
| `proxy_chunk` | miner -> mule | Base64 data with `seq`, a CRC32 `c` of the decoded bytes, and `last` |
| `chunk_ack` | mule -> miner | Releases the miner to send the next chunk |
| `proxy_abort` | mule -> miner | Client disconnected; stop streaming |
| `error` | miner -> mule | Failure, plus `assoc`/`rssi`/`reason` for the ezShare link |
| `set_config` / `config_ack` | both | Push ezShare credentials; the ack reports whether they changed |
| `version_req` / `version_resp` | both | Miner firmware version |
| `reboot` / `reset` / `ack` | mule -> miner | Restart, or erase config and restart |
| `o2_state_req` / `o2_state_resp` / `o2_set_enabled` | both | Read or set the O2Ring BLE gate |
| `o2ring_req` | mule -> miner | `status`, `files`, `live` or `download` |
| `o2ring_status` / `o2ring_files` / `o2ring_live` | miner -> mule | Replies to the above; downloads reuse `proxy_meta` + `proxy_chunk` |
| `ota_begin` / `ota_chunk` / `ota_finish` | mule -> miner | Firmware image, acknowledged per chunk |
| `set_config {as11_enabled}` | mule -> miner | AirSense 11 mode on or off; the miner restarts into it |
| `as11_req` | mule -> miner | `op`: `state`, `pair_start`, `pair_confirm` (with `code`), `pair_cancel`, `download` (`spool`, `from`) or `forget` (`keys`) |
| `as11_resp` | miner -> mule | The answer to an `as11_req`: `req_id`, `op`, `ok`, `rc`, `result`, `error` |
| `as11_state` | miner -> mule | Mode, pairing and stream state, on a change and when asked |
| `as11_second` | miner -> mule | One second of the stream as a base64 CDS1 block, unasked |
| `as11_event` | miner -> mule | An event the machine scored, unasked |
| `as11_data` | miner -> mule | A spool download's bytes, in order, with `seq`, a CRC32 `c` and `last` |

Every frame carries the `id` of the request it belongs to; frames for another
`id` are ignored. The exact field names are in `mule/main/file_server.c` and
`miner/main/scanner_task.c`, and for the `as11_*` frames in
`miner/main/as11_task.h` and `mule/main/hms_link.c`.

## Credential Priority

| Priority | Source | How to set |
|----------|--------|------------|
| 1 | NVS (runtime) | Web flasher settings form (USB) or captive portal setup form |
| 2 | config.h (compile-time) | Edit source and rebuild |

NVS credentials override compile-time defaults.

## Project Structure

```
hms-mm/
  miner/                    # ESP32-C3 #1 (SD card WiFi, or the AirSense 11 over BLE; O2Ring BLE)
    main/
      main.c                # Boot, init, status loop
      scanner_task.c/h      # UART handler: proxy_req, o2ring_req, as11_req, set_config
      uart_handler.c/h      # UART JSON TX/RX
      wifi_manager.c/h      # WiFi STA (joins the SD card AP and holds it)
      ezshare_client.c/h    # HTTP client for SD card with chunked streaming callback
      ez_retry.c/h          # The ezShare join retry schedule
      backoff.c/h           # Exponential retry delay with a ceiling
      ble_stack.c/h         # One NimBLE stack shared by the ring and the machine
      o2ring_ble_nimble.c   # O2Ring BLE client (Viatom), and the O2Ring-S (OxyII)
      oxyii_proto.c/h       # O2Ring-S frames, session and replies (host-tested)
      as11_task.c/h         # AirSense 11 mode: the stream, pairing, pulls, forget
      as11_ble.c/h          # AirSense 11 Bluetooth client
      as11_fig.c/h          # Its framing and session crypto (host-tested)
      as11_srp.c/h          # SRP-6a pairing
      as11_stream.c/h       # One second of the stream as a CDS1 block
      as11_pick.c/h         # Which machine to talk to (host-tested)
      as11_pull.c/h         # Spool pull pacing (host-tested)
      nvs_config.c/h        # NVS storage for SD card WiFi credentials
      config.h              # Pin assignments, timeouts, defaults
    test/host/              # Host tests for the pure modules
    partitions.csv
  mule/                     # ESP32-C3 #2 (connects to home WiFi)
    main/
      main.c                # Boot flow: NVS -> config.h -> captive portal
      mule_task.c/h         # Sends ezShare config to miner at boot
      uart_handler.c/h      # UART JSON TX/RX
      wifi_manager.c/h      # WiFi STA (connects to home network)
      captive_portal.c/h    # AP mode WiFi setup with DNS hijack
      serial_config.c/h     # USB provisioning listener, for the web flasher
      file_server.c/h       # HTTP proxy server + O2Ring endpoints
      control_server.c/h    # Device page and /api/*
      miner_link.c/h        # Control exchanges with the miner (version, mode, reboot)
      hms_link.c/h          # AirSense 11 stream to hms-cpap over ws://
      as11_block.c/h        # Merges one-second CDS1 blocks into 10 s blocks (host-tested)
      backoff.c/h           # Exponential retry delay with a ceiling
      nvs_config.c/h        # NVS storage for WiFi + SD card credentials, hms-cpap target
      config.h              # Pin assignments, timeouts, defaults
    test/host/              # Host test for as11_block
    partitions.csv
  docs/flasher/index.html   # The web flasher page (published to GitHub Pages)
  .github/
    workflows/
      release.yml           # Tag -> build -> release -> republish the flasher
      pages.yml             # Publishes the flasher against a release's assets
    scripts/
      build_flasher_manifests.py  # ESP Web Tools manifests, verified after writing
      test_flasher.py             # Drives the page against a fake serial mule
```

## USB Provisioning Protocol

What the web flasher speaks to the mule (`mule/main/serial_config.c`). Newline-delimited
JSON over the mule's USB Serial/JTAG port. Every reply is one line prefixed `HMSMM `,
because `ESP_LOG` output shares this port and the next line to arrive is usually a log
line, not the answer.

```json
{"cmd":"ping"}
HMSMM {"ok":true,"role":"mule","fw":"1.0.1","serial":"MM-1A2B","wifi":false,"ezshare":false}

{"cmd":"provision","ssid":"my-house","pass":"...","ez_ssid":"ez Share","ez_pass":"88888888"}
HMSMM {"ok":true,"restarting":true}
```

`ping` exists so a client can tell a mule from a miner before writing credentials to the
wrong board. `provision` stores the credentials and restarts; the miner gets its copy of
the SD card credentials from `mule_task` at the next boot, which is what makes the restart
part of provisioning rather than a convenience.

## Releases and the Web Flasher

The flasher at <https://hms-homelab.github.io/hms-mm/> serves whatever the newest release
contains: `pages.yml` copies that release's merged images onto the Pages site and writes
an ESP Web Tools manifest for each. The images are copied rather than linked because
GitHub serves release assets with no `Access-Control-Allow-Origin` header, so a browser
cannot fetch them from the Pages origin.

`release.yml` calls `pages.yml` explicitly at the end of a release. That call is not
decoration: a release created with `GITHUB_TOKEN` raises no `release` event, so
`pages.yml`'s own `on: release` trigger never fires for our own releases.

Because the boards version independently, the flasher matches assets by shape
(`mule-*-merged.bin`) and reads each version off the filename, so a release tagged for one
board still publishes the other at its own version.

To check the page without hardware, stage a site and run the browser test — the header of
`.github/scripts/test_flasher.py` has the commands.

### Boot test

`release.yml` boots both merged images on an emulated ESP32-C3 before publishing, and
fails the release unless each one reaches its own `app_main`:

```bash
python3 $IDF_PATH/tools/idf_tools.py install qemu-riscv32   # once
python3 .github/scripts/qemu_boot_test.py mule  mule/build/merged.bin
python3 .github/scripts/qemu_boot_test.py miner miner/build/merged.bin
```

A stock image under QEMU hangs before `app_main`, last line `eFuse: calibration efuse
version does not match`. That warning is the cause: with no calibration in eFuse,
`adc2_init_code_calibration()` — a global constructor, so it runs before `main_task` —
self-calibrates the ADC by polling a SAR ADC flag QEMU never raises, and spins forever.
The script supplies an eFuse image with `BLK_VERSION_MAJOR=1` so the firmware takes the
read-from-eFuse path instead. The firmware is not modified for this; the blob stands in
for calibration data real silicon ships with.

## 3D-Printed Board

There is a 3D-printed "tape PCB" for this project in [`hardware/3d-pcb/`](hardware/3d-pcb/):
a single-layer printed substrate where copper foil tape laid into grooves becomes the
traces, no fab. Two ESP32-C3 SuperMini pockets sized from the real footprint, the two UART
signals routed as parallel non-crossing diagonals across the gap, GND and a shared 3V3 rail
looped back through the interior, and both SuperMinis flush to the edges so each USB-C
overhangs and a cable plugs straight in. Power the whole bridge from either USB-C.

- `hms-mm-uart-tape-board.scad` (OpenSCAD source; set `part` to "board", "lid", or "both")
- `hms-mm-uart-tape-board.stl` (the substrate, ready to print)
- `hms-mm-uart-tape-lid.stl` (snap-on lid with a USB-C window per port)

Print it in something tougher than PLA if you want to sand the copper back flush. The full
story of the technique, and how this whole thing started as an ugly copper-tape prototype,
is written up here: [My very first ugly working prototype (with a 3D printed PCB)](https://www.cpapdash.com/blog/ugly-prototype-3d-printed-pcb).

## License

MIT
