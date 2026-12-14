# Zstandard 1.5.7 decompressor

This directory contains the decoder amalgamation from the official [Zstandard 1.5.7 release](https://github.com/meta/zstd/releases/tag/v1.5.7). The BSD license option is used and the [upstream BSD license](LICENSE) accompanies the source and binary distribution.

| File | SHA-256 |
|---|---|
| Release archive `zstd-1.5.7.tar.gz` | `eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3` |
| `zstddeclib.c` | `06401e2078c8111752bc9ec351b995026c467a4b5df1f1602dbad0b5de72384b` |
| `LICENSE` | `7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8` |

From the extracted release's `build/single_file_libs` directory, generate the unchanged amalgamation with the upstream script. Copy `LICENSE` from the archive root.

```powershell
uv run --no-project -- python -I combine.py -r ../../lib -x legacy/zstd_legacy.h -o zstddeclib.c zstddeclib-in.c
```

The [F2FS wrapper](../../f2zstd.c) builds the decoder with assembly and dynamic BMI2 disabled. It uses one caller-owned static decoder context, rejects dictionaries and extra frames, limits the window to the cluster size and requires exact output. The driver uses the WDK memory functions. The Windows x64 compiler can generate SSE instructions for ordinary integer operations and copies.
