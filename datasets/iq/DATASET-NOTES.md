# I/Q recordings of known transmissions, for building a decoder

Every recording here is a real over-the-air capture from an RTL-SDR on an
ESP32-P4. A bench transmitter was told what to send. Expected payloads come from
transmitter reports/settings, except the SF12 set, whose reference bytes come
from CRC-checked receiver decodes as described below. The goal is a decoder
that, given only the I/Q, finds each burst, works out its modulation and
parameters, and recovers the bytes.

The `.txt` descriptions contain transmitter and capture information. They omit
receiver-side burst positions and decoder results. This public package also
includes separate `.annotations.json` files where original annotations exist.
Read `README.md` for their format and reference-label limitations. Each `.cu8`
has a `.txt` next to it that describes:

- the file's format, sample rate and center frequency;
- the receiver and its gain;
- the transmitter, what frequency it was set to, and its power;
- the modulation and its settings, and the frame layout;
- the bytes that were sent.

`DECODER-CONSTRAINTS.md` describes the compute and memory budget a decoder has
on the ESP32-P4, and how the current decoder is built to fit it.

## Contents

| Folder | Recordings | What | Size |
| --- | --- | --- | --- |
| `sx1276-variations/good/` | 308 | Every setting in the SX1276 transmitter's VARIATIONS table, one frame each, at a strong level: FSK, GFSK, MSK, GMSK, OOK, 4-FSK, 8-FSK, BPSK, QPSK, AFSK, LoRa and a bare carrier | 270 MB |
| `sx1276-variations/poor/` | 308 | The same 308 settings, recorded with the receiver gain turned down to 3.7 dB, which raises the noise floor | 210 MB |
| `sx1276-early/` | 27 | An earlier set from the same transmitter: OOK, FSK, GFSK, 4-FSK, BPSK, QPSK and LoRa, in a 500 kHz view | 31 MB |
| `sx1276-lora-sf12/` | 12 | LoRa SF12 at every bandwidth from 7.8 to 500 kHz. Each file is long (up to about 24 s on air) and cut to a box a person drew | 22 MB |
| `sx1276-lora-narrow/` | 5 | LoRa SF10–SF12 at 7.8–31.25 kHz, 7–21 s frames, cut to a box | 5 MB |
| `lr2021-flrc/` | 120 | FLRC from a Semtech LR2021 at 260–1300 kb/s: 1.024 s each at 2.048 MS/s, with 1 to 3 packets in each | 503 MB |

| `lr2021-lf/910MHz/` | 3 | Additional LR2021 LF-path FSK and OOK recordings; outside the annotation study | 3 MB |

In all: 783 recordings, 1,067,908,712 bytes of I/Q (1,018.44 MiB). The study covers the original 780 recordings.

The variations by kind (good and poor each): 2-FSK 43, GFSK 80, MSK 10,
GMSK 21, OOK 26, 4-FSK 16, 8-FSK 16, BPSK 4, QPSK 4, AFSK 3, LoRa 84, carrier 1.

## Reading a recording

Each `.cu8` file is raw unsigned 8-bit interleaved I/Q (I, Q, I, Q ...). 127.5
is zero, and there is no header. The `.txt` gives the sample rate and the
frequency that 0 Hz in the file stands for.

```python
import numpy as np
x = np.fromfile("050.cu8", np.uint8).astype(np.float32) - 127.5
z = x[0::2] + 1j * x[1::2]          # complex baseband at the stated rate
```

About the receiver (Nooelec NESDR v5, an RTL2832U with an R820T2 tuner, 8-bit
ADC):

- **Raw stream.** At 2.048 MS/s and 1.024 MS/s the file is the receiver's raw
  stream.
- **Narrower views.** At 32 to 256 kS/s it is the P4's own decimated stream: it
  is shifted, low-passed (a Hamming-windowed sinc, over 50 dB down where aliases
  would fall) and kept one sample in 2, 4 or 8, still as unsigned 8-bit.
