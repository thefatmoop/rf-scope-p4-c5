# P4 and C5 release candidate

This candidate pairs RF Scope on the Waveshare P4 LCD-5 with the native-USB SDR add-on for the Waveshare C5-WIFI6-KIT-N16R8. The firmware archive contains a P4 first-install image, a P4 protected OTA image, and the three C5 serial-flash images. See the [wiring diagram](README.md#connect-the-receivers) and [installation instructions](BUILD.md).

## Verification

- The P4 application was rebuilt from the staged sources with the cached, pinned SDK. The OTA validator checked the P4 target, application descriptor, board protocol marker, segment checksum and appended SHA-256. The factory image contains that application at offset `0x10000`.
- The packaged C5 images come from the prior sweep-enabled hardware build. The application matches its archived ELF SHA-256. The application and bootloader passed esptool's checksum and hash checks. All four C5 application translation units passed the pinned compiler's syntax check against the recorded SDK configuration.
- The P4/C5 configuration assertions compiled. The C5's four filtered spans passed the offline FIR and mixer checks, with measured passband ripple below 0.34 dB and stopband rejection above 53 dB.
- Hardware testing of this exact packaged pair and of the dual-header harness is pending. The original hardware setup used the onboard high-speed OTG port for the RTL-SDR.

## Repository review, December 5, 2026

The review compared the fetched GitHub main branch with the local release, including the firmware archive, both application source trees, shared sweep code, embedded browser assets, diagnostic vectors, three enclosure STLs, header photo and annotation-study PDF. The local source ZIP matched the uploaded source and documentation. GitHub's repository archive supplies those sources to readers.

A separate P4 build from an isolated extraction of the uploaded GitHub sources completed successfully using the installed PlatformIO package cache. It rebuilt the custom SDK and application, and generated both OTA and factory images. The resulting OTA image passed the validator, and the factory image contained that application at offset `0x10000`.

All firmware archive checksums passed. The three C5 images matched the archived hardware build byte for byte, and the published C5 SDK configuration matched the archived configuration. The C5 FIR and mixer checks passed again, with passband ripple of 0.165–0.329 dB and stopband rejection of 53.75–59.50 dB across the four filtered spans. The P4 OTA image passed its offline validator. The source scan found no matches for the checked credential-token, embedded Wi-Fi login or personal Windows-path patterns.

The setup guide now includes tool installation, accessory requirements, the P4 revision requirement and the onboard C6 prerequisite. Credits identify the imported receivers, drivers, decoders, fonts and SDK adaptations, with links to retained notices and available pinned upstream revisions. The firmware bundle includes the credits and license texts, plus an immutable source-snapshot link. [Build instructions](BUILD.md) · [Credits](THIRD_PARTY.md) · [Firmware source](firmware/README.md)

A fresh C5 link remains unverified. Windows Application Control blocks the pinned toolchain's assembler even outside the review sandbox. The release retains the previously built C5 images and the documented SDK revision. Hardware testing of the packaged pair and dual-header wiring remains pending.
