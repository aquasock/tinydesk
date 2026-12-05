/*
 * modshim.c - the blob side: route every external symbol through the host table.
 *
 * This file is compiled INTO the module, not into the firmware. It is what the
 * decoder's `malloc`, `operator new`, `memcpy` and friends resolve to, so the
 * decoder itself needs no knowledge that it is running from a flash partition
 * behind an API table.
 *
 * HOW IT FINDS THE TABLE. `MODHOST_PTR_AT` is the address of the firmware's
 * `g_modhost_ptr`, injected by modules/Makefile from the app's ELF (`nm`), so
 * it is derived from the firmware this blob is built against rather than typed
 * in by hand. See modhost.h for why the blob cannot simply keep a pointer: it
 * executes from read-only flash.
 *
 * WHAT IS NOT SHIMMED. `__ashldi3` and `__ashrdi3` come from libgcc, which is
 * self-contained and linked in (-lgcc). `__assert_func` and `atexit` are
 * one-line stubs below, because the firmware cannot usefully service them and a
 * decoder that asserts should instead report an error code.
 *
 * `-fno-threadsafe-statics` is what keeps `__cxa_guard_acquire` out of the
 * object list; without it every function-local static in the decoder would pull
 * in the C++ guard machinery, which a blob cannot satisfy.
 */
#include "modhost.h"

#define MODHOST_PTR_AT_DEFAULT 0u

#ifndef MODHOST_PTR_AT
#error "MODHOST_PTR_AT must be defined: see modules/Makefile, which derives it from the app ELF"
#endif

static const modhost_t *host(void)
{
    /* One dereference of a known address. The value is installed by the
     * firmware before any module is called. */
    return *(const modhost_t *const volatile *)(uintptr_t)MODHOST_PTR_AT;
}

/* ------------------------------------------------------------------ memory */

/* EVERY OVERRIDE BELOW IS extern "C". These names replace libc symbols, so they
 * must have C linkage: compiled as plain C++ they become _Z6mallocj and the
 * decoder's calls to malloc() go unresolved. Only operator new/delete are C++
 * by nature and stay outside this block. */
extern "C" {

void *malloc(size_t n)
{
    const modhost_t *h = host();

    return (h && h->malloc) ? h->malloc(n) : 0;
}

void free(void *p)
{
    const modhost_t *h = host();

    if (h && h->free)
        h->free(p);
}

/* micro-flac's FLAC_MALLOC/FLAC_FREE point here (see flacmalloc.h). Routed
 * through the table like everything else, so a module never names a firmware
 * symbol. */
void *modhost_malloc(size_t n) { return malloc(n); }
void modhost_free(void *p) { free(p); }

/* C++ allocation. The decoder's containers use these, so they must NOT be
 * left to the firmware's libstdc++ -- a blob has no dynamic linker to find it. */
}   /* extern "C" */

void *operator new(size_t n) { return malloc(n); }
void *operator new[](size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }

/* ------------------------------------------------------------------ memory */

