# Raw I/Q recordings and annotations

[Download the complete dataset ZIP](https://github.com/thefatmoop/rf-scope-p4-c5/releases/download/iq-dataset-v1/rf-scope-iq-dataset-v1.zip) · [Release page](https://github.com/thefatmoop/rf-scope-p4-c5/releases/tag/iq-dataset-v1) · [Manifest](manifest.csv) · [ZIP checksum](https://github.com/thefatmoop/rf-scope-p4-c5/releases/download/iq-dataset-v1/SHA256SUMS.txt)

783 bench-transmitter recordings captured by a Nooelec RTL-SDR through an ESP32-P4. The raw I/Q totals **1,067,908,712 bytes (1,018.44 MiB)**. The largest recording is **4 MiB**. Each recording has a matching `.txt` description; 780 also have original capture metadata or annotations in `.annotations.json`.

The ZIP is hosted as a repository Release asset. This keeps the raw recordings available without adding about 1 GiB to every source checkout. The descriptions, annotations, manifest, and checksums are also committed here for browsing and version tracking. Extract the ZIP to get an `iq-dataset-v1/` directory containing the complete matching tree, including `.cu8` files.

## Contents

| Set | Recordings | Raw I/Q, MiB | Annotation content |
| --- | ---: | ---: | --- |
| `sx1276-variations/good/` and `poor/` | 616 | 479.86 | Frequency boxes, modulation settings, transmitted payloads, receiver settings |
| `sx1276-early/` | 27 | 29.98 | Transmitter reports and receiver metadata |
| `sx1276-lora-sf12/` | 12 | 21.35 | Frequency boxes; expected payloads derived from CRC-checked receiver decodes |
| `sx1276-lora-narrow/` | 5 | 4.43 | Frequency boxes and transmitter reports |
| `lr2021-flrc/` | 120 | 480.00 | Packet timing, frequency edges, reference decode labels and field boundaries |
| `lr2021-lf/910MHz/` | 3 | 2.82 | Transmitter and capture descriptions in `.txt`; no separate packet annotations |

The first 780 recordings correspond to the sets in the [annotation study](https://github.com/thefatmoop/rf-scope-p4-c5/blob/main/docs/ANNOTATION-STUDY.pdf). The three LR2021 LF-path recordings are an additional set, outside that study. The manifest marks this explicitly.

## Read a recording

`.cu8` is unsigned 8-bit interleaved I/Q, with no header: I, Q, I, Q, and so on. Subtract 127.5 from each channel. Two bytes form one complex sample. Use the sample rate and center frequency from the matching description or manifest; they vary between recordings. Some recordings are the receiver's raw stream, while narrower views use the P4's stored, decimated stream.

```python
from pathlib import Path
import csv
import numpy as np

root = Path("iq-dataset-v1")
with (root / "manifest.csv").open(newline="", encoding="utf-8") as f:
    row = next(csv.DictReader(f))

iq = np.fromfile(root / row["file"], dtype=np.uint8).astype(np.float32)
iq -= 127.5
samples = iq[0::2] + 1j * iq[1::2]
sample_rate_hz = int(row["sample_rate_hz"])
center_frequency_hz = int(row["center_frequency_hz"])
```

Install NumPy for this example. See [dataset notes](DATASET-NOTES.md) for transmitter settings, frame layouts, receiver behavior, and historical decoder results.

## Understand the annotations

The manifest associates each `.cu8` with its `.txt` and, where available, `.annotations.json`. It also records byte count, SHA-256, sample rate, center frequency, duration, annotation type, and payload-reference provenance.

- **Descriptions (`.txt`)** state sample format, receiver and transmitter settings, modulation, framing, and expected payload bytes. They are useful independently of the analyzer's output.
- **SX1276 metadata** retains the original JSON fields. `rate` is complex samples per second; `loHz` is the absolute RF frequency at zero baseband frequency. `lowHz` and `highHz`, where present, are absolute frequency-box edges in Hz. Variation recordings include both `tight` and `roomy` boxes. These files do not all provide burst start/end labels in time.
- **FLRC metadata** retains the original SigMF-shaped `global`, `captures`, `annotations`, and `flrc:generator_events` objects. `core:sample_start` and `core:sample_count` count complex samples, not bytes. Frequency edges are absolute Hz. `flrc:marks` contains estimated field-boundary sample positions. The files use `.annotations.json` here and pair with `.cu8` through the manifest; they are not a conventional `.sigmf-data`/`.sigmf-meta` file pair.
- **Reference labels have different origins.** Most expected payloads come from transmitter reports/settings. The SF12 set uses CRC-checked receiver decodes because its transmitter reports were not saved. FLRC packet labels and boundaries are receiver-derived estimates, not independent manual ground truth. Seven low-gain FLRC captures have no successfully found packet, as their descriptions explain.

The study documents the November 18, 2026 AUTO analyzer development snapshot. Its results are not a claim that the current downloadable firmware bundle contains that analyzer or reproduces every study score. [Decoder constraints](DECODER-CONSTRAINTS.md) describe the historical development target. The corpus has no predefined training/test split; related good/poor settings and repeated payloads should be grouped when designing an evaluation.

## Verify the download

First compare the ZIP's SHA-256 with the release's [SHA256SUMS.txt](https://github.com/thefatmoop/rf-scope-p4-c5/releases/download/iq-dataset-v1/SHA256SUMS.txt), also saved in this repository as `DOWNLOAD-SHA256SUMS.txt`. In PowerShell:

```powershell
Get-FileHash -Algorithm SHA256 .\rf-scope-iq-dataset-v1.zip
```

After extraction, `SHA256SUMS.txt` covers every included recording, description, annotation, and document except the checksum file itself. With a compatible checksum utility, run `sha256sum -c SHA256SUMS.txt` inside `iq-dataset-v1/`. The ZIP contains a copy of the project license.

The sample bytes were preserved exactly and checked against the original capture associated with each imported annotation. Local network addresses were removed from the FLRC hardware-description fields. The package contains the bench corpus; unrelated pager, broadcast, and unknown-traffic capture collections are excluded.

## License

These project recordings, descriptions, and annotations are published under GPL-3.0-or-later, consistent with the project. See the repository [LICENSE](https://github.com/thefatmoop/rf-scope-p4-c5/blob/main/LICENSE), or the `LICENSE` included in the download. Hardware and software credits are in [THIRD_PARTY.md](https://github.com/thefatmoop/rf-scope-p4-c5/blob/main/THIRD_PARTY.md).
