# P4 and C5 release candidate

This candidate pairs RF Scope on the Waveshare P4 LCD-5 with the native-USB SDR add-on for the Waveshare C5-WIFI6-KIT-N16R8. The firmware archive contains a P4 first-install image, a P4 protected OTA image, and the three C5 serial-flash images. See the [wiring diagram](README.md#connect-the-receivers) and [installation instructions](BUILD.md).

## Verification

- The P4 application was rebuilt from the staged sources with the cached, pinned SDK. The OTA validator checked the P4 target, application descriptor, board protocol marker, segment checksum and appended SHA-256. The factory image contains that application at offset `0x10000`.
- The packaged C5 images come from the prior sweep-enabled hardware build. The application matches its archived ELF SHA-256. The application and bootloader passed esptool's checksum and hash checks. All four C5 application translation units passed the pinned compiler's syntax check against the recorded SDK configuration.
- The P4/C5 configuration assertions compiled. The C5's four filtered spans passed the offline FIR and mixer checks, with measured passband ripple below 0.34 dB and stopband rejection above 53 dB.
- Hardware testing of this exact packaged pair and of the dual-header harness is pending. The original hardware setup used the onboard high-speed OTG port for the RTL-SDR.
