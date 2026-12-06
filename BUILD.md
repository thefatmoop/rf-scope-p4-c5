# Build and flash

Keep both project folders and `shared/` together. On Windows, extract the source to a short path such as `C:\rf-scope` to leave room for SDK build files. The serial port placeholders below refer to the board being programmed.

## Get the project and tools

Clone the repository, or extract GitHub's **Code → Download ZIP** archive. While the repository is private, the GitHub account downloading it needs access.

```sh
git clone https://github.com/thefatmoop/rf-scope-p4-c5.git
cd rf-scope-p4-c5
```

Install Python and Git for source builds. Install the serial flashing tool into your Python environment with `python -m pip install "esptool>=5,<6"`. For the P4 source build, also run `python -m pip install platformio`. If your shell cannot find `pio`, use `python -m platformio` in its place.

Use a USB data cable for programming. If no serial port appears, install the USB-to-UART driver for the board and check that you connected its UART connector. A USB charging-only cable cannot carry firmware data.

Use the P4 revision 3 board variant for this firmware. The Waveshare board also contains an ESP32-C6 Wi-Fi coprocessor, which Waveshare supplies with firmware installed. Browser access relies on that onboard coprocessor and compatible ESP-Hosted firmware. If its firmware has been replaced, use the manufacturer's C6 recovery guidance. [Board hardware](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-5) · [C6 firmware FAQ](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-5/FAQ)

## Use the prebuilt firmware

Extract `rf-scope-p4-c5-firmware.zip` from the repository's `firmware/` folder. Compare the extracted files with the enclosed `SHA256SUMS.txt`. Run the following commands from that folder with esptool 5 and the appropriate board's serial port. Both receivers can be disconnected from the P4 while flashing.

| Board and installation | Image and procedure |
| --- | --- |
| P4, first installation over USB TO UART | `python -m esptool --chip esp32p4 --port PORT write-flash 0x0 p4-factory.bin`. This merged image writes the bootloader, partition table, initial OTA selection and application. Use it on a fresh board. |
| P4, existing RF Scope with protected OTA | In the browser's Wi-Fi/status menu, choose **UPDATE FIRMWARE** and select `p4-ota.bin`. |
| C5, via UART USB-C | `python -m esptool --chip esp32c5 --port PORT write-flash --flash-mode dio --flash-freq 80m --flash-size 2MB 0x2000 c5-bootloader.bin 0x8000 c5-partitions.bin 0x10000 c5-app.bin` |

After flashing, attach the receivers using the [J3 wiring diagram](README.md#connect-the-receivers).

The firmware bundle's source snapshot and credits are documented in [firmware/README.md](firmware/README.md). The P4 browser pages, font and built-in decoder diagnostic vectors are embedded during the build. The uploaded source includes those inputs.

## P4 touchscreen

Use PlatformIO Core with the Waveshare ESP32-P4-WIFI6-Touch-LCD-5, 32 MB flash, 32 MB PSRAM and a revision 3 P4. The project uses a pinned pioarduino platform and builds a custom Arduino SDK. Allow network access for the first build. An isolated PlatformIO core directory keeps the custom SDK with this project.

```sh
cd ESP32-P4-RTL-SDR-app
pio run -e waveshare_p4_lcd5
```

For a **first installation**, connect a data cable from the computer to the P4's **USB TO UART** port. With the board's actual serial port in place of PORT, run:

```sh
pio run -e waveshare_p4_lcd5 -t upload --upload-port PORT
```

For an **existing installation with the protected RF Scope updater**, use the browser's Wi-Fi/status menu and **UPDATE FIRMWARE**. Select `.pio/build/waveshare_p4_lcd5/firmware.bin`. The updater picks the inactive slot. The separate `firmware.factory.bin` is a merged first-install image for serial flashing.

To verify the application image offline:

```sh
python scripts/validate_ota_release.py .pio/build/waveshare_p4_lcd5/firmware.bin
```

## C5 USB receiver

Use the Waveshare ESP32-C5-WIFI6-KIT-N16R8. The adapter's build uses ESP-IDF at commit `25fe69f946311abdaf9ad56591f25fedbc20ac98` and ESP-DSP at `a53a0756833c045311ea1d79a2badf495cdfde4c`. The adapter source includes local receive, USB recovery and sweep changes on top of ESPsoup commit `0a7a405b370b349c056184950aa54db4e6e92c04`. [ESP-IDF](https://github.com/espressif/esp-idf) · [ESP-DSP](https://github.com/espressif/esp-dsp) · [ESPsoup source revision](https://github.com/pit711/espsoup-firmware/tree/0a7a405b370b349c056184950aa54db4e6e92c04)

1. Prepare the SDK in a separate directory. Install the tools for the pinned revision, then enter its activated environment.

   ```sh
   git clone https://github.com/espressif/esp-idf.git esp-idf
   git -C esp-idf checkout 25fe69f946311abdaf9ad56591f25fedbc20ac98
   git -C esp-idf submodule update --init --recursive
   ```

   On Windows, run `install.bat esp32c5` and then `export.bat` from the ESP-IDF directory in Command Prompt. On Linux or macOS, use `./install.sh esp32c5` and `. ./export.sh`.

2. From this release's root, fetch the pinned DSP dependency and build:

   ```sh
   cd esp32_c5_sdr/upstream
   git clone https://github.com/espressif/esp-dsp.git components/esp-dsp
   git -C components/esp-dsp checkout a53a0756833c045311ea1d79a2badf495cdfde4c
   idf.py -DIDF_TARGET=esp32c5 build
   ```

3. Connect the computer to the C5's **UART** USB-C connector. From the same directory, run `idf.py -p PORT flash`. The SDK writes the bootloader, partition table and application at their generated offsets. The firmware uses a 2 MB layout on the 16 MB board.
4. Disconnect the programming cable. Connect the C5's **USB** connector to the P4 as shown in the [wiring diagram](README.md#connect-the-receivers). On the touchscreen, select **ESP32-C5**.

## Offline checks

Run the P4 OTA validator above on `p4-ota.bin` from the firmware bundle or on your own application build. To check the C5 FIR coefficients and frequency mixer from the repository root, install the Python analysis dependencies and run the included script.

```sh
python -m pip install numpy scipy
python esp32_c5_sdr/scripts/check_dsp.py
```

The checked-in browser font is ready to build. Regenerating it with `scripts/make_pixel_font.py` additionally requires `fonttools`.

The pinned C5 assembler is currently blocked by Windows Application Control on the maintainer's review machine. The published C5 firmware comes from the earlier hardware build, and a fresh link of the release source remains unverified. Use an environment that permits the documented Espressif toolchain to run. [Verification details](RELEASE-NOTES.md)
