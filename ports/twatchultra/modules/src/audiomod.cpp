/*
 * audiomod.cpp - the audio decoders as ONE loadable module: FLAC, MP3, WAV,
 * Ogg Vorbis.
 *
 * THE POINT. micro-flac costs 31.7 KB inline in the app, where 24 KB of headroom
 * remained, and an MP3 decoder would cost more than either. As a module they run
 * from the `modules` flash partition, cost the app image nothing, and the code is
 * XIP -- loading it spends no internal SRAM either.
 *
 * THE FILE WAS CALLED flacmod.cpp UNTIL MP3 ARRIVED, and the module it builds was
 * called "flac". It now carries two decoders, so the module is called "audio" and
 * this file is named for what it is. The build target is still `make flac` (see
 * modules/Makefile, which explains why) because every log entry and every
 * command in this project's history names it that way, and a rename that breaks
 * muscle memory buys nothing.
 *
 * ONE BLOB, THREE FORMATS, CHOSEN BY SNIFFING THE CONTAINER. The firmware does
 * not say which decoder to use: the module looks at the first bytes it is handed.
 * "fLaC" is FLAC; "ID3" or a 0xFF frame sync is MPEG audio; "RIFF....WAVE" is
 * uncompressed PCM, which needs a parser rather than a codec. That keeps
 * `modcall_t` -- the ABI the firmware and every blob agree on -- unchanged, which
 * is worth more than the two bytes a format field would have cost.
 *
 * THE OUTPUT CONVENTION IS ONE, NOT THREE. micro-flac produces int32 samples
 * left-justified; minimp3 produces int16 in 1 or 2 channels; WAV is bytes of
 * 8, 16, 24 or 32 bits. Rather than teach the firmware a convention per format
 * and have it branch on the handle's magic, EVERY format is normalised here to
 * stereo interleaved int32 left-justified, in place. Mono is duplicated into
 * both channels, which is not cosmetic: the player's write loop assumes stereo,
 * so a mono stream used to play at half speed and garbled. The player's loop is
 * unchanged by the arrival of either format.
 *
 * WHAT A MODULE MUST NOT DO, all of it learned the hard way:
 *   - no libc (it cannot resolve an external symbol)
 *   - no initialised globals or .bss (the partition is read-only flash and no
 *     loader zeroes anything)
 *   - no data reads through its own mapped address (instruction bus)
 *
 * The decoders' own objects are caller-provided, so their state is fine; what
 * they must not do is call the allocator DIRECTLY, which is why FLAC_MALLOC is
 * redirected to the host table and why minimp3 is used through
 * mp3dec_init/mp3dec_decode_frame, which allocate nothing at all.
 */

#include "modhost.h"
#include "modload.h"

#include "micro_flac/flac_decoder.h"

/*
 * THE BYTE ROUTINES, DECLARED HERE RATHER THAN INCLUDED.
 *
 * A module cannot call libc, so <string.h> would only bring declarations -- but
 * bringing it also brings whatever that header decides to declare for this
 * configuration, and a blob has no business resolving any of it. These four are
 * the whole set this file uses, and their definitions are in modshim.c:
 * memcpy/memset through the host table, memcmp/memmove implemented locally.
 */
extern "C" {
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
void *memmove(void *dst, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);
}

#include <new>

/* The MP3 decoder. Vendored unmodified; see src/minimp3.vendored.md for why this
 * one and what it needs. MINIMP3_IMPLEMENTATION is defined in mp3_impl.c, which
 * is a separate translation unit so this file stays one dispatch function rather
 * than 80 KB of tables. */
#include "minimp3.h"

__attribute__((section(".modheader"), used))
const modload_header_t mod_header = {
    .magic = MODLOAD_MAGIC,
    .abi_version = MODLOAD_ABI_VERSION,
    .size = 0,                  /* patched after linking */
    .entry_offset = 0,          /* patched after linking */
    .name = "audio",
    .linked_inst = 0,           /* patched after linking */
    .linked_data = 0,           /* patched after linking */
    .linked_host = 0,                              /* patched after linking */
};

static const modhost_t *host(void)
{
    return *(const modhost_t *const volatile *)(uintptr_t)MODHOST_PTR_AT;
}

/*
 * A decoder handle the CALLER owns.
 *
 * The decoder object cannot live in the module's .bss, and having the module
 * hold a static pointer would be writable state it does not have. So the caller
 * allocates this struct and passes it in, exactly as it passes the PCM buffer.
 * The decoder object is placed in the tail of that block.
 */
/*
 * 40 BYTES: THE FIRST 32 ARE THE FIRMWARE'S CONTRACT, THE LAST 8 ARE NEW.
 *
 * music_player.c reads the first eight words by index (MODH_WORD_*) and knows
 * nothing else about this struct, so the tail can grow without touching it. It
 * grew by two words when MP3 arrived -- how many ID3v2 bytes are still to be
 * discarded, and which decoder was chosen -- and the decoder object is
 * placement-new'd immediately after the struct, so the size has to keep that
 * boundary 8-byte aligned. 40 does; the old 32 did for one decoder.
 */
