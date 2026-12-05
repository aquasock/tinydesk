/*
 * modhost.c - the firmware side of the module API table.
 *
 * See modhost.h for why a table exists and how a blob finds it. The short
 * version: the blob executes from read-only flash and can hold no pointer, so
 * the firmware publishes ONE pointer in its own RAM and the blob's build learns
 * that pointer's address from this app's ELF.
 *
 * `g_modhost_ptr` must stay a global symbol: modules/Makefile reads its address
 * with `nm` and passes it to the blob compiler. Renaming it, or making it
 * static, breaks every module build with a clear "symbol not found" rather than
 * a wrong call.
 */
#include "modhost.h"

#include <string.h>
#include <math.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "modhost";

/*
 * LIVE ACCOUNTING, because a module's leak is invisible from the outside.
 *
 * The decoder's working buffer is allocated through this table, and a missing
 * teardown cost 41 KB of PSRAM per track before it showed up as a player that
 * died after four or five songs. Counting what the module asks for and what it
 * gives back turns that into a number per track.
 *
 * heap_caps_get_allocated_size() is what makes it exact: free() takes a pointer
 * and no length, so the length has to be recovered from the heap.
 */
static size_t s_live_blocks;
static size_t s_live_bytes;

size_t modhost_live_bytes(void) { return s_live_bytes; }
size_t modhost_live_blocks(void) { return s_live_blocks; }

static void account_add(void *p)
{
    if (!p)
        return;
    s_live_blocks++;
    s_live_bytes += heap_caps_get_allocated_size(p);
}

static void account_del(void *p)
{
    if (!p)
        return;
    s_live_bytes -= heap_caps_get_allocated_size(p);
    if (s_live_blocks)
        s_live_blocks--;
}

static void *h_malloc(size_t n)
{
    void *p = malloc(n);

    account_add(p);
    return p;
}

static void h_free(void *p)
{
    account_del(p);
    free(p);
}

static void *h_malloc_prefer_psram(size_t n)
{
    void *p = heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    account_add(p);
    return p;
}

/*
 * REALLOC, PSRAM FIRST FOR THE SAME REASON AS THE MALLOC ABOVE.
 *
 * heap_caps_realloc is told the caps rather than left to choose: a Vorbis
 * codebook set lives in PSRAM, and letting a grow land back in internal RAM
 * would move 190 KiB into a 76 KiB pool -- which fails, and fails at the point
 * where the decoder is already half built.
 */
static void *h_realloc(void *p, size_t n)
{
    /* The OLD SIZE IS READ FIRST, because the answer stops being valid the
     * moment the block is reallocated: on a move, `p` is freed, and asking the
     * heap about a freed pointer is a read of memory already handed back. The
     * first draft of this function did exactly that. */
    const size_t old = p ? heap_caps_get_allocated_size(p) : 0;
    void *q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!q)
        return NULL;              /* the original block is still valid */

    if (p)
    {
        s_live_bytes -= old;
        if (s_live_blocks)
            s_live_blocks--;
    }
    account_add(q);
    return q;
}

static void *h_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static void *h_memset(void *d, int c, size_t n) { return memset(d, c, n); }

static void h_log(int level, const char *msg)
{
    /* Modules get one call, not printf: a blob cannot format. */
    if (!msg)
        return;
    if (level <= 0)
        ESP_LOGE(TAG, "%s", msg);
    else if (level == 1)
        ESP_LOGW(TAG, "%s", msg);
    else
        ESP_LOGI(TAG, "%s", msg);
}

/*
 * THE MATH TABLE, FILLED FROM THIS FIRMWARE'S OWN libm.
 *
 * The casts are the price of a void* table; each entry is stored at the index
 * its enum names, and the module casts back to the same prototype. A wrong index
 * would call one function through another's signature -- so the two orders are
 * enumerated in one place (modhost.h) and this array is written in that order.
 */
static const void *const s_math[MODHOST_MATH_N] = {
    [MODHOST_MATH_SIN] = (const void *)&sin,
    [MODHOST_MATH_COS] = (const void *)&cos,
    [MODHOST_MATH_POW] = (const void *)&pow,
    [MODHOST_MATH_FLOOR] = (const void *)&floor,
    [MODHOST_MATH_LOG] = (const void *)&log,
    [MODHOST_MATH_EXP] = (const void *)&exp,
    [MODHOST_MATH_LDEXP] = (const void *)&ldexp,
    [MODHOST_MATH_SINF] = (const void *)&sinf,
    [MODHOST_MATH_COSF] = (const void *)&cosf,
    [MODHOST_MATH_POWF] = (const void *)&powf,
    [MODHOST_MATH_FLOORF] = (const void *)&floorf,
    [MODHOST_MATH_LOGF] = (const void *)&logf,
    [MODHOST_MATH_EXPF] = (const void *)&expf,
    [MODHOST_MATH_LDEXPF] = (const void *)&ldexpf,
};

