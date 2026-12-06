![RF Scope touchscreen displaying a live spectrum and waterfall centered at 100 MHz](docs/images/rf-scope-touchscreen.jpg)

# RF Scope - ESP32-P4 SDR receiver

[![RF Scope — Click Here to Watch on YouTube](docs/images/rf-scope-video.svg)](https://youtu.be/DcC7IONO_wA)

RF Scope turns a Waveshare ESP32-P4 touchscreen and a Nooelec RTL-SDR into a standalone radio receiver with a live spectrum, waterfall, local audio, and signal decoders. Use it directly on the touchscreen or connect over Wi-Fi to explore and control the receiver from a web browser.

- **AUTO analyzer and demodulator (development build):** find bursts in a selected waterfall region, identify modulation, and attempt payload recovery across **FLRC, LoRa, 2-FSK, GFSK, MSK, GMSK, OOK, 4-FSK, 8-FSK, BPSK, QPSK, and AFSK**.
- **Explore 2.4 and 5.8 GHz with the C5 add-on:** connect a Waveshare ESP32-C5-WIFI6-KIT-N16R8 to the second USB interface for snapshot spectra. The Nooelec and C5 can remain connected, with one receiver active at a time.
- **Work with an AI agent:** the device's `/ai` operating guide and HTTP control/state API support agentic workflows: inspect receiver state, tune a signal, adjust its view, capture I/Q, run supported decoders, and check the results. Connect an external agent through the web interface or API; the guide describes the controls and verification steps.
- **Listen on the P4:** local AM, FM/NFM, USB, LSB, and WFM demodulation with audio through the P4 speaker. USB and LSB are upper and lower sideband. Browser listening supports AM, NFM, USB, and LSB; WFM plays on the P4.
- **Explore the spectrum:** touch tuning, adjustable bandwidth and FFT size, waterfall history, peak hold, gain and level controls, and wider-band surveys using frequency sweeps.
- **Use the Wi-Fi web interface:** join your network or connect to the device's access point for remote tuning, live spectrum and waterfall views, audio controls, decoding, and firmware updates. The interface is served by the P4, with its pages and scripts stored locally.
- **Decode signals:** built-in POCSAG, FLEX, APRS/AX.25, SAME, DTMF, ADS-B, LoRa, and raw 2-FSK/GFSK decoders, including automatic rate detection in supported modes.

Download the [firmware bundle](https://github.com/thefatmoop/rf-scope-p4-c5/raw/refs/heads/main/firmware/rf-scope-p4-c5-firmware.zip) for the boards and the [three STL models](cad/README.md) for the printed enclosure.

## AUTO analyzer annotation study

[![AI-edited preview of four annotated FLRC spectrograms showing three successful payload decodes and one failed decode at low signal-to-noise ratio](docs/images/auto-analyzer-flrc-study.png)](docs/ANNOTATION-STUDY.pdf)

*AI-edited preview of FLRC examples from the AUTO analyzer study: three successful decodes and one failed decode at low signal-to-noise ratio. Click the image for the original measurement plots and results in the full report.*

The main achievement of this working proof of concept for a limited “universal decoder” is an end-to-end agentic workflow on real test hardware. The AI agent developed the test firmware and the SDR tool’s agent API, then used them to configure both radio chipsets, cycle through their supported transmission configurations, and capture I/Q data. It analyzed the recordings to develop the decoder, added noise to test whether the transmitted payloads could still be recovered, and iterated to improve the decoder’s robustness.

The [annotation study (PDF, 237 pages, 66 MiB)](docs/ANNOTATION-STUDY.pdf) walks through how the P4 development build analyzed recordings from SX1276 and LR2021 transmitters. Annotated examples show where the decoder recovered the transmitted payload, where it missed a frame, and where it reported incorrect bytes. The opening scoreboard compares clean recordings with cases that add noise or cut off part of the signal.

Download the [raw I/Q dataset and annotations](https://github.com/thefatmoop/rf-scope-p4-c5/releases/tag/iq-dataset-v1): 783 recordings, with transmitter descriptions, original capture annotations where available, and SHA-256 checksums. The [dataset guide and searchable manifest](datasets/iq/README.md) explain the file format, label provenance, and relationship to the study. The study's AUTO analyzer is a development snapshot; the firmware bundle on this page provides the protocol-specific decoders listed above.

### Room for improvement

The recorded training and validation corpus comes from just **two radio sources: the Semtech SX1276 and LR2021 test transmitters**. This limits how well the current results represent other radios and signals in the 915 MHz ISM band.

A useful next step would be to use a programmable SDR transmitter such as a [PlutoSky R2](https://opensourcesdrlab.com/products/plutosky-r2) to generate additional modulation types, symbol rates, pulse shapes, and packet formats. Capturing these signals with known transmitted payloads, across different signal levels and frequency offsets, would broaden training and validation toward a more general-purpose **915 MHz ISM decoder**. Keep independent recordings and transmitter configurations for validation to check whether improvements carry over to unfamiliar signals. This is proposed future work.

## Parts

| Part | Hardware / quantity |
| --- | --- |
| ESP32-P4 touchscreen | [Waveshare ESP32-P4-WIFI6-Touch-LCD-5](https://www.waveshare.com/esp32-p4-wifi6-touch-lcd-5.htm), P4 revision 3 |
| RTL-SDR receiver | [Nooelec NESDR SMArt v5](https://www.nooelec.com/store/sdr/sdr-receivers/nesdr-smart-sdr.html) |
| Optional USB receiver | [Waveshare ESP32-C5-WIFI6-KIT-N16R8](https://www.amazon.com/dp/B0G34WYL8M) |
| USB-C panel-mount connector | [USB-C female socket with PCB and USB 2.0 pinout (10-pack)](https://www.amazon.com/dp/B0FNN4JMG3) |
| USB-C power pigtail | [USB-C female to two bare wires, 24 AWG (2-pack)](https://www.amazon.com/dp/B0CNG2K1BJ) |
| 20 × 20 mm heatsink | [Easycargo 20 × 20 × 10 mm heatsinks with 3M 8810 thermal adhesive tape (10-pack)](https://www.amazon.com/dp/B07BDKN3XV) |
| M3 × 5 mm screws | 4 |
| M2.5 × 5 mm screws | 8 |
| M2 × 10 mm screws | 2 |
| M2 × 8 mm screws | 2 |
| M2 nuts | 2 |

Also provide a suitable 5 V USB supply for the P4, USB data cables, an antenna matched to the frequencies you want to receive, a USB-C host-to-USB-A adapter for the RTL-SDR, and a female USB-A breakout with short wiring for the C5 connection below. The alternative dual-header layout uses two USB-A breakouts. The enclosure's three printable STL files are in [cad/](cad/README.md).

## Connect the receivers

![Waveshare P4 LCD-5 J3 connector with the 5V labels at the right and the USB data labels immediately above the header](docs/images/p4-j3-header.png)

With the board oriented as shown, pin **1** is at the far-right `5V` marking. Follow the lower line of printed labels from right to left to find the four USB data signals:

| Receiver | D− marking on board | D+ marking on board |
| --- | --- | --- |
| C5 native USB | `24` (GPIO24, J3 pin **21**) | `25` (GPIO25, J3 pin **23**) |
| RTL-SDR header breakout | `DM` (J3 pin **25**) | `DP` (J3 pin **27**) |

The numbers below are **physical pins on J3**, the P4's 40-pin header. Locate pin 1 on the board before connecting power. Each USB-A column gives the numbered contacts of a **female USB-A breakout**. Use its signal labels to identify the contacts from the solder side.

```text
Waveshare P4 LCD-5                 USB-A breakout #1       Waveshare C5 kit
J3 pin  1   5V     --------------  1  VBUS     |
J3 pin 21   GPIO24 --------------  2  D-       |-- USB-A to USB-C data cable
J3 pin 23   GPIO25 --------------  3  D+       |                |
J3 pin 19   GND    --------------  4  GND      |                +-- port marked USB

P4 onboard USB OTG (USB-C) ------- USB-C host to USB-A adapter ---- RTL-SDR
```

For a build with **both USB-A sockets on J3**, replace the onboard OTG adapter in the last line with this second breakout. It uses the same high-speed bus as the onboard OTG port. Leave that port empty with this layout.

```text
Waveshare P4 LCD-5                 USB-A breakout #2       Nooelec NESDR V5
J3 pin  3   5V     --------------  1  VBUS     |
J3 pin 25   USBD_N --------------  2  D-       |----------- USB-A plug
J3 pin 27   USBD_P --------------  3  D+       |
J3 pin 29   GND    --------------  4  GND      |
```

The diagrams assume the P4 supplies both receivers with 5 V. If a breakout already has an external VBUS supply, leave its J3 5 V lead open and keep the common ground. Keep each D+/D- pair together. Use a short, USB 2.0 high-speed-rated cable or controlled-impedance traces for the RTL-SDR path. The onboard OTG adapter is the configuration used in the project hardware checks.

The C5 uses its native USB-C port for reception. Its separate UART port is for programming and diagnostics. Waveshare documents both connectors and the P4 header numbering. [P4 pinout](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-5#pinout-definition) · [P4 schematic](https://files.waveshare.com/wiki/ESP32-P4-WIFI6-Touch-LCD-5/ESP32-P4-WIFI6-Touch-LCD-5-Schematic.pdf) · [C5 schematic](https://files.waveshare.com/wiki/ESP32-C5-WIFI6-KIT-NXRX/ESP32-C5-WIFI6-KIT-NXRX-Schematic.pdf)

[![Hardware Teardown — Click Here to Watch on YouTube](docs/images/hardware-teardown-video.svg)](https://youtu.be/lPwlBLJQlwg)

## First use

1. Install the P4 application and the C5 add-on firmware using the [build and flash instructions](BUILD.md).
2. Power the P4. Open the receiver badge on the touchscreen and select **Nooelec** (source 0) or **ESP32-C5** (source 3).
3. For a first C5 check, select **2442 MHz**, **5 MHz** span, and **AUTO** gain. The live spectrum and waterfall should advance. The **5800 MHz** shortcut switches to the upper band.
4. For browser control, open the network menu on the LCD, choose a network mode, then open the address shown on the display.

| Receiver | What it supplies |
| --- | --- |
| Nooelec NESDR V5 | RTL-SDR I/Q for the spectrum, waterfall, supported audio modes and decoders. |
| ESP32-C5 | Snapshot spectra with gaps between captures. Experimental tuning windows are 2130–2730 and 4790–5990 MHz. Fixed views support 1, 5, 10, 20 and 40 MHz spans with 100 kHz tuning steps. Wider views sweep sequentially across the band. |

## Source and credits

The P4 application and offline browser UI are in `ESP32-P4-RTL-SDR-app/`. The modified C5 receiver is in `esp32_c5_sdr/upstream/`. Both use the frequency-sweep planner in `shared/`.

The C5 receiver builds on Peter Holzhauser and the [ESPsoup](https://github.com/pit711/espsoup-firmware) contributors' firmware, derived from [ESPARGOS ESP-SDR](https://github.com/ESPARGOS/esp-sdr). The driver used with the Nooelec dongle comes from [Osmocom RTL-SDR](https://github.com/osmocom/rtl-sdr) through [xtrsdr](https://github.com/XTR1984/xtrsdr), with [LakeShark](https://github.com/SAMS0N1TE/LakeShark)'s ESP32 USB adapter. Thank you to those authors and to the projects listed in the full credits.

The release also uses [widscan58](https://github.com/CapnBry/widscan58) FFT code, [multimon-ng](https://github.com/EliasOenal/multimon-ng) decoder code, [Alex Beal's lr2021-re](https://github.com/beala/lr2021-re) LoRa work, [Waveshare](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-5) display initialization, [Adafruit GFX](https://github.com/adafruit/Adafruit-GFX-Library) glyphs, [JetKVM mini](https://github.com/jetkvm/mini) patches, and Espressif's [ESP-IDF](https://github.com/espressif/esp-idf) and [ESP-DSP](https://github.com/espressif/esp-dsp) components. The build uses [PlatformIO](https://github.com/platformio/platformio-core), [pioarduino](https://github.com/pioarduino/platform-espressif32), and [Arduino-ESP32](https://github.com/espressif/arduino-esp32).

The combined firmware is distributed under GPL version 3, with the individual source notices retained. [Full credits and licenses](THIRD_PARTY.md) · [Project license](LICENSE) · [Release verification](RELEASE-NOTES.md)