typedef struct
{
    uint32_t magic;             /* FLAC_HANDLE_MAGIC or MP3_HANDLE_MAGIC */
    uint32_t ready;
    int32_t rate;
    int32_t channels;
    int32_t bits;
    int32_t last_result;        /* what the decoder returned, for diagnosis */
    size_t last_consumed;
    uint32_t calls;
    /* ------------------------------------------- past the firmware's contract */
    uint32_t format;            /* AUDIO_FMT_* */
    uint32_t skip;              /* bytes still to discard: an ID3v2 tag, or a
                                 * WAV chunk this parser does not use */
    uint32_t left;              /* WAV: PCM bytes remaining in the data chunk */
    uint32_t need;              /* WAV: bytes still to collect for this chunk */
    uint8_t phase;              /* WAV: parser state, see wav_decode() */
    uint8_t fmt_got;            /* WAV: fmt bytes captured so far */
    uint8_t pad[2];
    uint8_t fmt[26];            /* WAV: the fmt chunk's first bytes, captured
                                 * verbatim and decoded when complete */
    /*
     * VORBIS ONLY. stb_vorbis heap-allocates its own decoder struct -- about
     * 2 KB plus the codebook tables -- so unlike the other three nothing is
     * placement-new'd after this handle; the pointer is kept here. The extra
     * word of padding keeps the total 8-byte aligned, which the FLAC path
     * requires of the boundary where its decoder object begins.
     */
    void *dec;
    uint32_t dec_pad;
} audio_handle_t;

_Static_assert(sizeof(audio_handle_t) == 88, "handle must keep 8-byte alignment for the decoders");

#define FLAC_HANDLE_MAGIC   0x464C4143U     /* "FLAC" */
#define MP3_HANDLE_MAGIC    0x4D503320U     /* "MP3 " */
#define WAV_HANDLE_MAGIC    0x57415620U     /* "WAV " */
#define VORBIS_HANDLE_MAGIC 0x564F5242U     /* "VORB" */

enum { AUDIO_FMT_NONE = 0, AUDIO_FMT_FLAC = 1, AUDIO_FMT_MP3 = 2, AUDIO_FMT_WAV = 3,
       AUDIO_FMT_VORBIS = 4 };

static inline void *decoder_at(audio_handle_t *h)
{
    return (void *)((uint8_t *)h + sizeof(*h));
}

/*
 * WHICH DECODER, FROM THE BYTES THEMSELVES.
 *
 * The firmware does not say: the module looks. That keeps `modcall_t` -- the ABI
 * the firmware and every blob agree on -- untouched, which is worth more than
 * the two bytes a format field would have cost, and it means a future container
 * can be added without the firmware knowing it exists.
 *
 * The three cases are unambiguous in practice. A FLAC stream always begins with
 * the four bytes "fLaC". An MP3 written by anything normal begins with an ID3v2
 * tag, and (rarely) an MP3 written by something old begins directly with a frame
 * sync. The sync test checks ELEVEN bits, not eight: 0xFF alone appears in
 * arbitrary binary data, while 0xFF followed by three set bits is the frame sync
 * and nothing else in this input can be.
 */
static uint32_t sniff_format(const uint8_t *in, size_t n)
{
    if (n >= 4 && in[0] == 'f' && in[1] == 'L' && in[2] == 'a' && in[3] == 'C')
        return AUDIO_FMT_FLAC;

    if (n >= 3 && in[0] == 'I' && in[1] == 'D' && in[2] == '3')
        return AUDIO_FMT_MP3;

    /* Ogg's capture pattern. It is the whole container test: an Ogg stream that
     * is not Vorbis (Theora, Opus, FLAC-in-Ogg) begins the same way, and
     * stb_vorbis itself rejects it when the first packets do not parse as
     * Vorbis -- which is the right place for that decision, since the module
     * cannot know what a later page holds from four bytes. */
    if (n >= 4 && in[0] == 'O' && in[1] == 'g' && in[2] == 'g' && in[3] == 'S')
        return AUDIO_FMT_VORBIS;

    /* RIFF....WAVE. The four bytes BETWEEN them are the RIFF size, so the test
     * is two four-byte strings with a gap -- which is also why the WAV branch
     * needs twelve bytes before it can decide. */
    if (n >= 12 && in[0] == 'R' && in[1] == 'I' && in[2] == 'F' && in[3] == 'F' &&
        in[8] == 'W' && in[9] == 'A' && in[10] == 'V' && in[11] == 'E')
        return AUDIO_FMT_WAV;

    if (n >= 2 && in[0] == 0xFF && (in[1] & 0xE0) == 0xE0)
        return AUDIO_FMT_MP3;

    return AUDIO_FMT_NONE;
}

