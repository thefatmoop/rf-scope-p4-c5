> Historical development notes for the November 18, 2026 analyzer used in the annotation study. These describe that development build, not the current downloadable firmware bundle.

# Compute and memory budget for a decoder on the ESP32-P4

The decoder ("analyzer") runs in two places, built from the same C++ source
(`src/signal_analyze_core.cpp`, about 2800 lines):

1. **On the ESP32-P4 itself**, for PAUSE AND DECODE on the device and for
   LIVE DECODE AUTO, which analyzes bursts as they arrive. This is the tight
   one, and everything below is about it unless a line says otherwise.
2. **In the browser**, compiled to WebAssembly (`web/analyze.wasm`, 171 kB,
   run in a Web Worker). That copy sizes its memory to the box and has a PC's
   CPU, so it is limited mainly by the browser tab.

A new decoder has to fit case 1 and give the same answers in case 2, since the
same results are expected from either.

## The hardware

| | |
| --- | --- |
| CPU | ESP32-P4, two RISC-V cores (rv32imafc) at 400 MHz |
| Floating point | **Single precision only.** There is no double-precision FPU: every `double` operation is a software library call, tens of times slower. Per-sample work must be in `float` or integers. A few doubles per symbol or per burst are fine. |
| Memory | PSRAM (in the chip package, 250 MHz) shared with the LCD frame buffers, the video encoder, the I/Q history ring and networking. The fast internal RAM is nearly all taken (about 85 KiB free when idle) and must not be used by the decoder. |
| Receiver | RTL-SDR over USB at up to 2.048 MS/s recorded, 8-bit I/Q |
| RTOS | FreeRTOS at 1000 Hz tick; task watchdog of 5 s on core 0 |

## What the decoder gets

- **Input.** The box a person drew on the waterfall: a frequency range and a
  time range of the stored I/Q.
  - LIVE DECODE AUTO gets a burst the P4 cut out itself.
  - The input is unsigned 8-bit I/Q at the stored rate: 32 to 256 kS/s for
    views of 200 kHz and narrower (already decimated), 1.024 MS/s for 500 kHz,
    2.048 MS/s for 1 and 1.6 MHz views.
- **History.** It is a 4 MiB ring (2 MiB if PSRAM is short), so about 1 s at
  2.048 MS/s, 2 s at 1.024 MS/s, and 8 to 65 s for the narrow views. Nothing
  is stored above 2.048 MS/s: at 2.4 MS/s the receiver began dropping USB
  blocks.
- **Signal width.** The widest signal it can see is about 1.2 MHz (the 1.6 MHz
  view). FLRC at 2080 and 2600 kb/s is out of reach.
- **Output.** At most 4 results per box, 512 bytes and 8192 symbols per burst.
  The results come back as JSON with modulation, rate, SNR, confidence, bytes
  and a note.

## Memory while analyzing

| Item | Budget |
| --- | --- |
| Work memory | Up to **9 MiB**, taken only while an analysis runs and handed back afterwards. The P4 always leaves 3 MiB of PSRAM free. With a browser using the video page it has been as low as 6.9 MiB, and LIVE DECODE needs 6 MiB free to start. |
| How it is taken | **Seven separate blocks, not one**: PSRAM is fragmented (with 12 MiB free, the largest block has been 4.3 MiB). One block holds the fixed tables, and six hold equal-length float arrays. |
| Fixed tables | 914.6 kB (`Engine::tableBytes()`: FFT twiddles, LoRa chirps, filters ...) |
| Per filtered sample | Six floats (24 bytes), so 9 MiB holds about **340,000 filtered samples** |
| Stack | The analysis task has **12 KiB** of stack (in PSRAM). The current decoder's deepest call path uses about 7 kB. Large arrays must not go on the stack. |
| Code | 122.7 kB at -O3 for the P4. The firmware is 3.4 MB in a 6 MB slot, so there is room, but code size has been tracked. |

What the 340,000-sample limit means:

- **Box filtering.** The box is filtered and decimated so the stored rate is
  at least 1.25 times the box width.
