# F2FSwin

F2FSwin is a driver for the Flash-Friendly File System (F2FS) on Windows x64.
It lets you browse F2FS volumes in File Explorer and copy files to another
drive. Volumes are read-only unless you [allow writing](manager/README.md#writing)
for one of them. The driver runs in the Windows kernel without WSL or WinFsp.

**Experimental.** Testing so far has used virtual disks in a Windows 11
Hyper-V guest. Use a disposable copy of a trusted volume. The driver does
not enforce Linux ownership, permissions or ACLs. Writing is new, so make
a backup before you allow it.

## Supported volumes

F2FSwin supports single-device volumes with 512 blocks per segment. The
[test volumes](tests/fixtures) come from Linux versions between 5.10 and 7.4.
It reads 4 KiB and [16 KiB blocks with ordinary or packed segment summaries](native/README.md#segment-summaries).
Unmount the volume cleanly on Linux when possible. After an unexpected
shutdown, F2FSwin [reconstructs what programs had saved](native/README.md#read-only-recovery)
since the last checkpoint. It leaves the disk unchanged until you
[allow the recovery](manager/README.md#writing), and the volume is writable
after that. If recovery requires an unsupported operation, the driver refuses
the mount. Use Linux to recover a separate copy.

F2FSwin can also mount [images made with `mkfs.f2fs -O ro`](native/README.md#read-only-images)
that omit the segment summary area. It checks their allocation maps at
mount time. The main area can be up to 72 GiB with 4 KiB blocks or
288 GiB with 16 KiB blocks.

The driver reads regular files, including inline data and sparse files.
Windows applications can [query allocated ranges](native/README.md#sparse-files)
to skip holes when copying a sparse file to another volume.
It decompresses LZO, LZO-RLE, LZ4, LZ4HC and Zstandard clusters. Cluster
sizes range from 16 KiB to 1 MiB on 4 KiB volumes and from 64 KiB to 4 MiB
on [16 KiB volumes](tests/fixtures/wide-7.3.8.txt).

In directories marked for casefolding (`+F`), F2FSwin uses the volume's
Unicode 12.1 rules. For example, opening `STRASSE.TXT` can find `Straße.txt`.
Directory listings preserve the original spelling.

Hard links share a file ID. Use [`fsutil hardlink list`](native/README.md#hard-links-and-symbolic-links)
to see the paths to a file. F2FSwin follows symbolic links within the
mounted volume. An absolute target such as `/data.bin` starts at the root
of that volume. Link targets use exact spelling outside `+F` directories.
On writable volumes, `mklink` creates both kinds of links.

Windows applications can read Linux `user.*` [extended attributes](native/README.md#extended-attributes)
on files and directories, and change them on writable volumes. For example,
`user.note` appears as `USER.NOTE`. Copies of a file keep them.

To inspect an inode, run [Get-F2FSwinStat.ps1](native/Get-F2FSwinStat.ps1)
with [F2FSwinDrive.cs](native/F2FSwinDrive.cs) in the same folder.
It reports the numeric UID, GID and Linux mode. Use `-NoFollow` for a
symbolic link's own metadata.

```powershell
.\native\Get-F2FSwinStat.ps1 -LiteralPath 'T:\data.bin'
```

To see how many runs of consecutive blocks a file occupies, use
[Get-F2FSwinLayout.ps1](native/Get-F2FSwinLayout.ps1) with the same C#
helper. Add `-Extents` for byte offsets or `-CountOnly` for the total
number of runs, including holes. These [layout queries](native/README.md#file-extents)
support plain files, including sparse files.

```powershell
.\native\Get-F2FSwinLayout.ps1 -LiteralPath 'T:\folder\large.bin'
```

For files protected by [fs-verity](native/README.md#fs-verity), F2FSwin
checks each requested block against the root hash recorded on the volume.
For [compressed files](tests/fixtures/combined-7.3.8.txt), it verifies the
bytes after decompression. Use a trusted image. The driver cannot
authenticate the source of the root hash. Files with built-in signatures
and encrypted files remain unsupported.

Linux allows characters such as `:` and `?` in file names. F2FSwin shows
them as [substitute characters](native/README.md#names-that-windows-cannot-use)
so that Windows programs can list, open and copy these files. The
[F2FS feature table](docs/linux-7.4/features.md)
documents how the driver handles individual flags (in Korean).

## Install

Get `F2FSwin.exe` from the [releases page](https://github.com/backryun/F2FSwin/releases).
It installs the driver, turns it on and off and removes it. You need Windows
11 24H2 or later on an x64 PC.

The driver has a test signature, so Windows needs Secure Boot off and test
signing on. The program guides you through both and puts them back when you
remove it. Read the [guide](manager/README.md) before you start. It explains
the risks and how to repair a PC that no longer starts.

F2FS disks then show up in Explorer with a drive letter. This includes
[partitions with a Linux type](native/README.md#linux-partitions), which
Windows itself keeps hidden.

## Build

Install Visual Studio 2026 with the x64 C++ tools, the Windows SDK and the
WDK. Both kits must provide `10.0.28000.0`. The [build scripts](native/WindowsKit.ps1)
select the installed kits and print their servicing versions.

Run this command from the repository root in PowerShell 7.

```powershell
pwsh -NoProfile -File .\native\Build.ps1 -Analyze
```

`-Analyze` enables MSVC static analysis. The build writes `f2fswin.sys`,
`f2fswin.inf` and `f2fswin.cat` to `artifacts/native/`. The [INF](native/f2fswin.inf)
defines a demand-start service named `F2FSwin`. The build does not sign or
install the driver.

## Test without loading the driver

The test suite also requires [uv](https://docs.astral.sh/uv/) and Python 3.14 or later.

```powershell
pwsh -NoProfile -File .\native\tests\Run-CoreTests.ps1
pwsh -NoProfile -File .\native\tests\Run-QueryTests.ps1 -Analyze
pwsh -NoProfile -File .\native\tests\Run-DamageTests.ps1
```

The first suite reads the [test images](tests/fixtures) through the same C
parser as the driver. The second checks path resolution and the file,
directory and volume information returned to Windows. The third reads and
changes randomly damaged copies of the images with the address sanitizer of
MSVC. All of them run in user mode.

See [Driver notes](native/README.md) for the read path and test coverage.
The [Hyper-V guide](native/tests/HyperV.md) (Korean) covers test signing and
mounting a disposable virtual disk.

## License

F2FSwin is licensed under the [GNU General Public License, version 3 only](LICENSE)
(`GPL-3.0-only`).

The driver includes [LZ4](native/vendor/lz4/LICENSE) under BSD-2-Clause,
[Zstandard](native/vendor/zstd/LICENSE) under BSD-3-Clause and a
[modified miniLZO](native/vendor/minilzo/README.md) under GPL-2.0-or-later.
The [Unicode tables](native/vendor/unicode/README.md) use the Unicode License v3.
The build copies the license texts to `artifacts/native/licenses/`. When distributing
the driver, include these notices and provide the corresponding source for
that build as required by GPLv3.

Linux material in the [F2FS reference](docs/linux-7.4/README.md) retains
its upstream license terms.
