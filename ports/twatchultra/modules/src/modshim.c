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
