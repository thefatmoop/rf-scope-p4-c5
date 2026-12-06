# Credits and third-party source

RF Scope combines the work credited below. The combined firmware is distributed under GNU GPL version 3. Individual files retain their upstream licenses and copyright notices. The full GPLv3 text is in [LICENSE](LICENSE).

## C5 SDR receiver

The receiver in `esp32_c5_sdr/upstream/` is a modified [ESPsoup](https://github.com/pit711/espsoup-firmware) firmware tree at commit `0a7a405b370b349c056184950aa54db4e6e92c04`. Credit goes to Peter Holzhauser and the ESPsoup contributors, and to the [ESPARGOS ESP-SDR](https://github.com/ESPARGOS/esp-sdr) contributors whose project it extends. Their notices identify GPL-3.0-or-later code and describe the influence of konradit's [C5VRX](https://github.com/KonradIT/C5VRX) work. The original notice is preserved verbatim. [ESPsoup revision](https://github.com/pit711/espsoup-firmware/tree/0a7a405b370b349c056184950aa54db4e6e92c04) · [Upstream notice](esp32_c5_sdr/upstream/NOTICE) · [GPLv3](esp32_c5_sdr/upstream/LICENSE)

RF Scope adds the P4 USB protocol, USB-reset recovery, fractional-frequency mixing, filtered display spans and sweep support. The rounded radix-4 FFT is adapted from CapnBry's [widscan58](https://github.com/CapnBry/widscan58) at `fddd74b06aa7bcca11041530a94de27f67a5a34d`, whose kernel carries GPL-3.0-or-later terms. The adaptation is identified at the top of `main/common/fft_r4_sc16.h`. [widscan58 FFT source](https://github.com/CapnBry/widscan58/blob/fddd74b06aa7bcca11041530a94de27f67a5a34d/firmware/src/dsp/fft_r4_sc16.h)

The retained ESPsoup NOTICE describes its complete upstream tree, including other chip targets and upstream documentation. This release packages the C5 target. The SDK and ESP-DSP revisions and acquisition steps are in [BUILD.md](BUILD.md).

## RTL-SDR driver and USB adapter

The software used with the Nooelec NESDR hardware includes [Osmocom RTL-SDR](https://github.com/osmocom/rtl-sdr)'s librtlsdr and tuner drivers, imported through XTR1984's [xtrsdr](https://github.com/XTR1984/xtrsdr), and the [LakeShark](https://github.com/SAMS0N1TE/LakeShark) ESP32 USB-host adapter. Osmocom contributors include Steve Markgraf, Dimitri Stolnikov, Harald Welte, Sylvain Munaut, Hoernchen, Hans-Frieder Vogt and Mauro Carvalho Chehab. Their names and notices are preserved in the driver directory. The original RTL-SDR import revisions were not recorded.

The librtlsdr/tuner code carries GPL-2.0-or-later terms. LakeShark's adapter headers specify GPL-3.0-or-later. Local changes integrate the ESP-IDF USB host, FreeRTOS transfers and logging. [Driver provenance](ESP32-P4-RTL-SDR-app/lib/rtl_sdr/UPSTREAM.md) · [Driver copyright notices](ESP32-P4-RTL-SDR-app/lib/rtl_sdr/COPYRIGHT.librtlsdr) · [GPLv2 text](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/LICENSE-GPL-2.0)

## Decoders

| Component | Credit and source revision | Retained terms and provenance |
| --- | --- | --- |
| APRS and SAME | [LakeShark](https://github.com/SAMS0N1TE/LakeShark), `1f8e2e8b7a092106a9bdd02981f966a5c4c3e8cb` | [GPLv3](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/LICENSE), [file URLs and hashes](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/PROVENANCE.json), [port changes](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/README.md) |
| DTMF | [multimon-ng](https://github.com/EliasOenal/multimon-ng), Thomas Sailer and Jason Lingohr, `1885e754688b7190d89250369c2585a7adee9bf4` | GPL-2.0-or-later, [original source and notice](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/UPSTREAM-DTMF.c.txt), [GPLv2](ESP32-P4-RTL-SDR-app/src/vendor/decode_data/LICENSE-GPL-2.0) |
| FLEX | [multimon-ng](https://github.com/EliasOenal/multimon-ng), Free Software Foundation, Craig Shelley, Jason Lingohr, Vasyl Samoilov and the FLEX_NEXT contributors, same revision as DTMF | [Port attribution](ESP32-P4-RTL-SDR-app/src/decode_flex_core.cpp), [GPLv2](ESP32-P4-RTL-SDR-app/validation/flex-20261107/upstream/COPYING), [GPLv3](ESP32-P4-RTL-SDR-app/validation/flex-20261107/upstream/COPYING.GPL3) |
| LoRa | Alex Beal's [lr2021-re](https://github.com/beala/lr2021-re), `0e71835dbc08315523dc209915beeb303d717194` | [MIT license](ESP32-P4-RTL-SDR-app/research/lr2021-lora/LICENSE), [adaptation and notice](ESP32-P4-RTL-SDR-app/src/decode_lora_core.cpp) |

The original decoder projects and pinned FLEX sources are available upstream. [LakeShark](https://github.com/SAMS0N1TE/LakeShark/tree/1f8e2e8b7a092106a9bdd02981f966a5c4c3e8cb) · [multimon-ng FLEX](https://github.com/EliasOenal/multimon-ng/blob/1885e754688b7190d89250369c2585a7adee9bf4/demod_flex.c) · [multimon-ng FLEX_NEXT](https://github.com/EliasOenal/multimon-ng/blob/1885e754688b7190d89250369c2585a7adee9bf4/demod_flex_next.c) · [Alex Beal's lr2021-re](https://github.com/beala/lr2021-re/tree/0e71835dbc08315523dc209915beeb303d717194)

The ADS-B implementation credits Junzi Sun's [1090 MHz Riddle](https://mode-s.org/1090mhz/) and [antirez/dump1090](https://github.com/antirez/dump1090) as protocol and test-vector references. The POCSAG implementation credits [ITU-R M.584-2](https://www.itu.int/rec/R-REC-M.584-2-199711-I/en) and [LakeShark](https://github.com/SAMS0N1TE/LakeShark) as references. Details are retained in the respective source headers.

## Display, browser and SDK

| Component | Credit | Retained notice |
| --- | --- | --- |
| HX8394 LCD initialization | [Waveshare ESP32-P4-WIFI6-Touch-LCD-5](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-5), revision [`d144b34`](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-5/commit/d144b34d8f384e84d2442e8733523560216a2f63) | [Apache-2.0](ESP32-P4-RTL-SDR-app/reference/LICENSE.waveshare.txt), revision recorded in `src/p4_display.h` |
| Bitmap glyphs and generated browser font | Adafruit Industries, [Adafruit GFX](https://github.com/adafruit/Adafruit-GFX-Library) | [BSD notice](ESP32-P4-RTL-SDR-app/reference/LICENSE.adafruit-gfx.txt), generator in `scripts/make_pixel_font.py` |
| ESP-Hosted SDIO bus-handoff patch | [JetKVM mini](https://github.com/jetkvm/mini), `f63bac4d8f5e0edcfd994fd6facc29cc8666711b` | [MIT notice](ESP32-P4-RTL-SDR-app/scripts/patches/JETKVM-LICENSE.txt), revision and adaptations recorded in the patch header |
| P4 FFT assembly, H.264 compatibility code and ES8311 register setup | Espressif Systems, [ESP-DSP](https://github.com/espressif/esp-dsp), [esp-h264-component](https://github.com/espressif/esp-h264-component) and [esp_codec_dev](https://components.espressif.com/components/espressif/esp_codec_dev) | Copyright and Apache-2.0 notices in `src/rf_fft2r_sc16_arp4.S`, `src/h264_rc_fix.c` and `src/speaker_output.cpp`. [Apache-2.0 text](ESP32-P4-RTL-SDR-app/reference/LICENSE.waveshare.txt) |

The build uses [PlatformIO](https://github.com/platformio/platformio-core), [pioarduino](https://github.com/pioarduino/platform-espressif32), [Arduino-ESP32](https://github.com/espressif/arduino-esp32), [ESP-IDF](https://github.com/espressif/esp-idf), [ESP-DSP](https://github.com/espressif/esp-dsp), [ESP-Hosted](https://github.com/espressif/esp-hosted-mcu), [esp_wifi_remote](https://github.com/espressif/esp-wifi-remote) and [esp_peer](https://components.espressif.com/components/espressif/esp_peer), together with their resolved dependencies. They are fetched by the build tools and retain their own licenses, including SDK binary-library terms. The pinned platform and transport versions are in `platformio.ini`; the C5 SDK and DSP revisions are in [BUILD.md](BUILD.md).
