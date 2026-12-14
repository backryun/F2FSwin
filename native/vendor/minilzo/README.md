# miniLZO 2.10

Copyright (C) 1996-2017 Markus Franz Xaver Johannes Oberhumer

[miniLZO](https://www.oberhumer.com/opensource/lzo/) is distributed under
GPL-2.0-or-later. The original notices and [COPYING](COPYING) are included.
F2FSwin uses the GPLv3 option and distributes the driver under GPL-3.0-only.

## Source and changes

The [upstream archive](https://www.oberhumer.com/opensource/lzo/download/minilzo-2.10.tar.gz)
has SHA-256 `eb4ce543aad19533c83550746e0e9d7bcf716b35a42429e3ba17d60fa0f3e47a`.
The headers and COPYING are unchanged. The upstream SHA-256 of minilzo.c
before the local changes is
`489430d9a4290082dc5c2b90bb67822586f985a12353e3a1368e633fa4136dd6`.

F2FSwin modified minilzo.c on 2026-12-14. These changes remain available
under GPL-2.0-or-later. The decoder widens three byte operands to
`lzo_uint` before shifting to avoid MSVC warning C6297. Look for
`F2FSWIN_LZO` in the safe decoder for the stream format changes.
The driver accepts ordinary LZO1X streams and version prefixes 0 and 1.
For version 1 it decodes zero runs with the trailing literal count specified
by the [Linux LZO stream documentation](https://docs.kernel.org/staging/lzo.html).
It requires the canonical end marker `11 00 00` for both formats.

The F2FSwin wrapper compiles the freestanding, bounds-checked decoder only.
The driver supplies separate input and output buffers and requires the
decoded size to equal one complete F2FS cluster. No codec heap, working
memory or external DLL is required.