- **DC spike.** The receiver's LO leakage sits at 0 Hz in the raw-rate files and
  can show as a spike. In the views the P4 records at 256 kS/s and above, the LO
  is a sixteenth of the rate above the view's center.
- **Other lines.** There are narrow spurs from the receiver itself, and other
  short bursts from the neighbourhood. A recording can hold more than the frame
  that was sent.
- **Clipping.** None of the variations clips at the ADC. FLRC packets peak
  at about 18 counts of 127 at the 44.5 dB gain most were recorded at, and far
  lower in the low-gain recordings.

## The transmitters

**SX1276** (`esp32_fable_signal_generator`): a Semtech SX1276 driven by an ESP32.

- **Native modes.** OOK, FSK, GFSK, MSK and LoRa come from the chip's own
  modulators.
- **Synthesized modes.** 4-FSK, 8-FSK, BPSK, QPSK and AFSK are made by
  rewriting its frequency register while it sends a bare carrier. Those are
  approximations: the envelope is constant, frequency steps settle through the
  PLL, and the timing comes from a software loop, so it jitters a little.
- **Crystal.** This SX1276's crystal is about 15 kHz low: a frame set to
  914.090 MHz arrives near 914.074 MHz. It also drifts a little as it warms
  (about −21 Hz/s during a long LoRa frame).
- **Payloads.** The variations' payloads are ASCII that names the setting, for
  example `FABLE GFSK 9600 D4800 BT0.5 #0003`. The other SX1276 sets use a
  25-byte binary payload whose layout the `.txt` gives.
- **Frame layout.** Every non-LoRa frame starts with a preamble of `0xAA`
  bytes (or `0x55`) and the sync word `2D D4 A7 39`, unless the `.txt` says
  otherwise. Bits go most significant first.
- **Payload only.** The `.txt` lists the payload only: the preamble, the sync
  word, any length or address byte and any CRC are described, not listed.

**LR2021** (`esp32_fable_LR2021_flrc_signalgen`): a Semtech LR2021 sending FLRC.

- **Signal level.** It sends at −9 dBm. The receiver gain varies by recording,
  from 0 to 44.5 dB (the `gain_*` recordings sweep it).
- **Where the packets sit.** The receiver was centered 128 kHz above the
  transmitter for rates under 1040 kb/s, and on it from 1040 kb/s up. The
  `.txt` gives both frequencies.
- **Default payloads.** Without a set payload they are ASCII:
  `FABLE FLRC 260K 1/2 #00004623`.
- **Other payloads.** The others are random bytes, ASCII, long runs of
  `0x00` / `0xFF` / `0x33` / `0xCC`, and whole 127-byte packets of one
  pattern.
- **Missing packets.** Seven `gain_*` recordings at the lowest gains hold
  packets that no decoder has found (under the 8-bit quantization); their
  `.txt` says so.

### FLRC, as it was worked out from these packets

Semtech does not publish most of this. It was found from the LR2021's packets
and checks out bit-exact on all 273 packets whose bytes are known:

| Part | What |
| --- | --- |
| Modulation | MSK (h = 0.5, Gaussian-shaped, BT as the `.txt` says) sent as offset-QPSK. With data bits `p[n]`, a frequency discriminator sees `p[n] XOR p[n-1] XOR (n mod 2)`, so runs of equal bits alternate on air. |
| Preamble | AGC preamble `1010…10` (8–32 bits), then a fixed 21-bit preamble `111100100110100100101` |
| Sync word | 32 bits, uncoded, MSB first (`2D014B1D` by default) |
| Header | 16 bits: 9 reserved (0) and a 7-bit payload length |
| FEC | K = 7 convolutional code, generators 133 and 171 (octal), X then Y per bit, then 6 zero tail bits. CR 3/4 keeps X0 Y0 X1 Y2 of every 3 input bits, CR 2/3 keeps X0 Y0 X1 of every 2 (the IEEE 802.11 patterns). CR 1/2 is unpunctured; CR 1/1 is uncoded, with no tail. Header, payload and CRC are coded; the preambles and sync word are not. |
| CRC | Over sync word + header + payload, all-ones seed, no final XOR, MSB first. 0x755B (16-bit), 0x5D6DCB (24-bit), 0xF4ACFB13 (32-bit). |
| Not used | No whitening, no interleaver |

