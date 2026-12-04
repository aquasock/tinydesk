/*
 * audiomod.cpp - the audio decoders as ONE loadable module: FLAC and MP3.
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
 * ONE BLOB, TWO FORMATS, CHOSEN BY SNIFFING THE CONTAINER. The firmware does not
 * say which decoder to use: the module looks at the first bytes it is handed.
 * "fLaC" is FLAC; "ID3" or a 0xFF frame sync is MPEG audio. That keeps
 * `modcall_t` -- the ABI the firmware and every blob agree on -- unchanged, which
 * is worth more than the two bytes a format field would have cost.
 *
 * THE OUTPUT CONVENTION IS ONE, NOT TWO. micro-flac produces int32 samples
 * left-justified; minimp3 produces int16. Rather than teach the firmware two
 * conventions and have it branch on the handle's magic, the MP3 path expands its
 * int16 frame to int32 IN PLACE (see mp3_decode), so every format hands the
 * player the same thing. The player's loop is unchanged by the arrival of MP3.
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
    uint32_t id3_left;          /* ID3v2 bytes still to discard; MP3 only */
    uint32_t format;            /* AUDIO_FMT_* */
} audio_handle_t;

_Static_assert(sizeof(audio_handle_t) == 40, "handle must keep 8-byte alignment for the decoders");

#define FLAC_HANDLE_MAGIC   0x464C4143U     /* "FLAC" */
#define MP3_HANDLE_MAGIC    0x4D503320U     /* "MP3 " */

enum { AUDIO_FMT_NONE = 0, AUDIO_FMT_FLAC = 1, AUDIO_FMT_MP3 = 2 };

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

    if (s > 0 && !fh->ready)
    {
        fh->rate = info.hz;
        fh->channels = info.channels;
        fh->bits = 16;
        fh->ready = 1;
    }

    *samples = n16;
    return MODCALL_OK;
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
    if (fh->magic != FLAC_HANDLE_MAGIC && fh->magic != MP3_HANDLE_MAGIC)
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
            fh->id3_left = 0;

            /* An ID3v2 tag is counted out before the first frame is looked for.
             * A header that does not parse leaves id3_left at zero and the
             * decoder is handed the bytes as they are, which is what an MP3 with
             * no tag looks like anyway. */
            if (call->in_len >= 3 && call->in[0] == 'I' && call->in[1] == 'D' &&
                call->in[2] == '3')
                fh->id3_left = id3_total(call->in, call->in_len);
        }
        else
        {
            fh->format = AUDIO_FMT_NONE;
            return MODCALL_ERROR;
        }
    }

    /* ----------------------------------------------------------- MP3 */
    if (fh->magic == MP3_HANDLE_MAGIC)
    {
        size_t consumed = 0, samples = 0;

        /* Discarding tag bytes is a call that consumes and produces nothing. */
        if (fh->id3_left)
        {
            const size_t take = call->in_len < fh->id3_left ? call->in_len
                                                            : fh->id3_left;

            fh->id3_left -= (uint32_t)take;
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
