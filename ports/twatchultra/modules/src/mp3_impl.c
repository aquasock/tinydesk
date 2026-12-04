/*
 * mp3_impl.c - the one translation unit that compiles minimp3's implementation.
 *
 * WHY ITS OWN FILE. minimp3.h is 1,948 lines and most of the table data is
 * generated inline; compiling the implementation next to mod_entry() would make
 * one enormous object and put the tables and the dispatch in the same section.
 * Kept apart, the linker still places everything in the module's .text and
 * .rodata, so nothing about the flash cost changes -- this is a build-hygiene
 * choice, not a memory one.
 *
 * WHAT IT NEEDS FROM OUTSIDE, all provided by modshim.c because a blob cannot
 * resolve a libc symbol: memcpy, memset (through the host table) and memcmp,
 * memmove (implemented locally). Nothing else -- minimp3 allocates nothing, and
 * its large tables are `static const`, so they stay in the module's read-only
 * flash and cost no RAM at all.
 */
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3          /* MP1 and MP2 are not in this library */
#include "minimp3.h"