/*
 * THE ID3v2 TAG IS SKIPPED BY COUNTING, NOT BY BUFFERING.
 *
 * The tags on the library this was written for run to 215,434 bytes -- far
 * larger than the 16 KB input window the player hands over -- so the tag cannot
 * be stepped over in one call. The size is read once from the ten-byte header
 * (four syncsafe bytes, seven bits each) and then that many bytes are consumed
 * across however many calls it takes. The footer flag in v2.4 adds ten bytes.
 *
 * A tag whose size is not a sane number means the header was not one: refusing
 * it is better than consuming a library's worth of audio looking for a frame.
 */
#define ID3_HEADER_BYTES 10u
#define ID3_MAX_TAG     (16u * 1024u * 1024u)

static uint32_t id3_total(const uint8_t *in, size_t n)
{
    if (n < ID3_HEADER_BYTES)
        return 0;

    /* Syncsafe: every byte contributes seven bits, and the top bit must be
     * clear. A tag header with a set top bit is not one. */
    for (int i = 6; i < 10; i++)
        if (in[i] & 0x80)
            return 0;

    uint32_t size = ((uint32_t)(in[6] & 0x7F) << 21) |
                    ((uint32_t)(in[7] & 0x7F) << 14) |
                    ((uint32_t)(in[8] & 0x7F) << 7) |
                    (uint32_t)(in[9] & 0x7F);

    uint32_t total = ID3_HEADER_BYTES + size;

    if (in[5] & 0x10)                 /* v2.4 footer present */
        total += ID3_HEADER_BYTES;

    if (total > ID3_MAX_TAG)
        return 0;

    return total;
}

/*
 * ONE MP3 FRAME, EXPANDED IN PLACE.
 *
 * minimp3 writes int16 samples; micro-flac writes int32 left-justified. Rather
 * than hand the firmware two conventions and make it branch on the handle's
 * magic, this expands here so EVERY format gives the player the same thing and
 * the player's loop did not change when MP3 arrived.
 *
 * THE EXPANSION RUNS BACKWARDS, and that is what makes it in place: writing
 * int32 slot i touches bytes 4i..4i+3 while reading int16 slot i at 2i..2i+1,
 * so writing from the highest index down never overwrites a sample it has not
 * read yet. Forward would corrupt every other sample.
 *
 * The caller's buffer is int32 per sample and there are at most 2304 int16
 * samples in a frame, so the int16 view can never outgrow the int32 buffer; the
 * guard is there anyway because a buffer is a promise and this is a module.
 */
static int32_t mp3_frame(audio_handle_t *fh, modcall_t *call, size_t *consumed,
                         size_t *samples)
{
    mp3dec_t *dec = (mp3dec_t *)decoder_at(fh);
    int16_t *out16 = (int16_t *)call->pcm;
    mp3dec_frame_info_t info;
    size_t cap16 = call->pcm_capacity;

    if (!call->pcm || cap16 == 0)
    {
        /* No output buffer: still asks the decoder what the next frame is, so a
         * rate can be discovered without a destination. Rare but legal. */
        mp3dec_frame_info_t probe;
        int16_t sink[MINIMP3_MAX_SAMPLES_PER_FRAME];

        const int s = mp3dec_decode_frame(dec, call->in, (int)call->in_len, sink, &probe);

        *consumed = probe.frame_bytes;
        *samples = 0;
        if (probe.frame_bytes == 0)
            return MODCALL_NEED_INPUT;
        if (s > 0 && !fh->ready)
        {
            fh->rate = probe.hz;
            fh->channels = probe.channels;
            fh->bits = 16;
            fh->ready = 1;
        }
        return MODCALL_OK;
    }

    const int s = mp3dec_decode_frame(dec, call->in, (int)call->in_len, out16, &info);

    *consumed = info.frame_bytes;
    *samples = 0;

    if (info.frame_bytes == 0)
        return MODCALL_NEED_INPUT;      /* not a frame yet: more bytes please */

    const size_t n16 = (size_t)s * (size_t)info.channels;

    if (n16 > cap16)
        return MODCALL_ERROR;           /* cannot happen, and must not be silent */

    for (size_t i = n16; i-- > 0;)
        ((int32_t *)call->pcm)[i] = (int32_t)out16[i] << 16;

    /*
     * MONO IS DUPLICATED INTO STEREO, AND THAT FIXES A REAL FAULT.
     *
     * The player's write loop assumes stereo: it computes `frames = samples/2`
     * and calls sound_stream_write_stereo_wait(). A mono stream therefore
     * reached it as half the frames it had, with one channel's worth of samples
     * read as two -- audible as a file playing at half speed and garbled. That
     * was true of every mono MP3 before this, and this board's reference
     * library has at least one.
     *
     * Widening here rather than branching in the player keeps the rule the MP3
     * path already established: EVERY FORMAT HANDS THE PLAYER THE SAME THING,
     * stereo interleaved int32, so the player's loop is identical for all of
     * them, and a player with channel-count branches is a place for the next bug.
     *
     * Backwards again, for the same reason: writing stereo slot i touches
     * samples 2i and 2i+1 while reading mono slot i, so descending cannot
     * overwrite a sample it has not read yet.
     */
    size_t n_out = n16;

    if (info.channels == 1)
    {
        int32_t *pcm32 = (int32_t *)call->pcm;

        if ((size_t)s * 2 > call->pcm_capacity)
            return MODCALL_ERROR;

        for (size_t i = (size_t)s; i-- > 0;)
        {
            pcm32[i * 2] = pcm32[i];
            pcm32[i * 2 + 1] = pcm32[i];
        }
        n_out = (size_t)s * 2;
    }

    if (s > 0 && !fh->ready)
    {
        fh->rate = info.hz;
        fh->channels = info.channels;
        fh->bits = 16;
        fh->ready = 1;
    }

    *samples = n_out;
    return MODCALL_OK;
}

