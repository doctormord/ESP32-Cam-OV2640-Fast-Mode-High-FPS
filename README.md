# ESP32-CAM OV2640 Fast Mode — SteadyCam

Firmware for the **AI-Thinker ESP32-CAM** (OV2640) that delivers a **frame rate locked to the sensor clock**: 30.00 fps means one frame every 33.3 ms, with less than 0.05 ms of jitter at the source. On top of that it streams **2× more frames at high JPEG quality** than the classic `esp32-cam-webserver`, thanks to a fast pixel-clock mode that stops the camera from drowning out its own Wi-Fi.

It runs as a stand-alone access point with a web viewer that plays frames back by their capture timestamp, so Wi-Fi hiccups don't show up as stutter. A raw MJPEG stream with per-frame sequence numbers and timestamps is available for your own tools.

Written in C++ with PlatformIO on Arduino core 3.3.7 / ESP-IDF 5.5. The framework is rebuilt with tuned Wi-Fi, TCP and bus settings, and the camera driver is built from source.

<p align="center">
  <img src="images/desktop-view.png" alt="Web viewer on desktop: live image, timing statistics and the clock settings" width="68%">
  &nbsp;
  <img src="images/phone-view.png" alt="Web viewer on a phone" width="26%">
</p>

---

## Contents