/*
 * libgcc'S DOUBLE ROUTINES, DECLARED SO THEIR ADDRESSES CAN BE TAKEN.
 *
 * These are the compiler's own helper functions, called implicitly whenever the
 * Xtensa soft-float path does double arithmetic. libgcc exports them with C
 * linkage; declaring the prototypes here is enough to take an address.
 */
extern double __adddf3(double, double);
extern double __subdf3(double, double);
extern double __muldf3(double, double);
extern double __divdf3(double, double);
extern int __gedf2(double, double);
extern int __gtdf2(double, double);
extern int __ltdf2(double, double);
extern long long __fixdfdi(double);
extern double __floatdidf(long long);
extern double __extendsfdf2(float);
extern float __truncdfsf2(double);

static const void *const s_libgcc[MODHOST_GCC_N] = {
    [MODHOST_GCC_ADDD] = (const void *)&__adddf3,
    [MODHOST_GCC_SUBD] = (const void *)&__subdf3,
    [MODHOST_GCC_MULD] = (const void *)&__muldf3,
    [MODHOST_GCC_DIVD] = (const void *)&__divdf3,
    [MODHOST_GCC_GED] = (const void *)&__gedf2,
    [MODHOST_GCC_GTD] = (const void *)&__gtdf2,
    [MODHOST_GCC_LTD] = (const void *)&__ltdf2,
    [MODHOST_GCC_FIXDFDI] = (const void *)&__fixdfdi,
    [MODHOST_GCC_FLOATDIDF] = (const void *)&__floatdidf,
    [MODHOST_GCC_EXTENDSFDF2] = (const void *)&__extendsfdf2,
    [MODHOST_GCC_TRUNCDSF2] = (const void *)&__truncdfsf2,
};

static const modhost_t s_table = {
    .abi_version = MODHOST_ABI_VERSION,
    .malloc = h_malloc,
    .free = h_free,
    .malloc_prefer_psram = h_malloc_prefer_psram,
    .realloc = h_realloc,
    .math = s_math,
    .libgcc = s_libgcc,
    .memcpy = h_memcpy,
    .memset = h_memset,
    .log = h_log,
    .reserved = { 0 },
};

/*
 * PUBLISHED, AND ITS ADDRESS IS PART OF THE BUILD CONTRACT.
 *
 * `volatile` and non-static on purpose: the address is read out of the ELF by
 * the module build, and a compiler that folded it away would make every blob
 * link against a symbol that no longer exists.
 */
/* __attribute__((used)) matters: nothing in the firmware references this
 * symbol, because its VALUE is never read -- only its ADDRESS, by the blob
 * build. Without it the linker garbage-collects the symbol and every module
 * build fails to find it. */
__attribute__((used))
const modhost_t *const volatile g_modhost_ptr = &s_table;

/*
 * WRITABLE STATE FOR MODULES.
 *
 * A blob executes from read-only flash and has no .bss of its own, but real code
 * has function-local statics: micro-flac's get_metadata_blocks() holds a static
 * empty vector, which is 20 bytes of .bss plus a guard variable. There is no
 * loader to zero a section, so the firmware provides the RAM instead: the
 * module's link.ld places .bss HERE, and the loader zeroes it before the first
 * call.
 *
 * The size is deliberately small. A module that needs real working memory should
 * take it from the caller through modcall_t->state, which keeps the demand
 * visible; this region exists only for the incidental statics a library carries.
 *
 * `g_modbss_ptr` and `g_modbss_size` are read out of the ELF by the module build
 * the same way g_modhost_ptr is, so the address is derived rather than typed.
 */
#define MODBSS_BYTES 256

__attribute__((used, aligned(16)))
uint8_t g_modbss[MODBSS_BYTES] = { 0 };

__attribute__((used))
uint32_t g_modbss_size = MODBSS_BYTES;

const modhost_t *modhost_table(void)
{
    /* Reading the published pointer here is what keeps the symbol alive under
     * --gc-sections: its ADDRESS is the modules' contract, but a section that
     * nothing references is still collected. This is the one reference. */
    return g_modhost_ptr;
}
