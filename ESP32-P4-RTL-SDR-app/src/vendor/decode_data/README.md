# Native data decoder ports

These are processing modules for the P4's low-priority `DecodeData::Engine`.
They consume16 kHz data PCM from its independent unsquelched NFM frontend,
before any speaker volume, voice filter, de-emphasis or audio gate. They do not
own USB, Wi-Fi, receiver tuning, the speaker or a browser worker.

## Sources and licenses

`aprs.c/.h` and `same.c/.h` are modified ports of
[LakeShark](https://github.com/SAMS0N1TE/LakeShark), pinned to
[`1f8e2e8b7a092106a9bdd02981f966a5c4c3e8cb`](https://github.com/SAMS0N1TE/LakeShark/commit/1f8e2e8b7a092106a9bdd02981f966a5c4c3e8cb).
Their exact source links and original/modified hashes are in
[PROVENANCE.json](PROVENANCE.json); the original GPLv3 `LICENSE` is retained
verbatim. The pinned upstream URLs in PROVENANCE.json provide the unmodified
originals. The release includes the generated diagnostic vectors and target
self-test headers under `validation/data-20261107/`.

The pinned LakeShark tree contains no DTMF module. `dtmf.c/.h` instead adapt
[multimon-ng's DTMF detector](https://github.com/EliasOenal/multimon-ng/blob/1885e754688b7190d89250369c2585a7adee9bf4/demod_dtmf.c),
by Thomas Sailer and Jason Lingohr, at commit
`1885e754688b7190d89250369c2585a7adee9bf4`. It is GPL-2.0-or-later. The original
copyright/license notice, verbatim source `UPSTREAM-DTMF.c.txt`, and GPL2 text
`LICENSE-GPL-2.0` are retained; the combined application uses GPLv3.

## Exact port changes

- APRS and SAME add `*_storage_bytes` and `*_init_storage` APIs to initialize
  caller-owned, aligned fixed memory. Their existing create/destroy APIs remain
  for upstream compatibility/tests, but the production engine does not call
  them. Do not pass caller-owned storage to `*_destroy`.
- APRS adds a raw-frame observer inside the existing accepted/deduplicated
  FCS-valid packet branch, before its parsed-packet callback. This supplies a
  bounded AX.25 hex preview without duplicating the USB reader or accepting a
  frame that failed its FCS/address/UI/PID/APRS checks.
- `ls_cold.h` makes upstream code-placement annotations empty in this portable
  layer. No application event bus, station store, SD logging or network code is
  included.
- DTMF replaces multimon's printing/JSON callbacks with a bounded caller
  callback, uses16 kHz/160-sample10 ms blocks, a fixed512-entry sine table and
  requires a complete40 ms window. It initializes last-digit to−1 so an initial
  `1` is detectable. It rejects windows below−50 dBFS. Upstream's four-window
  correlation, tenfold row/column dominance, total-energy and3:1 twist tests
  remain. No packet checksum is invented for a tone.

## Integration and memory

`DecodeData::Engine` is32768 bytes including all state and its fixed18,000-byte
protocol arena. APRS needs12,632 bytes of that arena, SAME4,168; DTMF also fits
inside it. Only one selected mode is initialized. The service allocates the
engine once in PSRAM. Configuration, feed, reset, callbacks and result formatting
do not allocate heap memory. A malformed mode/bandwidth leaves the current
configuration unchanged. Supported channel widths are12.5 and25 kHz; protocol
rates are fixed by the selected decoder.

The frontend accepts32 kS/s interleaved signed I16/Q16. A33-tap complex channel
FIR precedes the conjugate-product phase discriminator; a separate63-tap5 kHz
real low-pass filter then decimates by two to16 kHz. This is a data path, not
speaker audio. It preserves input times at zero power, discards partial
protocol state at a real declared gap, and resets protocol state at a defined→
undefined differential-phase erasure. The latter does not reset decimation or
pretend that time disappeared. `Stats.gaps` and `Stats.erasures` distinguish the
two. A real gap may discard one unmatched32 kHz sample rather than joining it to
the next segment. Work is bounded to the caller's input block; the service feeds
224 complex samples per normal call.

## Result meaning and limits

- **APRS:** Bell2021200 baud AFSK, NRZI/HDLC de-stuffing, AX.25 UI/PID checks,
  FCS16 residue validation and the upstream APRS parser. `verified=true` means
  `AX.25 FCS16 OK`; it does not authenticate the sender. Source/message/position
  summaries and a bounded raw-frame hex preview are returned. AX.25 frames are
  limited to512 bytes, parser text to159 characters and hex preview to384 bytes;
  the preview sets `truncated` when longer. This is not a general arbitrary
  packet-radio protocol decoder, APRS-IS gateway or transmitter.
- **SAME:**520.833 baud AFSK at2083⅓/1562.5 Hz, preamble/header recognition,
  strict header field/timestamp parsing and repeated-burst agreement/voting.
  It reports the formatted header/event or an end marker. `verified=false`;
  integrity explicitly says `Format+repeat consensus / no CRC`, or
  `End marker / no CRC`. There is no invented CRC, geographic alerting policy,
  authority authentication or automatic emergency action.
- **DTMF:** the16 standard row/column pairs, one digit event on detection/change
  with release before a repeated held key. `verified=false`, `framed=false`;
  integrity says `Dual-tone detection / no CRC`. It does not infer commands from
  detected digits, authenticate a radio, or promise speech talk-off immunity.

Result strings/hex and the shared publication rate are bounded (16 events per
second). Signal dBFS is relative; discriminator bias is a current mean, not a
calibrated or retained RF frequency measurement. Exact gaps reset pending
packets/votes; lost RF data is never fabricated.

## Validation scope

`validation/data-20261107/independent_vectors.py` was written separately from
these ports. It encodes published AX.25/X.25 FCS check vectors, a synthetic SAME
weekly-test header and the standard16-key DTMF matrix. `native_selftest.h`
modulates those logical inputs into continuous-phase32 kS/s NFM IQ and feeds the
actual frontend and decoders. It never transmits RF or plays audio.

The ordinary host test passed103 checks with0 failures:21 expected events
(1 APRS,2 SAME including end,18 DTMF), bad FCS, real gap/zero-IQ mid-frame
discard, invalid SAME timestamp, repeat agreement, all keys, hold/release,
single tone, excessive twist and noise. Arena-size/alignment and allocation
failure checks passed; instrumented hot C and C++ allocation counts were zero.
Those103 include14 host-only checks; the target helper itself expects89 checks
and21 events. Host timing is not P4 timing, and this is synthetic validation,
not a claim of live APRS/SAME/DTMF RF reception. Device execution and load tests
are reported separately by the firmware integration validation.
