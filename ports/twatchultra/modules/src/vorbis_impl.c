/*
 * vorbis_impl.c - the translation unit that compiles stb_vorbis.
 *
 * WHY ITS OWN FILE, AND WHY THE -D DEFINES LIVE HERE RATHER THAN IN THE
 * MAKEFILE. stb_vorbis allocates through plain malloc/realloc/free, and inside
 * this blob those must reach the host table's PSRAM-preferring versions --
 * a codebook set is 160 to 215 KiB and the internal pool is about 76 KiB. The
 * three #defines below rename the decoder's calls to shim functions, so the
 * renaming is visible where it happens and cannot be lost by a build rule that
 * forgets a flag.
 *
 * STB_VORBIS_NO_STDIO removes the fopen/fread decoding entry points, which a
 * blob could not use anyway: it has no filesystem. What remains is the pushdata
 * API -- bytes in, one frame out -- which is exactly the module's contract.
 *
 * The file it includes is upstream v1.25, unmodified. See stb_vorbis.vendored.md.
 */
#define STB_VORBIS_NO_STDIO

#define malloc  vorbis_malloc
#define realloc vorbis_realloc
#define free    vorbis_free

#include "stb_vorbis.c"
