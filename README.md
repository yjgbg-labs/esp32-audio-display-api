# esp32-audio-display-api

ESP32-S3 firmware + Node.js CLI to drive a Waveshare ESP32-S3-Touch-AMOLED-2.16
(2.16" round AMOLED, 480×480, dual mic, speaker, touch) over Wi-Fi.

The board exposes a tiny HTTP/WebSocket API; the CLI on your PC talks to it.

```
+--------+   HTTP / WebSocket    +--------------+
|  PC    | <-------------------> | ESP32-S3-... |
| esp ...|        Wi-Fi          | firmware     |
+--------+                       +------+-------+
                                        | I2C / I2S / QSPI
                                  +-----+--+--+----+
                                  | CO5300 |   ES7210 (mic)
                                  | AMOLED |   ES8311 (spk)
                                  | CST9217|
                                  +--------+
```

## Quick start

### 1. Flash the firmware

Prereq: ESP-IDF v5.5+, board connected via USB.

```sh
cd firmware
idf.py set-target esp32s3
idf.py menuconfig          # set "Audio-Display API Configuration" → WiFi SSID/password
idf.py build flash monitor
```

After boot the device prints its IP, e.g. `WiFi OK, IP: 10.0.0.127`.

### 2. Install the CLI

```sh
cd cli
npm install
npm link                   # makes `esp` available on $PATH
esp --help
```

### 3. Use it

```sh
export ESP_HOST=10.0.0.127        # or pass --host every call

esp status                                  # device + free heap
esp bg "#001122"                            # full-screen background
esp text "Hello" --x 130 --y 220 --color "#FF0" --size 2
esp brightness 200                          # 0-255
esp clear

esp record voice.wav --seconds 5            # records mic to WAV
esp play voice.wav                          # plays WAV through speaker
esp listen                                  # live VU meter
esp touch                                   # streams touch events as JSON
```

## HTTP API

| Method | Path                       | Body                                                | Notes                          |
|--------|----------------------------|-----------------------------------------------------|--------------------------------|
| GET    | `/api/status`              | —                                                   | JSON with chip + heap          |
| POST   | `/api/display/text`        | `{"msg","x","y","color","size"}`                    | size 1=16px, 2=24px            |
| POST   | `/api/display/clear`       | —                                                   | Clears `lv_layer_top`          |
| POST   | `/api/display/color`       | `{"color":"#RRGGBB"}`                               | Full-screen background         |
| POST   | `/api/display/brightness`  | `{"val":0-255}`                                     | Mapped to 0-100 %              |
| POST   | `/api/speaker/play`        | raw 16-bit LE mono PCM @ 16 kHz                     | Returns when playback finishes |

## WebSocket endpoints

| Path        | Direction       | Payload                                               |
|-------------|-----------------|-------------------------------------------------------|
| `/ws/audio` | server → client | binary 16-bit LE mono PCM @ 16 kHz, ~40 ms per frame |
| `/ws/touch` | server → client | JSON `{"x","y","press"}` whenever touch state changes |
| `/ws/display` | client → server | JSON `{"cmd":"text"|"clear", ...}` (subset of HTTP)  |

## Hardware

- Waveshare **ESP32-S3-Touch-AMOLED-2.16** (ESP32-S3R8, 8 MB PSRAM, 16 MB flash)
- Display: **CO5300** 480×480 round AMOLED via QSPI
- Touch: **CST9217** I²C
- Audio: **ES7210** dual-mic ADC + **ES8311** speaker DAC, both on the same I²S
- Power: **AXP2101** PMU
- Backlight is via an LCD register (no PWM GPIO)

## Notes on the build

- `firmware/components/esp32_s3_touch_amoled_2_16/` is a vendored, slightly tweaked
  Waveshare BSP. Diffs versus upstream:
  - `pclk_hz = 40 MHz` (60/80 MHz make the SPI bus contend with the Wi-Fi
    PHY for memory and tank throughput, see notes below).
  - `buffer_height = 16`, `use_psram = false`, `require_double_buffer = false` —
    keeps the LVGL flush buffer in DMA-capable internal SRAM. The default config
    puts it in PSRAM, which forces the SPI driver to bounce-buffer through
    internal SRAM, and with WiFi+HTTP+audio running there is not enough free
    SRAM, so most flushes fail with `ESP_ERR_NO_MEM` and only the center of
    the screen renders.
- `WIFI_PS_NONE` is set after `esp_wifi_start()` — without this, idle
  connections are dropped into modem-sleep and the next request stalls for
  tens of seconds while the radio wakes.
- LVGL render rate caps at ~20 FPS for full-screen redraws given the QSPI
  budget at 40 MHz. Partial updates (text, small widgets) are far faster.

## Layout

```
firmware/
  CMakeLists.txt
  partitions.csv
  sdkconfig.defaults
  main/
    main.c              # HTTP server, WebSocket handlers, audio + touch tasks
    Kconfig.projbuild   # WiFi SSID/password options
    idf_component.yml   # waveshare BSP, lvgl, cjson
  components/
    esp32_s3_touch_amoled_2_16/   # vendored BSP

cli/
  bin/esp.js            # CLI entrypoint
  lib/api.js            # HTTP + WebSocket helpers
  lib/wav.js            # WAV reader/writer + naive resampler
```