- **Longest boxes, by view and box width:**

  | View | Box width | Longest box |
  | --- | --- | --- |
  | 200 kHz or narrower | 103 kHz or wider | 1.3 s |
  | 500 kHz | 205–410 kHz | 0.65 s |
  | 1–1.6 MHz | 410–820 kHz | 0.33 s |

- **Longer boxes.** The P4 first finds the bursts in a longer box and
  analyzes only them. A burst that is still too long is filtered to its own
  width and resampled down, never below 1.25 times that width.
- **LoRa SF12.** A 25-byte SF12 frame is about 370,000 samples at two samples
  per chip, so on the P4 it is decoded at one sample per chip. At 7.8 and
  500 kHz that is marginal; the browser, with more memory, always decodes
  them.

## Time

- **Where it runs.** The analysis runs on whatever CPU the receiver leaves
  free, at the lowest application priority:
  - At views of 500 kHz and narrower it runs on core 0, beside the receiver's
    spectrum task.
  - At 1 MHz and wider the spectrum task takes about 85% of core 0, so the
    analysis moves to core 1 at priority 0 and gets that core's idle time, about
    40%.
  - One analysis runs at a time.
- **Yielding.** Long loops must call `yield()` at least every 100 ms or so. On
  core 0 the worker waits for the idle task so the 5 s task watchdog is fed.
- **Measured on the P4:**

  | Case | Time |
  | --- | --- |
  | A 0.6 s box at a 500 kHz view | 2.5–5 s |
  | 1.3 s of LoRa SF11 | about 10 s |
  | A 0.33–0.6 s box at a 1 MHz view | 9–21 s |
  | FLRC boxes at 1.6 MHz (0.45–0.95 s, 2 MHz wide) | 11–43 s, mostly the box filter |
  | LoRa SF10 / 500 kHz in LIVE DECODE | 28.5 s |
  | A 7 s narrow LoRa box | about a minute before the recent speed work |
  | LIVE DECODE AUTO, an FLRC burst at a 1 MHz band | about 22 s per analysis |

  The display must stay at about 27 fps throughout, and it has.
- **On a PC.** The same code in WebAssembly takes a median of 37 ms per box,
  1.5 s at worst, over 3014 boxes.
- **Profiling.** The decoder reports a time per stage (17 stages: box filter,
  burst finder, LoRa, FLRC, FSK clock, ...), which shows where P4 time goes.
  The same SF12 boxes took 0.2–0.6 s in the browser and 11–36 s on the P4,
  so the P4 is about 30 to 60 times slower than a PC on this code.

## How the current decoder is built to fit

- **One box filter.** It shifts, low-passes and decimates the box once, by a
  whole number, to at least 1.25 times the box width (often near twice it). Everything after works on that
  stream, in six float arrays reused by the stages.
- **Integer and float arithmetic.** The box filter's DC sum is in integers, the
  resampler is fixed-point, the clock refinement is in single precision, and
  the chirp tables are precomputed.
- **AUTO tries readers in order.** LoRa first, then FLRC (only for bursts
  100 kHz or wider), then the FSK, OOK, PSK and multi-tone readers. A burst
  that is clearly not a kind skips that reader early.
- **Coarse-to-fine searches.** The FLRC search steps a third of a bit at a
  time. An 800 ms box full of the receiver's DC once spent 35 s in FLRC alone
  before that change.
- **Little is kept per burst.** Bursts are found from block power, and each
  burst is analyzed in place.

## What a better decoder should keep

- **Same input and output.** A box of 8-bit I/Q in; JSON results out. The page
  and the HTTP API depend on the fields.
- **Same budget.** 9 MiB in up to seven blocks, a 12 KiB stack, single
  precision per sample, `yield()` in long loops, and no internal RAM.
- **No more time on the P4** for the common cases, measured there: the PC's
  speed says little about the P4, whose double precision is in software.
- **No new false readings.** Pure noise, the quiet stretch before a frame and
  a bare carrier must give no bytes.
- **Honest confidence.** Readings at 0.9 or over were wrong 6 times in about
  800.
- **No regressions.** Every clean recording in this folder that decodes today
  should still decode.

A trial second decoder (not adopted) gives a sense of the cost of doing
better: it decoded about a third more frames in noise for 4.5% more PC time,
51 kB more code and 1.8 kB more stack. It was never run on the P4.
