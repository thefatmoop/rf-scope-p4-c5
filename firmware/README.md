# Firmware bundle

`rf-scope-p4-c5-firmware.zip` contains the P4 factory and OTA images, the C5 bootloader, partition table and application, flashing instructions, checksums and third-party notices.

The source snapshot accompanying these binaries is commit `fee41c3fa8abaeab6383f386eff878142c344882`. It contains both firmware projects, the shared sweep header, P4 web assets, build scripts, configuration and decoder diagnostic vectors. [Source snapshot](https://github.com/thefatmoop/rf-scope-p4-c5/tree/fee41c3fa8abaeab6383f386eff878142c344882) · [Download source ZIP](https://github.com/thefatmoop/rf-scope-p4-c5/archive/fee41c3fa8abaeab6383f386eff878142c344882.zip)

The P4 was rebuilt from the release sources. The C5 images are from the archived sweep-enabled hardware build, whose application source files and SDK configuration match the published C5 source. A fresh C5 link is pending because Windows Application Control blocks the pinned assembler on the review machine. [Verification](../RELEASE-NOTES.md)

Compare the archive's SHA-256 with `firmware/SHA256SUMS.txt`, then compare the extracted files against the archive's own `SHA256SUMS.txt`. Follow [BUILD.md](../BUILD.md) to flash and [README.md](../README.md#connect-the-receivers) to wire the boards.

Credit and license information is in [THIRD_PARTY.md](../THIRD_PARTY.md). The firmware archive carries a copy of that document, the GPLv3 project license and the retained upstream notices and license texts.
