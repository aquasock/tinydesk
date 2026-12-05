/*
 * modhost.h - the API a module uses to reach the firmware, and the blob side of
 * the contract.
 *
 * OPTION (a): A TABLE, NOT A SET OF BOUND SYMBOLS.
 *
 * A blob in the `modules` partition is linked at a fixed flash address and has
 * no relocations it can resolve -- it cannot call libc, and it cannot call the
 * firmware by name. Two ways to give it a way back:
 *
 *   (b) bind each function with --defsym malloc=<address>. Simple, but every
 *       blob then breaks the moment the app is rebuilt, because the addresses
 *       move. That defeats the point of a separate, independently updatable
 *       codec partition.
 *
 *   (a) pass ONE table of function pointers. This file is that table.
 *
 * HOW THE BLOB FINDS THE TABLE, given that it executes from READ-ONLY flash and
 * therefore cannot keep a pointer in its own .bss:
 *
 *   1. The firmware declares `const modhost_t *const g_modhost_ptr` in its own
 *      RAM, and fills it at boot.
 *   2. The blob build reads that symbol's ADDRESS out of the app's ELF with nm
 *      and passes it as -DMODHOST_PTR_AT=<addr> (see modules/Makefile).
 *   3. The blob's shim does `*(const modhost_t *const *)MODHOST_PTR_AT`.
 *
 * So the address is DERIVED AT BUILD TIME from the app it will run against,
 * not typed in. It is still an absolute address, and it still moves when the
 * app is rebuilt -- but the blob is rebuilt from the same app in the same
 * breath, which is the honest constraint: A BLOB BELONGS TO THE FIRMWARE BUILD
 * THAT PRODUCED IT. What the table buys is that only ONE address has to be
 * right, not one per library function, and that the module's own code is free
 * of frozen function addresses.
 *
 * A blob may not use libc, initialised globals, or any external symbol other
 * than the ones routed here. Everything else it needs must resolve inside
 * itself.
 */
#ifndef TWATCH_MODHOST_H
#define TWATCH_MODHOST_H

#include <stddef.h>
#include <stdint.h>

/*
 * Bump when anything in this struct or the entry signature changes. A blob
 * built against a different version is refused rather than called, because a
 * table whose layout has shifted turns a call into a jump to garbage.
 */
#define MODHOST_ABI_VERSION 1

typedef struct
{
    uint32_t abi_version;       /* must equal MODHOST_ABI_VERSION */

    /* Memory. The module decodes audio, so these are the four the decoder
     * actually reaches: malloc/free and C++'s operator new/delete both end up
     * here, and the buffers want PSRAM, which is why they are not libc. */
    void *(*malloc)(size_t bytes);
    void (*free)(void *p);
    void *(*malloc_prefer_psram)(size_t bytes);

    /* Strings and buffers. */
    void *(*memcpy)(void *dst, const void *src, size_t n);
    void *(*memset)(void *dst, int c, size_t n);

    /* Logging, so a module can report a problem instead of failing silently. */
    void (*log)(int level, const char *msg);

    /*
     * REALLOC, taken from the reserved tail rather than appended.
     *
     * It arrived with stb_vorbis, which grows its sample buffer with
     * `realloc`. TAKING A RESERVED SLOT IS WHY THE TAIL EXISTS: the struct's
     * size and the offset of every earlier member are unchanged, so the FLAC
     * and MP3 blobs already in the field keep working and MODHOST_ABI_VERSION
     * does not move. A blob that does not read this slot cannot be affected by
     * it; one that does is refused by the version check if the struct ever does
     * change.
     *
     * It prefers PSRAM for the same reason malloc_prefer_psram does -- a Vorbis
     * codebook set is 160 to 215 KiB and this board's internal pool is about
     * 76 KiB -- and reallocating a block that came from PSRAM back into
     * internal RAM would defeat that, so the caps are stated explicitly.
     */
    void *(*realloc)(void *p, size_t bytes);

    /*
     * THE MATH LIBRARY, REACHED THROUGH THE TABLE RATHER THAN LINKED IN.
     *
     * stb_vorbis needs sin, cos, pow, floor, log, exp and ldexp. The obvious
     * move -- link the blob against libm -- DOES NOT WORK HERE, and the reason
     * is worth recording because it looks like a linker bug: newlib's libm.a was
     * compiled WITHOUT -mtext-section-literals, so each function keeps its
     * constants in a separate .literal section. Our linker script sends
     * .literal to the DATA window at 0x3cca0000 while the code runs from the
     * INSTRUCTION window at 0x42aa0000, and an `l32r` cannot reach 1.6 GB. The
     * link fails with "dangerous relocation: l32r: literal target out of range"
     * all over newlib's math sources.
     *
     * Putting the literals in the instruction window instead is not an option:
     * that window is mapped as INSTRUCTIONS and a data read from it faults
     * (exccause 3), which is why .rodata lives in the other partition at all.
     *
     * So the firmware, which links libm perfectly well as part of the app,
     * publishes it here. One pointer to an array of function pointers, indexed
     * by modhost_math_t, keeps the table's growth to a single slot.
     */
    const void *const *math;

    /*
     * libgcc's SOFT-FLOAT AND 64-BIT CONVERSION ROUTINES, for the same reason
     * the math library is here rather than linked in: libgcc's double routines
     * keep their constants in .literal sections that the linker has to place
     * out of l32r's reach of the module's code window.
     *
     * THESE ARE REACHED ONLY BY stb_vorbis's SEEK PATH, which this module never
     * calls -- the module decodes forward with the pushdata API and has no seek
     * at all. The linker still needs the symbols because the seek functions are
     * exported, so they are satisfied here rather than deleting working code
     * from a vendored file.
     *
     * The signatures are the compiler's own; both sides are built by the same
     * toolchain, so a forwarder that passes straight through is ABI-correct.
     */
    const void *const *libgcc;

    /* The table stays 4-byte aligned and pointer-sized throughout; the last
     * slot means adding a function later still does not move any existing one. */
    void *reserved[1];
} modhost_t;