/* -------------------------------------------------------------- VORBIS */

/*
 * stb_vorbis's interface, DECLARED HERE RATHER THAN INCLUDED.
 *
 * audiomod.cpp cannot include stb_vorbis.c -- that file is the implementation
 * and lives in its own translation unit -- and upstream ships no separate
 * header, so the five entry points this file uses are declared directly. They
 * are copied from the vendored file, which is unmodified and whose version is
 * recorded in src/stb_vorbis.vendored.md.
 *
 * stb_vorbis_info IS A STRUCT RETURNED BY VALUE, WHICH MAKES ITS LAYOUT A
 * CONTRACT BETWEEN TWO TRANSLATION UNITS. That is the one risky declaration
 * here, so it is not trusted on faith: after opening a stream the rate and
 * channel count are CHECKED for sanity before use (see vorbis_decode), and a
 * mismatch -- a rate outside what the I2S clock can divide, a channel count
 * that is not 1 or 2 -- is refused rather than used. A wrong layout produces
 * absurd values and is caught; it cannot quietly decode at the wrong rate.
 */
extern "C" {

typedef struct stb_vorbis stb_vorbis;

typedef struct
{
    char *alloc_buffer;
    int alloc_buffer_length_in_bytes;
} stb_vorbis_alloc_t;

typedef struct
{
    unsigned int sample_rate;
    int channels;
    unsigned int setup_memory_required;
    unsigned int setup_temp_memory_required;
    unsigned int temp_memory_required;
    unsigned int max_frame_size;
} stb_vorbis_info;

stb_vorbis *stb_vorbis_open_pushdata(const unsigned char *datablock,
                                     int datablock_length_in_bytes,
                                     int *datablock_memory_consumed_in_bytes,
                                     int *error,
                                     const stb_vorbis_alloc_t *alloc_buffer);
int stb_vorbis_decode_frame_pushdata(stb_vorbis *f, const unsigned char *datablock,
                                     int datablock_length_in_bytes, int *channels,
                                     float ***output, int *samples);
void stb_vorbis_close(stb_vorbis *f);
stb_vorbis_info stb_vorbis_get_info(stb_vorbis *f);

}

/* VORBIS_need_more_data, from the vendored file's STBVorbisError. Only this one
 * is needed: every other code is a reason to report a decode error. */
#define VORBIS_NEED_MORE_DATA 1

/*
 * ONE VORBIS FRAME, NORMALISED LIKE EVERY OTHER FORMAT.
 *
 * stb_vorbis decodes to float**, one array per channel, in the range -1..1.
 * Everything else in this module produces int32 left-justified stereo, so the
 * conversion happens here and the player stays ignorant of formats.
 *
 * MONO IS DUPLICATED, for the reason set out at the MP3 path: the player's
 * write loop assumes stereo, and a mono stream reaching it plays at half speed
 * and garbled.
 *
 * The clamp is not decoration. A Vorbis stream can decode slightly beyond unity
 * -- the spec does not forbid it and real encoders produce it on transients --
 * and an unclamped cast would wrap a loud passage into silence or a click.
 */
static int32_t flt_to_i32(float x)
{
    float s = x * 32767.0f;

    if (s > 32767.0f)
        s = 32767.0f;
    if (s < -32768.0f)
        s = -32768.0f;

    return (int32_t)s << 16;
}

