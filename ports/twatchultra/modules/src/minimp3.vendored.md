# minimp3 (vendored)

- Upstream: https://github.com/lieff/minimp3
- File: `minimp3.h`, taken unmodified 2026-12-04.
- Licence: CC0 1.0 Universal (public domain dedication), stated in the file header.
  Compatible with this project's licensing and attribution rules; the header is
  kept intact and this note records where the file came from.
- Why this one: it is decoded on a 240 MHz Xtensa with no FPU in user tasks and
  no data cache, so the decoder must be integer-only and must not allocate. It
  keeps its large tables as `static const` (they stay in the module's read-only
  flash and cost no RAM), needs no libc beyond memcpy/memset/memmove/memcmp
  (provided by `modshim.c`), and decodes into a caller-owned `mp3dec_t`, which
  is 6,668 bytes measured with this toolchain's struct rules.
- Not modified. If it ever must be patched, record the change here.
