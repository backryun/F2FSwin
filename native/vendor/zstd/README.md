# Zstandard 1.6.0 decompressor

This directory contains the single-file decoder generated with the upstream script from the [official v1.6.0 release](https://github.com/meta/zstd/releases/tag/v1.6.0). The [BSD license](LICENSE) accompanies the source and binary distribution. The generated file has no local source edits.

| File | SHA-256 |
|---|---|
| [zstd-1.6.0.tar.gz](https://github.com/meta/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz) | `2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8` |
| [zstddeclib.c](zstddeclib.c) | `1b80e112ca250b11239d79409d960845d0309b9b75408f250772473bc2037756` |
| [LICENSE](LICENSE) | `7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8` |

From the extracted archive's `build/single_file_libs` directory, generate the decoder as follows. Copy `LICENSE` from the archive root.

```powershell
uv run --no-project -- python -I combine.py -r ../../lib -x legacy/zstd_legacy.h -o zstddeclib.c zstddeclib-in.c
```

The [F2FS wrapper](../../f2zstd.c) builds the decoder with assembly, dynamic BMI2, legacy support and tracing disabled. It uses a caller-owned, 8-byte aligned static context, checks the window against the cluster size, refuses dictionary IDs and extra frames, and requires exact output. The wrapper initializes a fresh context for each frame. The driver has no runtime dependency on the user-mode DLL.

## Optional reference checks

The [reference test](../../tests/test_zstd_reference.py) and [image generator](../../tests/make_zstd160_fixture.py) use the x64 user-mode library supplied by the upstream project. The ordinary core tests and packaged VM fixtures need no separate Zstd installation.

| Test input | SHA-256 |
|---|---|
| [zstd-v1.6.0-win64.zip](https://github.com/meta/zstd/releases/download/v1.6.0/zstd-v1.6.0-win64.zip) | `d1b4337932739f4dca65c9e98517d1dc6724d6f378dfff2ebb0ead81b9e6d4f2` |
| `dll/libzstd.dll` from that archive | `b6b5dde0f586616b7962ea53e47473e90f22ec800c991b23357593e9410059e0` |

In a PowerShell session, set `$reference` to the full path of the extracted DLL. Run these commands at the project root. To compare a previous test build, append `--previous` and the earlier DLL path to the reference test. The generator checks the two packaged replacement blocks against the frame it creates and writes a new full image at a previously unused path.

```powershell
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/test_zstd_reference.py .lab/native_tests/f2core-tests.dll $reference
uv run --no-project -- python -I native/tests/make_zstd160_fixture.py $reference .lab/cluster-z160.img.gz
```