static int32_t vorbis_frame(audio_handle_t *fh, modcall_t *call, size_t *consumed,
                            size_t *samples)
{
    stb_vorbis *v = (stb_vorbis *)fh->dec;

    *samples = 0;

    /*
     * THE OPEN IS RETRIED UNTIL THE HEADER IS COMPLETE, and that is the
     * pushdata API's contract rather than a workaround: stb_vorbis needs the
     * whole identification/setup/codebook set before it can return a decoder,
     * and it reports "need more data" by refusing to open. The caller keeps the
     * unconsumed bytes at the front of its window and appends, so each retry
     * sees a longer block from the same start -- which is exactly what the API
     * documents.
     */
    if (!v)
    {
        int used = 0;
        int err = 0;

        v = stb_vorbis_open_pushdata(call->in, (int)call->in_len, &used, &err, nullptr);

        *consumed = (size_t)used;

        if (!v)
        {
            if (err == VORBIS_NEED_MORE_DATA)
                return MODCALL_NEED_INPUT;
            fh->last_result = err;
            return MODCALL_ERROR;
        }

        fh->dec = v;

        const stb_vorbis_info info = stb_vorbis_get_info(v);

        /* THE SANITY CHECK DESCRIBED ABOVE: a struct layout that disagreed with
         * the vendored file would land here as nonsense, and nonsense is
         * refused rather than played. */
        if (info.sample_rate < 8000 || info.sample_rate > 96000 ||
            info.channels < 1 || info.channels > 2)
        {
            fh->last_result = -1;
            return MODCALL_ERROR;
        }

        fh->rate = (int32_t)info.sample_rate;
        fh->channels = (int32_t)info.channels;
        fh->bits = 16;              /* what a normalised float becomes here */
        fh->ready = 1;

        /* The open call may also have consumed the first packets; the report
         * above already says how many. If none, the caller reads more. */
        return used ? MODCALL_OK : MODCALL_NEED_INPUT;
    }

    int channels = 0;
    float **out = nullptr;
    int n = 0;

    const int used = stb_vorbis_decode_frame_pushdata(v, call->in, (int)call->in_len,
                                                      &channels, &out, &n);

    *consumed = (size_t)used;

    if (used == 0)
        return MODCALL_NEED_INPUT;

    if (n <= 0 || !out)
        return MODCALL_OK;          /* resyncing or the discarded first frame */

    if (channels < 1 || channels > 2)
        return MODCALL_ERROR;

    const size_t frames = (size_t)n;

    if (frames * 2 > call->pcm_capacity || !call->pcm)
        return MODCALL_ERROR;

    int32_t *dst = call->pcm;

    if (channels == 1)
    {
        for (size_t i = 0; i < frames; i++)
        {
            const int32_t s = flt_to_i32(out[0][i]);

            dst[i * 2] = s;
            dst[i * 2 + 1] = s;
        }
    }
    else
    {
        for (size_t i = 0; i < frames; i++)
        {
            dst[i * 2] = flt_to_i32(out[0][i]);
            dst[i * 2 + 1] = flt_to_i32(out[1][i]);
        }
    }

    *samples = frames * 2;
    return MODCALL_OK;
}

/* ------------------------------------------------------------------ WAV */

/*
 * WAV IS A CONTAINER, NOT A CODEC.
 *
 * RIFF....WAVE, then a chain of chunks: "fmt " describes the stream, "data"
 * holds the samples, and everything else (LIST, INFO, bext, an embedded cover
 * picture) is skipped by its declared length. So this is a parser rather than a
 * decoder: no library, no tables, no allocations, and the samples are copied
 * out with at most a width conversion.
 *
 * IT IS A STATE MACHINE BECAUSE A CHUNK BOUNDARY CAN LAND ANYWHERE. The caller
 * hands over 16 KB windows that do not respect chunk boundaries, and a header
 * may be far larger than a window (an embedded picture is easily hundreds of
 * kilobytes), so every step records how much is still owed and resumes from
 * there. That is the same discipline as the MP3 path's ID3 countdown, and it is
 * why `skip` serves both.
 *
 * WHAT IS SUPPORTED IS STATED RATHER THAN ASSUMED: integer PCM, one or two
 * channels, 8/16/24/32-bit, and the WAVE_FORMAT_EXTENSIBLE wrapper around that
 * same PCM. Anything else -- float samples, ADPCM, more than two channels --
 * returns ERROR, because a wrong guess here would play noise at the right rate
 * and sound like a corrupt file rather than an unsupported one.
 */
static uint32_t wav_le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t wav_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

enum { WAV_RIFF = 0, WAV_CHUNK = 1, WAV_SKIP = 2, WAV_FMT = 3, WAV_DATA = 4 };

/* One sample, widened to the module's int32 left-justified convention. */
static int32_t wav_sample(const uint8_t *p, uint32_t bits)
{
    switch (bits)
    {
    case 8:
        /* Unsigned, centred on 128 -- the one width whose sign convention
         * differs from every other, and the reason this is not a shift. */
        return ((int32_t)p[0] - 128) << 24;
    case 16:
        return ((int32_t)(int16_t)wav_le16(p)) << 16;
    case 24:
    {
        int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));

        if (v & 0x800000)
            v |= ~0xFFFFFF;         /* sign-extend 24 to 32 */
        return v << 8;
    }
    default:
        return (int32_t)wav_le32(p);   /* 32-bit needs no change */
    }
}