- [Highlights](#highlights)
- [Benchmarks against easytarget esp32-cam-webserver](#benchmarks-against-easytarget-esp32-cam-webserver)
- [How it works](#how-it-works)
- [The web interface](#the-web-interface)
- [Settings reference](#settings-reference)
- [HTTP API](#http-api)
- [Flashing the release binaries](#flashing-the-release-binaries)
- [Building from source](#building-from-source)
- [More measurements](#more-measurements)
- [Troubleshooting](#troubleshooting)
- [Project layout](#project-layout)
- [Credits and license](#credits)

---

## Highlights

- **Sensor-locked frame rate.** Frames are scheduled on the camera's own capture timestamps, not on a software delay. If the target divides the sensor rate (30, 15, 10, 7.5 … fps at 24 MHz), every k-th sensor frame is published. There is no drift and practically no jitter (σ 0.02–0.04 ms).
- **Fast pixel clock.** The OV2640 normally sends each JPEG at 1/8 of its internal clock. While it sends, the ESP32's Wi-Fi slows down. SteadyCam shortens that burst (divider 4 instead of 8). The result: **SVGA at JPEG quality 4 streams at 25–29 fps instead of 20–23**.
- **High-speed mode.** The OV2640's internal clock doubler gives **SVGA (800×600) at 42 fps** and QVGA/CIF up to **84 fps**, delivered in full to a browser over normal Wi-Fi.
- **Auto XCLK.** Picks a sensor clock that divides exactly into your target fps *and* was measured not to disturb Wi-Fi. Example: 18 fps → 14.4 MHz, σ 0.03 ms.
- **Photographic exposure and ISO controls**, calibrated to the sensor's real line time and gain registers.
- **Viewer with playout buffer.** It plays frames at capture time plus an adaptive delay, and shows capture/display interval, network jitter and lost frames live.
- **Raw stream with metadata.** `X-Seq` and `X-Timestamp` (capture time in µs) on every frame. When Wi-Fi can't keep up, frames are dropped and counted instead of piling up delay.
- **Over-the-air updates**, a Wi-Fi rescue by power-cycling three times, and a camera init that recovers a hung sensor by itself.
- **Diagnostics built in.** Register access, Wi-Fi TX statistics, per-task CPU load, and throughput tests over TCP and UDP.

---

## Benchmarks against easytarget esp32-cam-webserver

The comparison point is [easytarget/esp32-cam-webserver](https://github.com/easytarget/esp32-cam-webserver) **v4.0**, the popular extended CameraWebServer, built from source with Arduino core 2.0.9 (the same build this board ran in 2023). Its only change was being set up as an access point; everything else was left at its defaults.

Both firmwares ran on the **same board, same spot, same scene**, one after the other, with a PC 1 m away connected directly to the access point (channel 6, HT40). Each value is a 16 s stream measured on the PC with [`tools/fwcompare.py`](tools/fwcompare.py). *Jitter* is the standard deviation of the time between frames as they arrive at the PC, so it includes Wi-Fi.

| Setting | easytarget v4.0 | SteadyCam |
|---|---|---|
| Out of the box, HVGA 480×320, q12 | 10.0 fps (XCLK 8 MHz), jitter 44 ms | **30.0 fps**, jitter **1.8 ms** |
| HVGA q12, XCLK 24 MHz, target 30 fps | 26.8 fps, jitter 33 ms, gaps up to 189 ms | **30.0 fps**, jitter **2.3 ms**, max gap 57 ms |
| HVGA q12, XCLK 24 MHz, target 15 fps | 15.1 fps, jitter 33 ms | **15.0 fps**, jitter **1.4 ms** |
| SVGA 800×600 q12, maximum | 21.5 fps, jitter 18 ms | **30.0 fps**, jitter 3.0 ms |
| SVGA q4 (~50 kB/frame), maximum | 10.4 fps, 4.3 Mbit/s | **22–24 fps, 9.0 Mbit/s** |
| SVGA q4, target 15 fps | 11.0 fps | **14.9 fps** |

What the numbers mean:

- **Throughput.** At small frames both reach the sensor rate. From SVGA on, SteadyCam keeps 30 fps where easytarget drops to 21.5. At JPEG quality 4 it moves more than twice the data. That comes from the fast pixel clock, the tuned framework, and its own stream server (easytarget streams through `esp_http_server` with chunked encoding).
- **Steadiness.** easytarget limits the rate with a minimum wait per frame, so frames snap to the sensor's 33 ms grid irregularly (alternating 33 and 67 ms, jitter 30+ ms). SteadyCam schedules on the sensor timestamps: 1–3 ms jitter at the PC, and 0.02–0.04 ms at the camera.
- **Targets that don't divide the sensor rate**, such as 20 fps from a 30 fps sensor, alternate between 33 and 67 ms in both firmwares (SteadyCam 17 ms jitter, easytarget 31 ms). An exact 20 fps would need XCLK 16 MHz, which disturbs Wi-Fi on this board, so Auto XCLK stays at 24 MHz there.
- **SVGA q4 is Wi-Fi-bound.** SteadyCam then skips frames deliberately (counted via `X-Seq`) instead of letting latency grow, so jitter rises to 8–12 ms.

### The fast pixel clock, measured

Raw TCP throughput test (`:81/blast`) while the camera runs SVGA q4 (~39 kB per frame), channel 6 HT40:

| State | Mbit/s |
|---|---|
| Camera running, default pixel clock divider 8 | 8.2–8.8 |
| Capture paused, driver and DMA still running | 8.8 |
| Driver off, sensor still clocked and sending | 8.8 |
| Sensor in standby, clock still running | 26.2 |
| Pixel clock divider 8 → 6 → 4 → 3 | 8.2 → 10.3 → 13.2 → 14.4 |
| Sensor clock halved (CLKRC = 1, 15 fps) | 7.4 |

The ESP32's CPU is not the bottleneck (50–90 % idle in all cases), and neither is the XCLK line. The Wi-Fi slows down for as long as the sensor is **pushing JPEG data over the ribbon cable**. Bigger frames keep the bus busy for more of each frame time. Halving the sensor clock stretches frame and transfer alike, so it doesn't help. A faster pixel clock shortens the burst.

No packets are lost (0 % TX failures). The radio just waits longer for a clear channel, with many more 1–20 ms gaps between packets. You can watch this with `:81/air`.

In the real stream (TCP, 20 s each, 10 decoded test frames per setting, all intact):

| SVGA | Divider 8 (driver default) | Divider 4 (SteadyCam) |
|---|---|---|
| q4 | 20.3 fps, 7.2 Mbit/s | **25.7 fps, 9.1 Mbit/s** |
| q5 | 27.3 fps | 27.2–29.5 fps |
| q6 | — | **29.9 fps** |

Limits found: divider 3 is unreliable (0–6 of 6 frames corrupt), 2 loses frames, while 4, 5 and 6 are always clean. In high-speed mode (internal 33.6 MHz) divider 4 corrupts every frame and 6 is clean. The firmware uses an even divider of at least 4 with *internal clock ÷ divider ≤ 6 MHz*. Other things tried without any gain: output drive strength, fixed PHY rate, 2-byte DMA (corrupts frames at the fast clock), frame buffers in internal RAM, bigger DMA buffers, task priorities.

---

## How it works

### Frames scheduled on the sensor clock

The OV2640 runs freely on XCLK, which the ESP32 derives from its crystal. The sensor rate is **1.25 × XCLK** for HVGA–SVGA and **2.5 × XCLK** for CIF and smaller (24 MHz → 30 or 60 fps). The capture task always grabs the latest frame (`CAMERA_GRAB_LATEST`, two frame buffers in PSRAM) and keeps an absolute schedule based on the driver's capture timestamps:

- **The target divides the sensor rate:** exactly every k-th sensor frame is published. There's no accumulated error, because the schedule is anchored to the sensor and not to a timer.
- **It doesn't:** frames are rounded to the nearest sensor frame on a fixed schedule. The average rate is exact, but the intervals alternate (33/67 ms at 20 fps).

Each published frame carries its sequence number and capture timestamp. The viewer estimates the clock offset from the least-delayed frame of the last 5 s, then plays each frame at *capture time + offset + buffer*. The buffer grows when frames arrive late and shrinks slowly when the link is calm.

### Fast pixel clock

The camera driver programs the DSP's pixel clock divider (`R_DVP_SP`, register 0xD3) to 8 for JPEG and resets it on every resolution change. SteadyCam rewrites it after every change of resolution, quality, XCLK or high-speed mode, using the rule from the measurements above. UXGA keeps the driver's value.

### High-speed mode

The OV2640 has an internal clock doubler (`CLKRC` 0x11 bit 7) that the driver leaves off. It doubles the sensor rate up to an internal clock of about 35 MHz; above that the image gets striped. With the doubler on, SteadyCam caps XCLK at 17.6 MHz and computes exposure with the doubled rate. Cleanly measured at CIF/QVGA: 14.4 MHz × 2 = 72 fps, 15 × 2 = 75, **16.8 × 2 = 84 fps**. A smaller sensor window (VSTART/VSTOP) does *not* raise the frame rate on the OV2640.

It also lifts the 30 fps ceiling of the larger resolutions. Measured on the same board with the LED as light (q12, 12 s stream to the PC, ping running alongside):

| Setting | Sensor | Arrived at PC | Lost | Ping avg / max | Image |
|---|---|---|---|---|---|
| SVGA, 24 MHz, no doubler | 30.0 fps | 30.0 fps | 0 | 4.5 / 15 ms | clean |
| **SVGA, 17.6 MHz × 2** (`hs=1`) | **41.7 fps** | **41.6 fps** | **0** | 7.9 / 28 ms | **clean** |
| SVGA, 20 MHz × 2 | 27.7 fps | 27.2 fps | 7 | 51 / 205 ms | clean |
| SVGA, 24 MHz × 2 | (60 fps) | — | — | — | garbage |
| QVGA, 16.8 MHz × 2 (`hs=1`) | 84.0 fps | 84.0 fps | 0 | 4.1 / 9 ms | clean |
| QVGA, 20 MHz × 2 | 58.7 fps | 59.0 fps | 0 | 8.1 / 29 ms | clean |
| QVGA, 24 MHz × 2 | (120 fps) | — | — | — | black/broken |

For SVGA at 42 fps: turn on high-speed mode, set XCLK to 17.6 MHz and a target of 42 fps or more. At q12 that's about 14 kB per frame and under 5 Mbit/s.

Projects such as [esp32-cam-fpv](https://github.com/jeanlemotan/esp32-cam-fpv) run the doubler at 20 MHz (40 MHz internal) and report 34–44 fps at SVGA and over 90 fps at CIF. They send raw 802.11 packets to a Raspberry Pi in monitor mode. On this board 20 MHz × 2 was slower, not faster, and disturbed Wi-Fi, and 24 MHz × 2 ruins the image. 17.6 MHz is the highest clean setting found here. Other OV2640 modules may tolerate more.

For throughput alone the doubler gains nothing: 12 MHz × 2 behaves exactly like 24 MHz.

### Tuned framework

The default build (`esp32cam_idf5`) rebuilds the Arduino framework libraries with `custom_sdkconfig`:

- 32 kB TCP send buffer and window (stock: 5744 bytes)
- A-MPDU TX window 32
- Wi-Fi/lwIP IRAM optimisations
- Wi-Fi and TCP/IP pinned to core 1, camera and capture on core 0
- Flash and PSRAM at 80 MHz (they share one SPI bus on the ESP32)

| Stream (PC 1 m away) | Stock framework | `esp32cam_idf5` |
|---|---|---|
| CIF 84 fps (high-speed), q12, 13 kB | 33 fps, 3.2 Mbit/s | 57–66 fps, 6–6.7 Mbit/s |
| CIF 84 fps (high-speed), q30, 7.5 kB | 65 fps | **83.7 fps** |
| HVGA 30 fps, q6, 21 kB | 25.7 fps | 29.5–29.9 fps |
| SVGA 30 fps, q8, 47 kB | 8 fps, 3 Mbit/s | 12–14 fps, 4.3–5.1 Mbit/s |

*(Measured before the fast pixel clock existed; the last row is much better now.)*

### Camera driver from source

[`lib/esp32-camera-steady`](lib/esp32-camera-steady) is Espressif's esp32-camera at commit `fb7b85b` (the version inside Arduino core 3.3.7), reduced to OV2640/ESP32. It adds tunable JPEG DMA buffers, camera task priority and an optional 2-byte DMA mode, all reachable through `/reinit`. The defaults equal the original.

---

## The web interface

Open `http://192.168.4.1/` after joining the camera's access point.

<p align="center">
  <img src="images/desktop-full.png" alt="Full web interface on desktop" width="70%">
  &nbsp;
  <img src="images/phone-full.png" alt="Full web interface on a phone" width="24%">
</p>

The status card at the top updates live:

| Field | Meaning |
|---|---|
| Frame rate (target / actual) | Configured target fps and what the camera actually publishes |
| Sensor rate | Frames per second the OV2640 produces (follows XCLK and high-speed mode) |
| Capture interval Ø ± σ | Interval between published frames by capture timestamp, so jitter at the source |
| Display interval Ø ± σ | Interval between frames drawn in the browser |
| Network jitter σ | Spread of the transport delay over Wi-Fi |
| Buffer | Current playout delay and frames waiting |
| Lost / late frames | Frames skipped by the camera (sequence gaps) / frames that arrived after their playout time |
| Frame size | Size of the last JPEG |
| Exposure / ISO (actual) | Values read back from the sensor registers |
| Temperature | ESP32 die temperature |

Below are the cards **Timing**, **Image** and **Wi-Fi**, described in the next section. Settings apply immediately; **Save settings** stores them in flash.

---

## Settings reference

All settings are available in the web interface and through `GET /control?var=<name>&val=<value>`. `GET /save` stores the current values; they are reloaded at boot.

### Timing

| UI | `var` | Values | Notes |
|---|---|---|---|
| Target fps | `fps` | 0.5–240 | The chips below the field list the exactly steady values (sensor rate ÷ 1…10). |
| XCLK selection | `xclk_auto` | 0 manual · 1 automatic · 2 automatic incl. overclocking | Automatic picks a Wi-Fi-clean clock that divides exactly into the target (8/12/14.4/24 MHz; with overclocking also 26/28.76/30.03), otherwise 24 MHz. |
| High-speed (sensor clock ×2) | `hs` | 0 / 1 | Doubles the sensor rate (SVGA up to 42 fps, QVGA/CIF up to 84 fps). XCLK is capped at 17.6 MHz. Above ~60 fps use JPEG quality 25–30. |
| Fast pixel clock | `pclkfast` | 0 / **1** | On by default. `/status` shows the divider in use as `pclk_div`. |
| Sensor clock XCLK | `xclk` / `xclk_khz` | 6–32 MHz / kHz | Values marked ⚠ (10, 16, 20 MHz) disturbed Wi-Fi badly on the test boards. Above 24 MHz the sensor is overclocked beyond its spec. |
| Buffer (ms) | — | 20–2000, auto | Viewer only (playout delay). |

### Image

| UI | `var` | Values | Notes |
|---|---|---|---|
| Resolution | `framesize` | from `/status` → `framesizes` | QVGA 320×240, CIF 400×296, HVGA 480×320, VGA 640×480, SVGA 800×600. Stored as width × height, never as a raw enum number (see [Troubleshooting](#troubleshooting)). |
| JPEG quality | `quality` | 4–63 | Lower = better and bigger. q4–q6 is visibly better than q10, which shows blocking. |
| Effect | `effect` | 0 none · 2 grayscale | |
| Night mode | `aec2` | 0 / 1 | Off by default. Lets auto exposure lower the sensor fps, so it breaks steadiness. |
| Exposure time | `exp_us` | 0 = auto, µs | The slider offers photographic stops (1/20000 … 1 s) that fit between one sensor line and one frame. One line = 1 / (sensor rate × 672) for HVGA–SVGA, × 336 for CIF and smaller: 49.6 µs at 24 MHz. |
| ISO | `iso` | 0 = auto, 100–3200 | Derived from the sensor gain register: ISO 100 = 1×, third stops up to 3200. The OV2640 tops out at 31×. |
| V-Flip / H-mirror | `vflip` / `hmirror` | 0 / 1 | |
| LED (%) | `lamp` | 0–100 | The bright white LED on GPIO 4. |

Also accepted by `/control`: `brightness`, `contrast`, `saturation`, `awb`, `aec`, `ae_level`, `aec_value`, `agc`, `agc_gain`, `gainceiling`, `lenc`.

**Tip:** sensor noise doesn't compress. In a dim scene, ISO 100 instead of auto halves the JPEG size (SVGA q4: 23 kB instead of 41–52 kB), which brings more fps than any network setting.

### Wi-Fi

| UI | Request | Notes |
|---|---|---|
| Network name, password, channel | `GET /wifi?ssid=..&pass=..&channel=..` | Password 8–63 characters, empty = unchanged. Channel 0 = automatic (least busy of 1/6/11). Takes effect after restart. |
| — | `/control?var=txpower&val=` | Quarter-dBm units 8–80, 0 = driver default. Applies live. |
| — | `/control?var=bw&val=20\|40` | Bandwidth. HT40 is the default and noticeably faster. After restart. |
| — | `/control?var=channel&val=` | 0 = auto, 1–13. After restart. |

**Rescue:** power the board on three times in a row, cutting power within 10 s each time. The network name, password and channel then return to the firmware defaults. A board on a fixed channel that no client joins within 90 s falls back to automatic channel selection by itself.

Defaults are set in [`src/config.h`](src/config.h): access point `CORIOLIS-CAM`, password `coriolis`, IP `192.168.4.1`, automatic channel. Set `STA_SSID`/`STA_PASS` there to join an existing network instead.

---

## HTTP API

Port 80:

| Request | Description |
|---|---|
| `GET /` | Web viewer |
| `GET /status` | JSON: fps, sensor_fps, actual_fps, jitter_ms, missed, cam_errors, clients, frame_bytes, temp, heap, psram, rssi_or_stations, channel, txpower, xclk_hz, exp_live_us, iso_live, line_us, exp_max_us, hs, pclkfast, pclk_div, cores, cam_drv, framesizes and all image settings |
| `GET /control?var=&val=` | Change a setting (see above) |
| `GET /save` | Store the current settings |
| `GET /capture` | Single JPEG |
| `POST /update` | OTA update with the raw `firmware.bin` as body |
| `GET /wifi?ssid=&pass=&channel=` | Store Wi-Fi settings (after restart) |
| `GET /reboot` | Restart |
| `GET /log` | Recent log lines (boot, Wi-Fi, camera) |
| `GET /reinit?fb=2&grab=1&xclk=24&nodes=&cnt=&prio=&sm2=` | Re-initialise the camera driver (diagnostics; driver options are stored) |
| `GET /reg?b=1&r=0x11[&v=..&m=..]` | Read/write an OV2640 register (`b=1` sensor bank, `b=0` DSP bank) |
| `GET /regs` | Dump the OV2640 registers |
| `GET /diag` | Edge counts on VSYNC/HREF/PCLK and pin registers |
| `GET /rf?pin=&cap=&phy=` | GPIO drive strength and fixed PHY rate (experiments) |

Port 81:

| Request | Description |
|---|---|
| `GET /stream` | MJPEG stream (`multipart/x-mixed-replace`). Each part has `X-Seq` and `X-Timestamp` (capture time, µs). Up to 3 clients. |
| `GET /air?ms=3000` | Wi-Fi TX statistics (frames OK/failed, gaps between frames) and CPU share per task over the window |
| `GET /blast?kb=4096[&deinit=1&keepclk=1]` | TCP throughput test (zeros), optionally with the camera driver stopped |
| `GET /udpblast?port=5005&kb=8192&mbit=0` | UDP throughput test to the requesting host |

Example, OTA update from the command line:

```powershell
curl.exe --data-binary "@steadycam-v1.0.0-ota.bin" http://192.168.4.1/update
```

---

## Flashing the release binaries

Download from the [Releases](../../releases) page:

| File | Use |
|---|---|
| `steadycam-<version>-factory.bin` | Complete image (bootloader, partition table, app). Flash to **0x0** over USB serial. |
| `steadycam-<version>-ota.bin` | App only, for `POST /update` on a board that already runs SteadyCam or another firmware with the same partition layout (`min_spiffs`, e.g. easytarget). |

The binaries are built for the AI-Thinker ESP32-CAM with 4 MB flash and PSRAM, access point `CORIOLIS-CAM` / `coriolis`.

**Over USB serial** (ESP32-CAM-MB adapter or a USB-UART with IO0 pulled to GND while resetting):

```powershell
python -m esptool --chip esp32 --port COM5 --baud 921600 write-flash 0x0 steadycam-v1.0.0-factory.bin
```

Or in the browser with [ESP Tool](https://espressif.github.io/esptool-js/): connect, set the address to `0x0`, choose the factory image and program.

**Coming from another firmware:** erase the NVS area first, or SteadyCam's access point may reject the password (another firmware's cached Wi-Fi key, see [Troubleshooting](#troubleshooting)). Current versions clear it themselves, but an erase is the clean start:

```powershell
python -m esptool --chip esp32 --port COM5 erase-region 0x9000 0x5000
```

Then join the access point and open `http://192.168.4.1/`.

---

## Building from source

PlatformIO with the pioarduino platform (Arduino core 3.3.7 / ESP-IDF 5.5):

```powershell
pio run                              # esp32cam_idf5: tuned framework (first build rebuilds the framework, ~5 min)
pio run -t upload --upload-port COM5
pio run -e esp32cam                  # fallback: Arduino core 2.0.17 / IDF 4.4.7, stock camera driver
```

| Environment | Description |
|---|---|
| `esp32cam_idf5` | **Default.** Core 3.3.7, framework rebuilt via `custom_sdkconfig`, camera driver from `lib/`. |
| `esp32cam_idf5_cam2` | Same firmware with a second SSID (`CORIOLIS-CAM2`), for running two boards side by side. |
| `esp32cam_idf5_stock` | Core 3.3.7 with the precompiled framework and driver (no rebuild). |
| `esp32cam` | Core 2.0.17 / IDF 4.4.7 fallback. |

Things that bite:

- **On Windows, build from PowerShell, not Git Bash.** pioarduino doesn't support MSYS.
- **The first `esp32cam_idf5` build can fail** while the framework is rebuilt. Run it again.
- **Switching between an env with `custom_sdkconfig` and one without** makes pioarduino restore and rebuild the framework libraries each time.

---

## More measurements

### Steadiness at the source

HVGA, q12, XCLK 24 MHz (sensor 30 fps), capture interval by capture timestamp:

| Target | Interval | σ (core 3.3.7) | σ (core 2.0.17) | Lost |
|---|---|---|---|---|
| 30 fps | 33.35 ms | 0.025 ms | 0.03 ms | 0 |
| 15 fps | 66.69 ms | 0.028 ms | 0.015 ms | 0 |
| 10 fps | 100.04 ms | 0.040 ms | 0.07 ms | 0 |
| 20 fps (not a divisor) | 33/67 ms alternating | — | 16.7 ms | 0 |

At the PC over Wi-Fi: σ ≈ 2–4 ms with core 3.3.7 (≈ 7–9 ms with 2.0.17). The viewer's buffer absorbs the rest.

### Which clock for which frame rate

254 runs of 6 s (q8 and q12, five resolutions, target 30/25/20/18/15 fps, XCLK 8–32 MHz). *Exact* means the target divides the sensor rate, σ < 0.2 ms, nothing lost. Measured with `tools/matrix.py`; `tools/gen_report.py` turns the runs into an HTML report.

| Target | QVGA, CIF | HVGA, VGA | SVGA |
|---|---|---|---|
| 30 fps | 24 or 12 MHz, exact | 24 MHz, exact | 24 MHz |
| 25 fps | 30.03 MHz (overclocked), exact | rounded only (needs 20 MHz = disturbed), σ 13 ms | as HVGA |
| 20 fps | 24 or 8 MHz, exact | rounded only (needs 16/32 MHz = disturbed), σ 17 ms | as HVGA |
| 18 fps | 14.40 or 28.76 MHz, exact | 14.40 or 28.76 MHz, exact | 14.40 or 28.76 MHz, exact |
| 15 fps | 24 or 12 MHz, exact | 24 or 12 MHz, exact | 24 or 12 MHz, exact |

**XCLK interference.** On these boards an XCLK around **10, 16, 20 and 32 MHz** wrecks Wi-Fi (ping 60–1000 ms, frames lost), independent of the Wi-Fi channel. Shifting by a few kHz doesn't help. Clean were 8, 12, 14.4, 24, 26, 28.76 and 30.03 MHz.

### Wi-Fi throughput, TCP vs UDP

Raw throughput while the camera runs (before the fast pixel clock existed; SVGA 30 fps):

| Frame size | TCP | UDP max | UDP loss |
|---|---|---|---|
| 5 kB (HVGA q12) | 17.6 Mbit/s | 38–40 Mbit/s | 0 % |
| 18 kB (q8) | 11.5 | 13.8–14.8 | 0 % |
| 29 kB (q6) | 8.5–9.8 | 11.1–12.5 | 0 % |
| 45 kB (q4) | 8.1–8.4 | 9.4–11.7 | 0 % |

UDP only helps much at small frames. At large frames the ESP32 can't get packets out any faster, but none are lost: the limit sits at the sender, which is what led to the pixel-clock finding. Browsers can't receive raw UDP and WebRTC needs H.264, which the ESP32 can't encode, so the stream stays on TCP.

---

## Troubleshooting

**Windows can't join the access point after flashing ("PSK mismatch suspected").** Another firmware left cached Wi-Fi data in NVS (`nvs.net80211`, including an AP key) that the new IDF reads at Wi-Fi start. SteadyCam now wipes that namespace before Wi-Fi starts. On an older build, run `esptool erase-region 0x9000 0x5000`; this also resets SteadyCam's settings.

**No frames, `fb_get` timeouts after building with another core.** Newer esp32-camera versions inserted `FRAMESIZE_128X128` and `FRAMESIZE_320X320` into the enum, which shifts every raw value. Raw 7 is HVGA in core 2.x, but 320×320 in 3.x, and in 320×320 the OV2640 produces no VSYNC. SteadyCam uses symbols only and stores resolutions as width × height (`fs_w`/`fs_h`).

**Camera init failed / sensor doesn't answer on SCCB.** The sensor can hang on its control bus, for example after the XCLK was stopped mid-transfer. If init fails, SteadyCam powers the sensor down via PWDN, clocks nine pulses on SCL to release the bus, and retries once. A `/reinit` or reboot is enough; no power cycle needed.

**Low frame rate at high quality.** Check *Frame size* in the status card. Above ~30 kB per frame at 30 fps the link is the limit. Lower ISO (less noise), raise JPEG quality to 5–6, or use a lower target fps that divides the sensor rate.

**Wi-Fi drops out at certain clock settings.** You are on one of the interfering XCLK values (⚠ in the menu). Use Auto XCLK or 24 MHz.

**Striped image in high-speed mode.** XCLK above 17.6 MHz with the doubler. The firmware caps it; manual register writes can still push it over.

---

## Project layout

```
src/
  main.cpp            capture scheduling, stream server, HTTP API, settings, Wi-Fi, diagnostics
  index_html.h        web viewer (playout buffer, statistics, settings)
  config.h            defaults: access point, fps, resolution, quality, XCLK
lib/esp32-camera-steady/   Espressif esp32-camera (fb7b85b), OV2640/ESP32 only, tunable DMA (Apache-2.0)
tools/
  fwcompare.py        firmware comparison (stream fps, jitter, Mbit/s)
  matrix.py, analyze.py, gen_report.py   clock/fps measurement series and report generator
images/               screenshots
platformio.ini        build environments, framework tuning
min_spiffs.csv        partition table (same layout as easytarget, OTA compatible)
```

---

## Credits

- [espressif/esp32-camera](https://github.com/espressif/esp32-camera), the camera driver this project builds from source.
- [easytarget/esp32-cam-webserver](https://github.com/easytarget/esp32-cam-webserver), the firmware this board ran before and the benchmark reference.
- [pioarduino](https://github.com/pioarduino/platform-espressif32), the PlatformIO platform for Arduino core 3.x.
- The Wi-Fi TX-done statistics idea comes from [ESP32 Wi-Fi Bridge on Steroids](https://github.com/doctormord/ESP32-Wifi-Bridge-on-Steroids).

## License

[GPL-3.0](LICENSE). The camera driver in `lib/esp32-camera-steady` keeps its original [Apache-2.0](lib/esp32-camera-steady/LICENSE) license; see [NOTICE](NOTICE) for what was changed.
