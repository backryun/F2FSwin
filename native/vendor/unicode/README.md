# Unicode 12.1.0 data

F2FS encoding ID 1 fixes the file name comparison tables at Unicode
12.1.0. The driver uses [ucd_12_1.h](ucd_12_1.h) generated directly from
the [Unicode Character Database](https://www.unicode.org/Public/12.1.0/ucd/)
under the [Unicode license](LICENSE). The Windows and Python Unicode
versions do not affect generation or lookup.

[generate.py](generate.py) checks the SHA-256 of each input before use.
It expands canonical decompositions from `UnicodeData.txt` and the C and F
mappings from `CaseFolding.txt`. The property ranges contain canonical
combining classes and the default ignorable characters from
`DerivedCoreProperties.txt`. [f2unicode.c](../../f2unicode.c) decomposes
Hangul syllables and orders combining marks at lookup time.

## Reproduce the tables and compare with Linux

From the repository root, download the three inputs and the optional
normalization test data. Use a fresh directory.

```powershell
$ucd = New-Item -ItemType Directory -Path .lab/ucd-12.1.0
foreach ($file in 'UnicodeData.txt','CaseFolding.txt','DerivedCoreProperties.txt','NormalizationTest.txt') {
    Invoke-WebRequest "https://www.unicode.org/Public/12.1.0/ucd/$file" -OutFile (Join-Path $ucd $file)
}
uv run --no-project -- python -I native/vendor/unicode/generate.py $ucd --check
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/test_casefold.py .lab/native_tests/f2core-tests.dll --normalization-test (Join-Path $ucd NormalizationTest.txt)
```

Omit `--check` to regenerate the header. The optional test compares
SHA-256 digests of keys from Linux 7.3.8 `utf8_casefold` with a 255-byte
destination and the UTF-8 12.1.0 tables. The first digest covers every
Unicode scalar from U+0001 to U+10FFFF in order, skipping surrogates.
The second covers all five columns of each data row in
`NormalizationTest.txt`, in file order. Each key contributes one byte
for its length followed by its UTF-8 bytes, without a terminator.
The reference values cover the Linux file name lookup rules.