static int32_t wav_decode(audio_handle_t *fh, modcall_t *call, size_t *consumed,
                          size_t *samples)
{
    const uint8_t *in = call->in;
    const size_t n = call->in_len;
    size_t off = 0;

    *samples = 0;

    for (;;)
    {
        if (fh->phase == WAV_RIFF)
        {
            if (n - off < 12)
                goto need_more;

            if (memcmp(in + off, "RIFF", 4) != 0 || memcmp(in + off + 8, "WAVE", 4) != 0)
            {
                fh->last_result = -1;
                *consumed = off;
                return MODCALL_ERROR;
            }
            off += 12;
            fh->phase = WAV_CHUNK;
            continue;
        }

        if (fh->phase == WAV_CHUNK)
        {
            if (n - off < 8)
                goto need_more;

            const uint8_t *id = in + off;
            const uint32_t sz = wav_le32(id + 4);

            off += 8;

            /* RIFF pads every chunk to an even length; the pad byte is not
             * counted in the size. Forgetting that desynchronises the whole
             * chunk chain on the first odd-sized comment. */
            const uint32_t padded = sz + (sz & 1u);

            if (memcmp(id, "fmt ", 4) == 0)
            {
                const uint32_t want = sz < sizeof(fh->fmt) ? sz : (uint32_t)sizeof(fh->fmt);

                fh->need = want;
                fh->fmt_got = 0;
                fh->skip = padded - want;
                fh->phase = WAV_FMT;
                continue;
            }

            if (memcmp(id, "data", 4) == 0)
            {
                /* 0xFFFFFFFF means "streamed, length unknown": treat it as
                 * open-ended and let the end of the file stop it. */
                fh->left = sz;
                fh->phase = WAV_DATA;
                continue;
            }

            fh->skip = padded;
            fh->phase = WAV_SKIP;
            continue;
        }

        if (fh->phase == WAV_SKIP)
        {
            size_t take = n - off;

            if (take > fh->skip)
                take = fh->skip;
            off += take;
            fh->skip -= (uint32_t)take;

            if (fh->skip)
                goto need_more;

            fh->phase = WAV_CHUNK;
            continue;
        }

        if (fh->phase == WAV_FMT)
        {
            size_t take = n - off;

            if (take > fh->need)
                take = fh->need;

            memcpy(fh->fmt + fh->fmt_got, in + off, take);
            off += take;
            fh->need -= (uint32_t)take;
            fh->fmt_got = (uint8_t)(fh->fmt_got + take);

            if (fh->need)
                goto need_more;

            const uint32_t tag = wav_le16(fh->fmt + 0);
            const uint32_t channels = wav_le16(fh->fmt + 2);
            const uint32_t rate = wav_le32(fh->fmt + 4);
            const uint32_t bits = wav_le16(fh->fmt + 14);

            bool pcm = (tag == 1);

            /* WAVE_FORMAT_EXTENSIBLE wraps the same PCM in a GUID; the first two
             * bytes of that GUID carry the actual format tag. */
            if (tag == 0xFFFE && fh->fmt_got >= 26)
                pcm = (wav_le16(fh->fmt + 24) == 1);

            if (!pcm || channels < 1 || channels > 2 ||
                (bits != 8 && bits != 16 && bits != 24 && bits != 32))
            {
                fh->last_result = -1;
                *consumed = off;
                return MODCALL_ERROR;
            }

            fh->rate = (int32_t)rate;
            fh->channels = (int32_t)channels;
            fh->bits = (int32_t)bits;
            fh->ready = 1;

            fh->phase = fh->skip ? WAV_SKIP : WAV_CHUNK;
            continue;
        }

        /* ---------------------------------------------------------- WAV_DATA */
        {
            const uint32_t bps = (uint32_t)fh->bits / 8u;
            const uint32_t bpframe = bps * (uint32_t)fh->channels;
            size_t avail = n - off;

            if (fh->left != 0xFFFFFFFFu && avail > fh->left)
                avail = fh->left;

            size_t frames = avail / bpframe;

            /* The caller's buffer is int32 samples and this ALWAYS emits stereo
             * (mono is duplicated), so the frame ceiling is capacity/2. */
            const size_t max_frames = call->pcm ? call->pcm_capacity / 2 : 0;

            if (frames > max_frames)
                frames = max_frames;

            if (frames == 0)
            {
                if (fh->left == 0)
                {
                    *consumed = off;
                    return MODCALL_END;
                }
                if (!call->pcm)
                {
                    /* Header-only probe: nothing to write, but the parse has
                     * advanced as far as the window allows. */
                    *consumed = off;
                    return MODCALL_OK;
                }
                goto need_more;
            }

            int32_t *out = call->pcm;

            for (size_t f = 0; f < frames; f++)
            {
                const uint8_t *base = in + off + f * bpframe;

                if (fh->channels == 1)
                {
                    const int32_t v = wav_sample(base, (uint32_t)fh->bits);

                    out[f * 2] = v;
                    out[f * 2 + 1] = v;
                }
                else
                {
                    for (uint32_t c = 0; c < 2; c++)
                        out[f * 2 + c] = wav_sample(base + c * bps, (uint32_t)fh->bits);
                }
            }

            off += frames * bpframe;
            if (fh->left != 0xFFFFFFFFu)
                fh->left -= (uint32_t)(frames * bpframe);

            *samples = frames * 2;
            *consumed = off;
            return MODCALL_OK;
        }
    }

need_more:
    *consumed = off;
    return off ? MODCALL_OK : MODCALL_NEED_INPUT;
}