The `.txt` for each FLRC recording lists each packet's payload and the
uncoded field values on air: sync, header, payload, CRC.

## Scoring

A decode is right when its bytes **contain** the payload listed in the `.txt`.
It may also hold the sync word, a length byte or the CRC. Two more checks
matter as much:

- **No false readings.** Bytes shown where nothing was sent, or a frame named
  as the wrong kind. The bare carrier, the noise before each frame, and the
  FLRC recordings with no findable packet are useful for this.
- **Robustness.** Scale a strong recording down and add Gaussian noise to reach
  a set SNR in the frame's own width, then decode again. A box drawn too wide,
  too late or too early is another test.

### What the current decoder does

The current decoder is `src/signal_analyze_core.cpp` in
`ESP32-P4-RTL-SDR-app_fable`, as on the P4 on 2026-11-18. It runs in AUTO with
no settings, except for the implicit-header LoRa frames (SF6 and one SF7),
which carry no header to read. It is given a box in frequency around the frame
and the whole recording in time.

| Set | Decoded |
| --- | --- |
| Variations, good level | 305 of 307 frames with data |
| Variations, poor level | 303 of 307 |
| Variations with noise added to 15 / 10 / 6 / 3 dB (two noise seeds each) | 575 / 467 / 258 / 140 of 600 |
| FLRC packets, alone with 4 ms either side | 270 of 273; 254 / 222 / 142 with noise to 10 / 6 / 3 dB |

The weakest areas are:

- MSK and GMSK in noise (5 of 62 at 10 dB);
- GFSK below 10 dB;
- 4-FSK and 8-FSK below 10 dB;
- BPSK at low rates;
- OOK below 6 dB;
- implicit-header LoRa in AUTO;
- LoRa that hops frequency (variations 305 and 306, never decoded);
- frames whose preamble the box cuts off.

A second decoder written as a trial, not adopted, reached 572 / 389 / 206 of
600 at 10 / 6 / 3 dB on the same frames, so there is room. A matched or
coherent MSK receiver is the clearest gap.

## Not included

- **Amazon Sidewalk.** Sidewalk beacons recorded from the air
  (`validation/sidewalk-corpus`) are from other people's gateways, and their
  bytes come from a receiver, not from a sender.
- **FLRC that is too fast.** The FLRC captures at 2080 and 2600 kb/s were
  made from the LR2021's demo cycle, which records no bytes. They are also
  faster than 2.048 MS/s can carry.
- **Other recordings.** Pager, broadcast and other unknown traffic recorded
  elsewhere in the project is left out.

## Where the files came from

| Here | Source, in the project tree |
| --- | --- |
| `sx1276-variations` | `ESP32-P4-RTL-SDR-app_fable/validation/onair-variations/{good,poor}/recordings` |
| `sx1276-early` | `validation/onair-corpus` |
| `sx1276-lora-sf12` | `validation/sf12-onair`. The transmitter's report wasn't saved for these, so the bytes are from decodes whose LoRa payload CRC checked. |
| `sx1276-lora-narrow` | `validation/lora-recordings` |
| `lr2021-flrc` | `flrc_re/captures/*.sigmf-data` (the same samples; the SigMF metadata there is annotated and is left out here) |

The source folders above are historical provenance paths. Their relevant capture
metadata and annotations are included alongside the published recordings as
`.annotations.json`. The annotation-study PDF in the repository presents the
analyzer results. See `README.md` for the public links and label provenance.
