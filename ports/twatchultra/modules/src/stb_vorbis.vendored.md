# stb_vorbis (vendored)

- Upstream: https://github.com/nothings/stb
- File: `stb_vorbis.c`, v1.25, taken unmodified 2026-12-04.
- Licence: public domain (dual public-domain / MIT, stated in the file header).
  Compatible with this project's licensing and attribution rules; the header is
  kept intact and this note records where the file came from.
- Why this one: it is the only widely used Ogg Vorbis decoder that is a single
  file with no external dependencies beyond libm. Measured on this project's
  toolchain: 24,948 bytes of .text, 1,456 of .rodata, and a 2,496-byte worst
  stack frame (so the play task's 24,576-byte stack is ample). Its float path
  compiles to hardware single-precision instructions, which the ESP32-S3 has.
- What it needs from the host, all provided by `modshim.c`: `memcpy`, `memset`,
  `memcmp`, `memmove`, a real `qsort` (it sorts Huffman codewords and floor
  values at setup, and a no-op sort silently produces noise), `abs`, and
  `malloc`/`realloc`/`free`. The three allocator names are renamed in
  `vorbis_impl.c` so they reach the host table's PSRAM-preferring versions.
- It is compiled with `STB_VORBIS_NO_STDIO`; only the pushdata API is used.

## PATCH 1 (2026-12-04): two setup helpers converted from double to float

**What changed.** `float32_unpack()` and `lookup1_values()` now use `float` and
the `f`-suffixed math functions (`ldexpf`, `floorf`, `powf`, `logf`, `expf`)
instead of `double` and the double versions. Nothing else in the file is
touched.

**Why it was necessary.** The ESP32-S3's FPU is single-precision only, so every
double operation compiles to a libgcc soft-float call. libgcc's double routines
carry their constants in `.literal` sections, and this blob's linker script must
place those in the data window at 0x3cca0000 while the code runs from the
instruction window at 0x42aa0000. `l32r` cannot span that distance, so the link
failed with "dangerous relocation: l32r: literal target out of range" from
`ieee754-df.S`. Single-precision arithmetic compiles to hardware instructions
and needs nothing from libgcc at all.

**Why it is safe here, stated precisely.** `float32_unpack` scales a 21-bit
mantissa, and 21 bits is exact in a 24-bit float significand, so the conversion
loses nothing. `lookup1_values` compares a codebook's entry count against
`pow(r, dim)`; entry counts are many orders of magnitude below 2^24, and the
function validates its own answer with the same `pow` it computes with, so
consistency is what matters there rather than exactness.

**How it was checked.** The patched file was compiled for the host and its
output compared against ffmpeg on four streams (q1, q5, q10 and 8 kHz mono):
durations exact to the sample and RMS agreeing to within 0.0003 dB on all four.

**What is still double.** stb_vorbis's seek path, which this module never calls —
decoding is forward-only through the pushdata API. Its libgcc symbols are
satisfied by forwarders in `modshim.c` that route to the firmware's own copies;
they exist to satisfy the linker for exported functions that are never entered.