extern "C" {

void *memcpy(void *dst, const void *src, size_t n)
{
    const modhost_t *h = host();

    if (h && h->memcpy)
        return h->memcpy(dst, src, n);

    /* No host: a byte loop still works and keeps the decoder from crashing
     * silently if the table were ever missing. */
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    while (n--)
        *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    const modhost_t *h = host();

    if (h && h->memset)
        return h->memset(dst, c, n);

    unsigned char *d = (unsigned char *)dst;

    while (n--)
        *d++ = (unsigned char)c;
    return dst;
}

/*
 * memcmp AND memmove ARE LOCAL, NOT ROUTED THROUGH THE TABLE, and that is a
 * deliberate choice rather than an omission.
 *
 * The host table has four reserved slots, but the struct's layout is an ABI two
 * blobs and the firmware all have to agree on, and neither of these is worth
 * spending that on: both are a dozen lines of byte-at-a-time code, and a module
 * that pays for them in its own .text costs nothing at run time that matters.
 * They arrived with minimp3 (the MP3 decoder scans for a frame sync with memcmp
 * and slides its bit reservoir with memmove); the FLAC decoder never needed
 * them.
 *
 * memmove is written to handle overlap in both directions, because the only
 * caller is the bit-reservoir slide, where the destination is below the source
 * and the ranges overlap by up to 511 bytes.
 */
int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;

    for (size_t i = 0; i < n; i++)
    {
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    }
    return 0;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    if (d == s || n == 0)
        return dst;

    if (d < s)
    {
        for (size_t i = 0; i < n; i++)
            d[i] = s[i];
    }
    else
    {
        for (size_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    return dst;
}

/* ------------------------------------------------------------ bare libc bits */

/* lpc.cpp calls abs() while reconstructing the residual. It is one instruction
 * on this target, and a module has no libc to borrow it from. */
int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

/* --------------------------------------------------------------- reporting */

/* A decoder that hits an internal assertion has no business halting the watch.
 * The stub reports and returns; the decoder then returns an error code up the
 * stack, which the caller handles. */
void __assert_func(const char *file, int line, const char *fn, const char *expr)
{
    const modhost_t *h = host();

    (void)file;
    (void)line;
    (void)fn;

    /* NO STATIC BUFFER HERE. A blob has no writable .bss -- link.ld discards it,
     * because there is no loader to zero it and the partition is read-only
     * flash. An earlier version built a message in `static char msg[120]` and
     * failed to link with "`.bss` referenced in section `.text`". The
     * expression string is already in the module's own .rodata, so it is
     * passed through unchanged. */
    if (h && h->log)
        h->log(0, expr ? expr : "module assertion");
}

/* Nothing to flush at exit; a module is never "exited". */
/*
 * __errno, BECAUSE THE MATH LIBRARY WANTS ONE.
 *
 * newlib's libm sets errno on domain and range errors -- `exp`, `log` and `pow`
 * all reach it through w_exp.o, w_log.o and friends -- and a blob has no libc
 * to provide it. stb_vorbis calls all three.
 *
 * ONE BYTE-MINDED INT, IN THE MODULE'S LENT .bss, AND NOBODY READS IT. A Vorbis
 * decode does not test errno: the decoder reports its own error codes. The value
 * only has to exist so the library does not fault writing to it. It is
 * zero-initialised by modload_zero_bss() like the rest of the blob's .bss.
 */
static int s_errno_store;

int *__errno(void)
{
    return &s_errno_store;
}

int atexit(void (*fn)(void))
{
    (void)fn;
    return 0;
}

/* Containers throw on OOM, and the module is built -fno-exceptions, so this
 * symbol exists but is never unwound through. Reporting and returning keeps the
 * process alive; the caller sees a decode error instead of a reset. */
void __cxa_pure_virtual(void);
void __cxa_pure_virtual(void) { }

void _ZSt20__throw_length_errorPKc(const char *what)
{
    const modhost_t *h = host();

    (void)what;
    if (h && h->log)
        h->log(0, "module: allocation grew past its limit");
}

void _ZSt19__throw_logic_errorPKc(const char *what)
{
    const modhost_t *h = host();

    (void)what;
    if (h && h->log)
        h->log(0, "module: logic error");
}

void _ZSt17__throw_bad_allocv(void)
{
    const modhost_t *h = host();

    if (h && h->log)
        h->log(0, "module: out of memory");
}

}   /* extern "C" */

/*
 * THE REST OF THIS FILE HAS C LINKAGE, AND IT MATTERS.
 *
 * modshim.c is compiled as C++, and a definition outside an `extern "C"` block
 * gets a mangled name -- `_Z11vorbis_freePv` rather than `vorbis_free`. The
 * encoder's object calls the plain name, so the first build of this section
 * linked with "undefined reference to vorbis_free" even though a function of
 * that name was right there in the same object. Reopening the block is the fix,
 * and it is the same trap the memory overrides above carry a comment about.
 */
extern "C" {

/* ------------------------------------------------- stb_vorbis's own names */

/*
 * THE VORBIS DECODER GETS ITS OWN ALLOCATOR NAMES, AND THAT IS NOT TIDINESS.
 *
 * `malloc` above routes to the table's `malloc`, which is the firmware's plain
 * malloc() -- internal RAM preferred. That is right for micro-flac's few
 * kilobytes and completely wrong for Vorbis: its codebook tables are parsed at
 * run time and cannot live in the blob's read-only flash, so a stream needs 160
 * to 215 KiB allocated, against about 76 KiB of internal free on this board.
 *
 * The Vorbis translation unit therefore calls these three, which prefer PSRAM.
 * Kept as separate names rather than changing `malloc` for everyone, because
 * the FLAC blob's existing allocation pattern is measured and working and there
 * is no reason to disturb it for another decoder's needs.
 */
void *vorbis_malloc(size_t n)
{
    const modhost_t *h = host();

    return (h && h->malloc_prefer_psram) ? h->malloc_prefer_psram(n) : 0;
}

void *vorbis_realloc(void *p, size_t n)
{
    const modhost_t *h = host();

    return (h && h->realloc) ? h->realloc(p, n) : 0;
}

void vorbis_free(void *p)
{
    const modhost_t *h = host();

    if (h && h->free)
        h->free(p);
}

/* ------------------------------------------------------------------ math */

/*
 * sin AND FRIENDS, DEFINED HERE AND ANSWERED BY THE FIRMWARE.
 *
 * The blob cannot link libm (see modhost.h: newlib's libm keeps its constants in
 * .literal sections the linker has to place out of l32r's reach). So the module
 * defines the seven functions stb_vorbis calls and forwards each through the
 * host table's math array, indexed by modhost_math_t.
 *
 * The casts are unavoidable with a void* table and are safe by construction: the
 * firmware stores sin at MODHOST_MATH_SIN and this reads that slot back as the
 * same prototype. If a future entry adds a function, it goes into the enum and
 * the firmware's array together -- the two lists are in one place so they cannot
 * drift apart silently.
 */
#define M_HOST() host()
#define M_FN(idx, type) ((type)(M_HOST() ? M_HOST()->math[idx] : 0))

double sin(double x)
{
    double (*f)(double) = M_FN(MODHOST_MATH_SIN, double (*)(double));

    return f ? f(x) : 0.0;
}

double cos(double x)
{
    double (*f)(double) = M_FN(MODHOST_MATH_COS, double (*)(double));

    return f ? f(x) : 0.0;
}

double pow(double x, double y)
{
    double (*f)(double, double) = M_FN(MODHOST_MATH_POW, double (*)(double, double));

    return f ? f(x, y) : 0.0;
}

double floor(double x)
{
    double (*f)(double) = M_FN(MODHOST_MATH_FLOOR, double (*)(double));

    return f ? f(x) : 0.0;
}

double log(double x)
{
    double (*f)(double) = M_FN(MODHOST_MATH_LOG, double (*)(double));

    return f ? f(x) : 0.0;
}

double exp(double x)
{
    double (*f)(double) = M_FN(MODHOST_MATH_EXP, double (*)(double));

    return f ? f(x) : 0.0;
}

double ldexp(double x, int e)
{
    double (*f)(double, int) = M_FN(MODHOST_MATH_LDEXP, double (*)(double, int));

    return f ? f(x, e) : x;
}


/*
 * THE FLOAT VARIANTS, DEFINED SO THE DECODER CAN CALL THEM BY THEIR REAL NAMES.
 *
 * stb_vorbis is patched (only in its setup helpers -- see
 * stb_vorbis.vendored.md) to call sinf/cosf/powf/floorf/logf/expf/ldexpf
 * instead of the double versions. Those are float operations on a chip whose
 * FPU is single precision, so they need no libgcc soft-float and therefore none
 * of libgcc's double constants, which the linker cannot place within reach.
 */
float sinf(float x)
{
    float (*f)(float) = M_FN(MODHOST_MATH_SINF, float (*)(float));

    return f ? f(x) : 0.0f;
}

float cosf(float x)
{
    float (*f)(float) = M_FN(MODHOST_MATH_COSF, float (*)(float));

    return f ? f(x) : 0.0f;
}

float powf(float x, float y)
{
    float (*f)(float, float) = M_FN(MODHOST_MATH_POWF, float (*)(float, float));

    return f ? f(x, y) : 0.0f;
}

float floorf(float x)
{
    float (*f)(float) = M_FN(MODHOST_MATH_FLOORF, float (*)(float));

    return f ? f(x) : 0.0f;
}

float logf(float x)
{
    float (*f)(float) = M_FN(MODHOST_MATH_LOGF, float (*)(float));

    return f ? f(x) : 0.0f;
}

float expf(float x)
{
    float (*f)(float) = M_FN(MODHOST_MATH_EXPF, float (*)(float));

    return f ? f(x) : 0.0f;
}

float ldexpf(float x, int e)
{
    float (*f)(float, int) = M_FN(MODHOST_MATH_LDEXPF, float (*)(float, int));

    return f ? f(x, e) : x;
}


/* ----------------------------------------------------- libgcc's helpers */

/*
 * THE COMPILER'S DOUBLE ROUTINES, FORWARDED RATHER THAN LINKED.
 *
 * GCC emits calls to these whenever double arithmetic appears, and libgcc's
 * copies cannot be linked into a blob -- their constants live in .literal
 * sections the linker has to place beyond l32r's reach. So the blob defines
 * them and forwards to the firmware's own copies through the table.
 *
 * WHAT ACTUALLY NEEDS THEM IS stb_vorbis's SEEK PATH, which this module never
 * calls: decoding is forward-only through the pushdata API. They exist to
 * satisfy the linker for exported functions that are never entered. The bodies
 * contain no double arithmetic of their own -- only a pass-through call -- which
 * is what stops them recursing into themselves.
 */
#define G_HOST() host()
#define G_FN(idx, type) ((type)(G_HOST() ? G_HOST()->libgcc[idx] : 0))

double __adddf3(double a, double b)
{
    double (*f)(double, double) = G_FN(MODHOST_GCC_ADDD, double (*)(double, double));

    return f ? f(a, b) : 0.0;
}

double __subdf3(double a, double b)
{
    double (*f)(double, double) = G_FN(MODHOST_GCC_SUBD, double (*)(double, double));

    return f ? f(a, b) : 0.0;
}

double __muldf3(double a, double b)
{
    double (*f)(double, double) = G_FN(MODHOST_GCC_MULD, double (*)(double, double));

    return f ? f(a, b) : 0.0;
}

double __divdf3(double a, double b)
{
    double (*f)(double, double) = G_FN(MODHOST_GCC_DIVD, double (*)(double, double));

    return f ? f(a, b) : 0.0;
}

int __gedf2(double a, double b)
{
    int (*f)(double, double) = G_FN(MODHOST_GCC_GED, int (*)(double, double));

    return f ? f(a, b) : 0;
}

int __gtdf2(double a, double b)
{
    int (*f)(double, double) = G_FN(MODHOST_GCC_GTD, int (*)(double, double));

    return f ? f(a, b) : 0;
}

int __ltdf2(double a, double b)
{
    int (*f)(double, double) = G_FN(MODHOST_GCC_LTD, int (*)(double, double));

    return f ? f(a, b) : 0;
}

long long __fixdfdi(double a)
{
    long long (*f)(double) = G_FN(MODHOST_GCC_FIXDFDI, long long (*)(double));

    return f ? f(a) : 0;
}

double __floatdidf(long long a)
{
    double (*f)(long long) = G_FN(MODHOST_GCC_FLOATDIDF, double (*)(long long));

    return f ? f(a) : 0.0;
}

double __extendsfdf2(float a)
{
    double (*f)(float) = G_FN(MODHOST_GCC_EXTENDSFDF2, double (*)(float));

    return f ? f(a) : 0.0;
}

float __truncdfsf2(double a)
{
    float (*f)(double) = G_FN(MODHOST_GCC_TRUNCDSF2, float (*)(double));

    return f ? f(a) : 0.0f;
}

/* ---------------------------------------------------------------- qsort */

/*
 * qsort IS IMPLEMENTED HERE RATHER THAN STUBBED, AND THAT IS THE POINT.
 *
 * stb_vorbis sorts its Huffman codewords and its floor values at setup. A sort
 * that returns without sorting does not fail loudly: the tables are built in the
 * wrong order and the decoder produces noise at the right sample rate, which
 * reads as a corrupt file. So this is a real sort.
 *
 * HEAPSORT, not quicksort, for two reasons: it cannot go quadratic on input a
 * decoder did not choose, and it needs no recursion -- a blob's stack is
 * whatever the caller gave it and this runs inside a decode. Element size is a
 * parameter, so it swaps bytes.
 *
 * a > b is the comparator's contract, the same as libc's.
 */
static void byte_swap(unsigned char *a, unsigned char *b, size_t n)
{
    while (n--)
    {
        const unsigned char t = *a;

        *a++ = *b;
        *b++ = t;
    }
}

static void sift_down(unsigned char *base, size_t start, size_t end, size_t width,
                      int (*cmp)(const void *, const void *))
{
    size_t root = start;

    while (root * 2 + 1 <= end)
    {
        size_t child = root * 2 + 1;

        /* Pick the larger child. */
        if (child + 1 <= end &&
            cmp(base + child * width, base + (child + 1) * width) < 0)
            child++;

        if (cmp(base + root * width, base + child * width) < 0)
        {
            byte_swap(base + root * width, base + child * width, width);
            root = child;
        }
        else
            return;
    }
}

void qsort(void *base, size_t nmemb, size_t width, int (*cmp)(const void *, const void *))
{
    if (!base || !cmp || width == 0 || nmemb < 2)
        return;

    unsigned char *b = (unsigned char *)base;
    const size_t last = nmemb - 1;

    /* Build a max heap, then repeatedly move the root to the end. */
    for (size_t start = last / 2 + 1; start-- > 0;)
        sift_down(b, start, last, width, cmp);

    for (size_t end = last; end > 0; end--)
    {
        byte_swap(b, b + end * width, width);
        sift_down(b, 0, end - 1, width, cmp);
    }
}

}   /* extern "C" */
