# LZ4 1.11.1

The three files below are byte-for-byte copies from the `lib` directory of the [official v1.11.1 release](https://github.com/lz4/lz4/releases/tag/v1.11.1) at [commit aa4647f](https://github.com/lz4/lz4/tree/aa4647fad575d01a874aaaadcdbe8e6a40e072f5/lib). Include the [BSD 2-Clause license](LICENSE) with the source and binary.

| File | SHA-256 |
|---|---|
| [lz4-1.11.1.tar.gz](https://github.com/lz4/lz4/releases/download/v1.11.1/lz4-1.11.1.tar.gz) | `683fed08a844ad012196381e40badf80c0bbe4962959761416d41c9e67d77ec7` |
| [lz4.c](lz4.c) | `2e58f124f1032f15aecc99772b7de624c4289245729fa5403506f00b06a54937` |
| [lz4.h](lz4.h) | `c204caad0638a12c9ce80831094ec8fffb34aa57e74307067b08fc9452fc2611` |
| [LICENSE](LICENSE) | `8b58c446121a109ccf32edc094bba3010a3d85e4ee3702950db55e4d3e87736c` |

The [Windows wrapper](../../f2lz4.c) uses `LZ4_FREESTANDING` and the WDK memory routines. It calls `LZ4_decompress_safe` for independent LZ4 and LZ4HC blocks. There is no runtime DLL dependency on LZ4. The driver accepts only an exact output length and retains two checks on the input stream. It rejects a zero match offset as required by the [block format](https://github.com/lz4/lz4/blob/v1.11.1/doc/lz4_Block_format.md). It also requires a zero low nibble on the final token to match the Linux writer. This second restriction is stricter than the upstream decoder.

The release combines compression and decompression in one C file. `LZ4_MEMORY_USAGE=10` keeps the unused compressor's hash table small during compilation. The linker drops the compression paths. After building, inspect `.lab/native_obj/f2fswin.map` for the retained functions. MSVC's C6385 diagnostic on the copy at line 580 is suppressed within the vendor include. Bytes 0 through 3 of the eight-byte array are initialized by the preceding two copies. Review the analyzer output and the [boundary tests](../../tests/test_lz4.py) when updating this source.

## Optional reference test

Use an x64 Visual Studio developer shell. From the official archive's extracted `lib` folder, build a separate user-mode DLL, including the HC encoder. Keep it outside the driver package.

```powershell
cl.exe /nologo /std:c17 /O2 /W4 /WX /LD lz4.c lz4hc.c /Fe:reference.dll /link /EXPORT:LZ4_versionNumber /EXPORT:LZ4_compress_default /EXPORT:LZ4_compress_fast /EXPORT:LZ4_compress_HC /EXPORT:LZ4_decompress_safe /EXPORT:LZ4_compressBound
```

Set `$reference` to the full path of this DLL. Run from the project root. The optional `--previous` argument accepts a separate test DLL built from the previous driver sources to compare success flags and output bytes.

```powershell
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/test_lz4_reference.py .lab/native_tests/f2core-tests.dll $reference
```