/* Indexes into the libgcc table. Only the shapes stb_vorbis's seek path uses. */
enum
{
    MODHOST_GCC_ADDD = 0,
    MODHOST_GCC_SUBD,
    MODHOST_GCC_MULD,
    MODHOST_GCC_DIVD,
    MODHOST_GCC_GED,
    MODHOST_GCC_GTD,
    MODHOST_GCC_LTD,
    MODHOST_GCC_FIXDFDI,
    MODHOST_GCC_FLOATDIDF,
    MODHOST_GCC_EXTENDSFDF2,
    MODHOST_GCC_TRUNCDSF2,
    MODHOST_GCC_N
};

/*
 * Indexes into the math table above. Double precision, matching C's prototypes,
 * because that is what stb_vorbis's calls promote to.
 */
enum
{
    MODHOST_MATH_SIN = 0,
    MODHOST_MATH_COS,
    MODHOST_MATH_POW,
    MODHOST_MATH_FLOOR,
    MODHOST_MATH_LOG,
    MODHOST_MATH_EXP,
    MODHOST_MATH_LDEXP,
    /* SINGLE PRECISION, and these are the ones that matter. The ESP32-S3's FPU
     * is single-precision only: every double operation in a blob becomes a
     * libgcc soft-float call, and libgcc's double routines carry their constants
     * in .literal sections the linker cannot place within l32r's reach of code
     * at 0x42aa0000. The float variants compile to hardware instructions and
     * need nothing from libgcc at all, which is why the Vorbis decoder is built
     * against these. */
    MODHOST_MATH_SINF,
    MODHOST_MATH_COSF,
    MODHOST_MATH_POWF,
    MODHOST_MATH_FLOORF,
    MODHOST_MATH_LOGF,
    MODHOST_MATH_EXPF,
    MODHOST_MATH_LDEXPF,
    MODHOST_MATH_N
};

/*
 * The entry point of a module. Deliberately narrow: a blob that decodes audio
 * is asked to do one thing, and a wider signature would make the first
 * integration a test of argument marshalling rather than of the decoder.
 *
 * `out` and `in` are caller-owned; the module never allocates the caller's
 * buffers, which is what keeps a blob's memory use visible to the firmware
 * that has to live within the budget.
 */
typedef struct
{
    /*
     * TEARDOWN: in == NULL and in_len == 0 asks the module to destroy what it
     * built in `state` and release everything it allocated through the table.
     * The caller frees `state` itself, afterwards. See MODLOAD_ABI_VERSION 3.
     */
    const uint8_t *in;
    size_t in_len;
    size_t *consumed;           /* out: bytes the module used */

    int32_t *pcm;               /* caller-allocated, interleaved */
    size_t pcm_capacity;        /* samples available in pcm */
    size_t *pcm_samples;        /* out: samples written */

    /*
     * THE MODULE'S OWN STATE, and the caller allocates it.
     *
     * A blob executes from read-only flash and has no .bss, so it cannot keep a
     * decoder object or even a pointer to one. Rather than pin a fixed address
     * in the firmware's RAM -- which would be another build-time constant to
     * keep in step -- the caller hands the module a block and the module places
     * whatever it needs inside it. That also keeps the cost visible to the
     * firmware that has to live within the budget.
     *
     * `state_size` must be at least what the module asks for; the module
     * returns MODCALL_ERROR rather than overrunning.
     */
    void *state;
    size_t state_size;
} modcall_t;

/* Return codes a module entry may give. */
#define MODCALL_OK           0
#define MODCALL_NEED_INPUT   1
#define MODCALL_END          2
#define MODCALL_ERROR      (-1)

typedef int32_t (*mod_entry_fn)(modcall_t *call);

/* Firmware side only: filled at boot and pointed at by g_modhost_ptr. */
const modhost_t *modhost_table(void);

/*
 * The published table pointer. Its ADDRESS is part of the module build contract
 * (modules/modaddr.h, derived from this app's ELF), so modload_prepare()
 * compares the address a blob recorded against this one and refuses a mismatch.
 */
extern const modhost_t *const volatile g_modhost_ptr;

/*
 * Bytes and blocks the module has asked this table for and not yet given back.
 *
 * A module cannot be inspected from the outside, and its leak looks like
 * something else entirely: micro-flac's working buffer is allocated through
 * this table, and without a teardown it leaked 41 KB of PSRAM per track, which
 * surfaced as a player that stopped after four or five songs with a misleading
 * "no amplifier". These two numbers make that visible per track.
 */
size_t modhost_live_bytes(void);
size_t modhost_live_blocks(void);

#endif