/*
 * The module's one entry point.
 *
 * call->in / in_len       compressed bytes
 * call->consumed          out: how many the decoder used
 * call->pcm / capacity    out: interleaved samples, int32 left-justified
 * call->pcm_samples       out: how many written
 * call->state             caller-allocated block for the decoder object
 * call->state_size        its size
 *
 * Returns MODCALL_OK / NEED_INPUT / END / ERROR.
 */
extern "C" int32_t mod_entry(modcall_t *call);

extern "C" int32_t mod_entry(modcall_t *call)
{
    const modhost_t *h = host();

    if (!h || h->abi_version != MODHOST_ABI_VERSION)
        return MODCALL_ERROR;
    if (!call || !call->state || call->state_size < sizeof(audio_handle_t))
        return MODCALL_ERROR;

    audio_handle_t *fh = (audio_handle_t *)call->state;

    /*
     * TEARDOWN. A call with no input asks us to destroy the decoder and release
     * what it allocated through the host table.
     *
     * WITHOUT THIS THE BUFFERS LEAK ON EVERY TRACK. micro-flac keeps its
     * working buffers until ~FLACDecoder(), and the caller only ever freed the
     * state BLOCK it owns, not what lived inside it -- so each track leaked its
     * buffer, measured at 41 KB of PSRAM and 356 bytes of internal RAM. Four or
     * five tracks of that, and a later allocation fails. minimp3 owns nothing,
     * so its teardown is only bookkeeping.
     */
    if (!call->in && call->in_len == 0)
    {
        if (fh->magic == FLAC_HANDLE_MAGIC)
            ((micro_flac::FLACDecoder *)decoder_at(fh))->~FLACDecoder();

        /*
         * VORBIS OWNS ITS WHOLE TREE, so its teardown is the only one that
         * actually frees: stb_vorbis allocates the decoder struct and every
         * codebook through the host table, and stb_vorbis_close() returns all
         * of it. Without this a stream would leak 160 to 215 KiB of PSRAM per
         * track -- the same shape as the 41 KB-per-track leak entry 52 records
         * for micro-flac, but an order of magnitude larger.
         */
        if (fh->magic == VORBIS_HANDLE_MAGIC && fh->dec)
            stb_vorbis_close((stb_vorbis *)fh->dec);

        fh->dec = nullptr;

        fh->magic = 0;
        fh->ready = 0;
        fh->format = AUDIO_FMT_NONE;
        return MODCALL_OK;
    }

    fh->calls++;

    /*
     * FIRST CALL: DECIDE THE FORMAT, THEN BUILD THAT DECODER.
     *
     * A sniffer that cannot recognise the first bytes returns ERROR rather than
     * guessing, and the player reports "decode error" with the file named -- a
     * wrong guess here would decode noise at the wrong rate, which sounds like a
     * broken file rather than like an unsupported one.
     */
    if (fh->magic != FLAC_HANDLE_MAGIC && fh->magic != MP3_HANDLE_MAGIC &&
        fh->magic != WAV_HANDLE_MAGIC && fh->magic != VORBIS_HANDLE_MAGIC)
    {
        fh->format = sniff_format(call->in, call->in_len);

        if (fh->format == AUDIO_FMT_FLAC)
        {
            new (decoder_at(fh)) micro_flac::FLACDecoder();
            fh->magic = FLAC_HANDLE_MAGIC;
            fh->ready = 0;
        }
        else if (fh->format == AUDIO_FMT_MP3)
        {
            mp3dec_init((mp3dec_t *)decoder_at(fh));
            fh->magic = MP3_HANDLE_MAGIC;
            fh->ready = 0;
            fh->skip = 0;

            /* An ID3v2 tag is counted out before the first frame is looked for.
             * A header that does not parse leaves skip at zero and the decoder is
             * handed the bytes as they are, which is what an MP3 with no tag looks
             * like anyway. */
            if (call->in_len >= 3 && call->in[0] == 'I' && call->in[1] == 'D' &&
                call->in[2] == '3')
                fh->skip = id3_total(call->in, call->in_len);
        }
        else if (fh->format == AUDIO_FMT_VORBIS)
        {
            /* NOTHING IS BUILT YET: stb_vorbis cannot open until it has the
             * whole header set, and this call may not have it. vorbis_frame()
             * retries the open on each call and sets `dec` when it succeeds, so
             * the sniffer only has to mark which decoder this is. */
            fh->magic = VORBIS_HANDLE_MAGIC;
            fh->ready = 0;
            fh->dec = nullptr;
        }
        else if (fh->format == AUDIO_FMT_WAV)
        {
            /* No decoder object: the parser's state IS the handle. Everything it
             * needs is in the tail added for it, and it allocates nothing. */
            fh->magic = WAV_HANDLE_MAGIC;
            fh->ready = 0;
            fh->phase = WAV_RIFF;
            fh->skip = 0;
            fh->left = 0;
            fh->need = 0;
            fh->fmt_got = 0;
        }
        else
        {
            fh->format = AUDIO_FMT_NONE;
            return MODCALL_ERROR;
        }
    }

    /* -------------------------------------------------------- VORBIS */
    if (fh->magic == VORBIS_HANDLE_MAGIC)
    {
        size_t consumed = 0, samples = 0;

        const int32_t r = vorbis_frame(fh, call, &consumed, &samples);

        fh->last_result = r;
        fh->last_consumed = consumed;

        if (call->consumed)
            *call->consumed = consumed;
        if (call->pcm_samples)
            *call->pcm_samples = samples;

        return r;
    }

    /* ----------------------------------------------------------- WAV */
    if (fh->magic == WAV_HANDLE_MAGIC)
    {
        size_t consumed = 0, samples = 0;

        const int32_t r = wav_decode(fh, call, &consumed, &samples);

        fh->last_result = r;
        fh->last_consumed = consumed;

        if (call->consumed)
            *call->consumed = consumed;
        if (call->pcm_samples)
            *call->pcm_samples = samples;

        return r;
    }

    /* ----------------------------------------------------------- MP3 */
    if (fh->magic == MP3_HANDLE_MAGIC)
    {
        size_t consumed = 0, samples = 0;

        /* Discarding tag bytes is a call that consumes and produces nothing. */
        if (fh->skip)
        {
            const size_t take = call->in_len < fh->skip ? call->in_len
                                                            : fh->skip;

            fh->skip -= (uint32_t)take;
            if (call->consumed)
                *call->consumed = take;
            if (call->pcm_samples)
                *call->pcm_samples = 0;
            return MODCALL_OK;
        }

        const int32_t r = mp3_frame(fh, call, &consumed, &samples);

        fh->last_result = r;
        fh->last_consumed = consumed;

        if (call->consumed)
            *call->consumed = consumed;
        if (call->pcm_samples)
            *call->pcm_samples = samples;

        return r;
    }

    /* ---------------------------------------------------------- FLAC */
    micro_flac::FLACDecoder *dec = (micro_flac::FLACDecoder *)decoder_at(fh);

    size_t out_samples = fh->ready ? dec->get_output_buffer_size_samples() : 0;

    fh->rate = fh->rate;        /* keep the members live for the debugger */
    size_t consumed = 0, samples = 0;
    const size_t pcm_cap = call->pcm_capacity;

    if (out_samples > pcm_cap)
        out_samples = pcm_cap;

    const micro_flac::FLACDecoderResult r =
        dec->decode(call->in, call->in_len, fh->ready ? call->pcm : nullptr,
                    out_samples, consumed, samples);

    fh->last_result = (int32_t)r;
    fh->last_consumed = consumed;

    if (call->consumed)
        *call->consumed = consumed;

    if (r == micro_flac::FLAC_DECODER_HEADER_READY)
    {
        const micro_flac::FLACStreamInfo &si = dec->get_stream_info();

        fh->ready = 1;
        fh->rate = (int32_t)si.sample_rate();
        fh->channels = (int32_t)si.num_channels();
        fh->bits = (int32_t)si.bits_per_sample();
        if (call->pcm_samples)
            *call->pcm_samples = 0;
        return MODCALL_OK;
    }

    if (r == micro_flac::FLAC_DECODER_SUCCESS)
    {
        if (call->pcm_samples)
            *call->pcm_samples = samples;
        return MODCALL_OK;
    }

    if (r == micro_flac::FLAC_DECODER_NEED_MORE_DATA)
    {
        if (call->pcm_samples)
            *call->pcm_samples = 0;
        return MODCALL_NEED_INPUT;
    }

    if (r == micro_flac::FLAC_DECODER_END_OF_STREAM)
        return MODCALL_END;

    return MODCALL_ERROR;
}
