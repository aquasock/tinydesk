/*
 * music_duration.c - read a track's total playing time from its own header.
 *
 * FOUR CONTAINERS, FOUR DIFFERENT PLACES THE LENGTH LIVES, and none of them is
 * shared, which is why this is a dispatch on the magic rather than one parser:
 *
 *   FLAC  STREAMINFO carries total_samples as a 36-bit field, and the container
 *         header is a fixed 38 bytes at the front. Exact.
 *   WAV   the `data` chunk's byte count over the byte rate. Exact, and the chunk
 *         walk is wav_parse()'s rather than a second copy of it.
 *   MP3   a Xing/Info tag states the frame count; without one the length is only
 *         known by dividing the file size by the bitrate, which is exact for CBR
 *         and an estimate for VBR.
 *   Ogg   the last page's granule position is the PCM sample count. Exact, and it
 *         is the one that has to read the END of the file.
 *
 * WHAT THIS DOES NOT DO. It does not validate streams -- the decoder is the
 * authority on whether a file plays. This answers "how long is it" and returns 0
 * for anything it cannot read, including a file that would fail to decode
 * anyway. A wrong duration is worse than no duration, because a bar that reaches
 * the end early reads as a player bug.
 */
#include "music_duration.h"

#include <string.h>

#include "wav.h"

/* The most this will read from the head of a file. Bigger than any header this
 * port's formats carry in front of their samples, and small enough to be the
 * caller's existing buffer. */
#define HEAD_MAX 16384

static uint32_t dur_be32(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static uint32_t dur_le32(const uint8_t *b)
{
    return ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | b[0];
}

static uint64_t dur_le64(const uint8_t *b)
{
    return ((uint64_t)dur_le32(b + 4) << 32) | dur_le32(b);
}

/* Seconds from a sample count, refusing the impossible rather than dividing by
 * it. A zero rate means STREAMINFO was not where it should have been. */
static uint32_t seconds_of(uint64_t samples, uint32_t rate)
{
    if (rate == 0 || samples == 0)
        return 0;

    const uint64_t s = samples / rate;

    return s > UINT32_MAX ? 0 : (uint32_t)s;
}

/* ------------------------------------------------------------------ FLAC */

/*
 * STREAMINFO IS ALWAYS THE FIRST METADATA BLOCK, which the format requires, so
 * this needs no walk: after the four-byte magic, one block header, then the
 * block. Inside its 34 bytes the last field of interest is the 36-bit sample
 * count, which begins in the low nibble of byte 13 -- the byte before it holds
 * the tail of the 20-bit rate.
 */
static uint32_t flac_duration(const uint8_t *b, size_t n)
{
    if (n < 4 + 4 + 34)
        return 0;

    const uint8_t *mh = b + 4;
    const unsigned type = mh[0] & 0x7F;
    const unsigned len = ((unsigned)mh[1] << 16) | ((unsigned)mh[2] << 8) | mh[3];

    if (type != 0 || len < 34)
        return 0;

    const uint8_t *si = b + 8;

    const uint32_t rate = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | (si[12] >> 4);
    const uint64_t total = ((uint64_t)(si[13] & 0x0F) << 32) | ((uint64_t)si[14] << 24) |
                           ((uint64_t)si[15] << 16) | ((uint64_t)si[16] << 8) | si[17];

    return seconds_of(total, rate);
}

/* ------------------------------------------------------------------- WAV */

/*
 * THE CHUNK WALK IS wav_parse()'s, DELIBERATELY. A second implementation of the
 * RIFF walk here would be a second thing to keep right, and this project has
 * already recorded that a fixed-offset reader plays metadata as samples and does
 * not fail loudly.
 *
 * THE BYTE RATE IS COMPUTED FROM CHANNELS AND DEPTH rather than read from the
 * fmt chunk's own field, because a file that disagrees with itself about its
 * own block alignment should be believed about the format, not the summary.
 */
static uint32_t wav_duration(const uint8_t *b, size_t n)
{
    wav_info_t info;

    if (wav_parse(b, n, &info) != WAV_OK)
        return 0;

    const uint32_t block = (uint32_t)info.channels * ((uint32_t)(info.bits + 7u) / 8u);

    if (block == 0 || info.rate == 0)
        return 0;

    return (uint32_t)((uint64_t)info.data_bytes / ((uint64_t)block * info.rate));
}

/* ------------------------------------------------------------------- Ogg */

/*
 * THE GRANULE OF THE LAST PAGE IS THE SAMPLE COUNT, and that is the only place an
 * Ogg Vorbis stream states its length as a number: the ident header has the rate
 * but not the duration, and the audio packets are variable-length.
 *
 * SO THE SCAN RUNS BACKWARDS FROM THE END OF THE FILE for the last "OggS", and
 * takes the first one whose granule is not the all-ones "-1" a page that is not
 * the last of a stream carries.
 *
 * THE TAIL IS WALKED IN WINDOWS, NOT READ ONCE, and that is the bug this cycle
 * found on a real file rather than a synthetic one: a single Ogg page may carry up
 * to 255 segments of 255 bytes, about 65 KB, so an encoder that emits large pages
 * -- ffmpeg does -- can put the last page's header further back than any buffer
 * worth keeping. The first version searched 8 KB and returned "unknown" for a
 * perfectly ordinary ten-second file. Each window overlaps the previous one by
 * three bytes so a magic split across a boundary is still found, and the walk is
 * bounded because one page is the most that ever has to be crossed.
 *
 * THE RATE COMES FROM THE IDENT HEADER AT THE FRONT, because the tail pages do
 * not carry it. Both halves are needed and they come from opposite ends of the
 * file.
 */
#define OGG_TAIL_WINDOW 16384
#define OGG_TAIL_MAX    (192 * 1024)

static uint32_t ogg_duration(FILE *f, const uint8_t *head, size_t head_len, uint8_t *scratch,
                             size_t scratch_len, long file_size)
{
    /* The ident header: page header (27 + segment table) then 0x01 "vorbis",
     * a 32-bit version, a channel count and the sample rate. */
    if (head_len < 35)
        return 0;

    const size_t nsegs = head[26];

    if (head_len < 27 + nsegs + 16)
        return 0;

    const uint8_t *payload = head + 27 + nsegs;

    if (payload[0] != 0x01 || memcmp(payload + 1, "vorbis", 6) != 0)
        return 0;

    const uint32_t rate = dur_le32(payload + 12);

    if (rate == 0)
        return 0;

    /* The tail. Each window is a bounded read that overlaps its neighbour by the
     * three bytes a magic could straddle; the walk stops at the start of the file
     * or after a page's worth, whichever comes first. */
    size_t window = scratch_len;

    if (window > OGG_TAIL_WINDOW)
        window = OGG_TAIL_WINDOW;

    if (window < 32)
        return 0;

    long end = file_size;
    long walked = 0;

    while (end > 0 && walked < OGG_TAIL_MAX)
    {
        long start = end - (long)window;

        if (start < 0)
            start = 0;

        if (fseek(f, start, SEEK_SET) != 0)
            return 0;

        const size_t got = fread(scratch, 1, (size_t)(end - start), f);

        if (got < 14)
            return 0;

        for (size_t i = got - 14; i-- > 0;)
        {
            if (memcmp(scratch + i, "OggS", 4) != 0)
                continue;

            /* granulepos is a signed 64-bit at offset 6; -1 marks a page that
             * is not the last of its stream. */
            const uint64_t granule = dur_le64(scratch + i + 6);

            if (granule == UINT64_MAX || granule == 0)
                continue;

            return seconds_of(granule, rate);
        }

        if (start == 0)
            break;

        walked += (long)window;
        end = start + 3;         /* three bytes of overlap, not a whole window */
    }

    return 0;
}

/* ------------------------------------------------------------------- MP3 */

/* Bitrates in kbps, indexed the way the frame header indexes them. Index 0 is
 * "free" and 15 is invalid; both are left as 0 here and refused by the caller. */
static const uint16_t s_bitrate_v1l3[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
static const uint16_t s_bitrate_v2l3[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};

static uint32_t mp3_rate(unsigned version, unsigned srate_ix)
{
    static const uint16_t v1[3] = {44100, 48000, 32000};
    static const uint16_t v2[3] = {22050, 24000, 16000};
    static const uint16_t v25[3] = {11025, 12000, 8000};

    if (srate_ix >= 3)
        return 0;

    if (version == 3)
        return v1[srate_ix];
    if (version == 2)
        return v2[srate_ix];
    if (version == 0)
        return v25[srate_ix];
    return 0;
}

/*
 * IS THIS A PLAUSIBLE MPEG LAYER III FRAME HEADER?
 *
 * The test is the same one mp3_duration() applies, factored out so a scan for the
 * first frame can reuse it rather than keeping a second opinion about what a
 * frame looks like.
 */
static bool mp3_frame_at(const uint8_t *b, size_t n)
{
    if (n < 4)
        return false;
    if (b[0] != 0xFF || (b[1] & 0xE0) != 0xE0)
        return false;

    const unsigned version = (b[1] >> 3) & 3;
    const unsigned layer = (b[1] >> 1) & 3;
    const unsigned br_ix = (b[2] >> 4) & 0xF;
    const unsigned sr_ix = (b[2] >> 2) & 3;

    return version != 1 && layer == 1 && br_ix != 0 && br_ix != 15 && sr_ix != 3;
}

/*
 * FIND THE FIRST REAL FRAME, rather than trusting the ID3 header to say where it is.
 *
 * THIS IS THE BUG THAT HID THE PROGRESS BAR ON A LONG TRACK. `01. American Idiot`
 * begins with an ID3v2 tag whose SIZE FIELD IS ZERO -- the tag is there, the size
 * is not -- so the parser skipped ten bytes, landed in the middle of the tag's
 * cover art, searched 4 KB of it for a frame sync, found none, and answered 0.
 * Zero means "the file did not say", so the window hid the bar and all three
 * clocks. A torrent rip does this; ordinary encoders write a real size.
 *
 * So the MP3 path now scans for a genuine frame header instead: the sync word,
 * a Layer III layer field, a real bitrate index and a real sample-rate index. A
 * zero-size tag, a padded tag, a tag written by a tool that lied about its length
 * and a file with no tag at all are then all the same case, which is why this
 * replaces the size arithmetic rather than patching around it.
 *
 * THE SCAN IS BOUNDED because it runs once per track, before playback, and a file
 * with no frame at all should not cost a full pass. The bound is counted FROM
 * WHERE THE SEARCH STARTS, and the start is the declared tag length when that
 * length is plausible -- so a 1 MB cover-art tag with a correct size field costs
 * no scanning at all, and only a tag that lies sends the search back to zero.
 * Chunks overlap by three bytes so a header split across a read boundary is still
 * found.
 *
 * Returns the file offset of the frame, or -1.
 */
#define MP3_SCAN_MAX (512L * 1024L)

static long mp3_first_frame(FILE *f, uint8_t *buf, size_t len, long file_size, long start)
{
    if (len < 8 || file_size <= 0 || start < 0 || start >= file_size)
        return -1;

    long limit = start + MP3_SCAN_MAX;
    if (limit > file_size)
        limit = file_size;

    for (long off = start; off < limit; off += (long)len - 3)
    {
        if (fseek(f, off, SEEK_SET) != 0)
            return -1;

        const size_t got = fread(buf, 1, len, f);

        if (got < 8)
            return -1;

        for (size_t i = 0; i + 4 <= got; i++)
        {
            if (mp3_frame_at(buf + i, got - i))
            {
                /* Re-read from the frame so the caller's buffer starts exactly
                 * there; simpler than shifting what is already in hand, and it
                 * costs one read. */
                if (fseek(f, off + (long)i, SEEK_SET) != 0)
                    return -1;
                return off + (long)i;
            }
        }
    }

    return -1;
}

/*
 * `audio_bytes` IS THE AUDIO ALONE, not the file size, and that distinction is a
 * bug this parameter exists to fix. The estimate divides a byte count by the
 * frame's bitrate, so any byte that is not audio inflates the answer by exactly
 * its share: a 1 MB cover-art ID3 tag on a 30-second file made this report 95
 * seconds, because the tag was being counted as if it were music. The caller
 * subtracts the tag it skipped and passes the result here.
 */
static uint32_t mp3_duration(const uint8_t *b, size_t n, long audio_bytes)
{
    /* A frame header plus the largest side-info block plus the tag itself. */
    for (size_t i = 0; i + 4 <= n && i < 4096; i++)
    {
        if (b[i] != 0xFF || (b[i + 1] & 0xE0) != 0xE0)
            continue;

        const unsigned version = (b[i + 1] >> 3) & 3;
        const unsigned layer = (b[i + 1] >> 1) & 3;
        const unsigned prot = b[i + 1] & 1;
        const unsigned br_ix = (b[i + 2] >> 4) & 0xF;
        const unsigned sr_ix = (b[i + 2] >> 2) & 3;
        const unsigned mode = (b[i + 3] >> 6) & 3;

        /* Only Layer III is what this port decodes, and only the three real
         * MPEG versions are worth reading. */
        if (version == 1 || layer != 1 || br_ix == 0 || br_ix == 15)
            continue;

        const uint32_t rate = mp3_rate(version, sr_ix);
        const uint32_t kbps = version == 3 ? s_bitrate_v1l3[br_ix] : s_bitrate_v2l3[br_ix];

        if (rate == 0 || kbps == 0)
            continue;

        const uint32_t spf = version == 3 ? 1152 : 576;

        /* Xing/Info sits after the header, a CRC if one is present, and the side
         * information, whose size depends on version and channel mode. */
        const size_t side = version == 3 ? (mode == 3 ? 17 : 32) : (mode == 3 ? 9 : 17);
        const size_t off = i + 4 + (prot ? 0 : 2) + side;

        if (off + 12 <= n && (memcmp(b + off, "Xing", 4) == 0 || memcmp(b + off, "Info", 4) == 0))
        {
            const uint32_t flags = dur_be32(b + off + 4);

            if (flags & 1)
                return seconds_of((uint64_t)dur_be32(b + off + 8) * spf, rate);
        }

        /* No tag: the bitrate is all there is. Exact for a constant-bitrate
         * file, an estimate for a variable one -- and the caller cannot tell
         * which, so this is the honest answer the format allows. */
        if (audio_bytes > 0)
            return (uint32_t)(((uint64_t)audio_bytes * 8u) / ((uint64_t)kbps * 1000u));

        return 0;
    }

    return 0;
}

/* ------------------------------------------------------------------ entry */

uint32_t music_duration_seconds(FILE *f, uint8_t *scratch, size_t scratch_len)
{
    if (!f || !scratch || scratch_len < 64)
        return 0;

    /* An ID3v2 tag can be larger than the head buffer -- a cover image is tens
     * of kilobytes -- and it is not audio, so it is skipped by its own declared
     * length rather than scanned through. */
    long file_size = 0;

    if (fseek(f, 0, SEEK_END) == 0)
        file_size = ftell(f);

    if (file_size <= 0)
        return 0;

    fseek(f, 0, SEEK_SET);

    size_t head_len = scratch_len > HEAD_MAX ? HEAD_MAX : scratch_len;
    size_t got = fread(scratch, 1, head_len, f);

    if (got < 12)
        return 0;

    if (memcmp(scratch, "fLaC", 4) == 0)
        return flac_duration(scratch, got);

    if (memcmp(scratch, "RIFF", 4) == 0 && memcmp(scratch + 8, "WAVE", 4) == 0)
        return wav_duration(scratch, got);

    if (memcmp(scratch, "OggS", 4) == 0)
        return ogg_duration(f, scratch, got, scratch, scratch_len, file_size);

    /*
     * THE MP3 PATH DOES NOT TRUST THE ID3 HEADER TO SAY WHERE THE AUDIO STARTS.
     *
     * It used to skip the declared tag length and search for a frame sync after
     * it. That is right for a correctly written tag and silently wrong for a file
     * whose size field is zero -- which is what `01. American Idiot` on this card
     * has: the skip was ten bytes, the scan ran through cover art and found no
     * sync, and the answer was 0, so the window hid the progress bar and its three
     * clocks. A torrent rip does this; ordinary encoders write a real size.
     *
     * So the first real frame is FOUND rather than computed to, and the tag's
     * declared length stops mattering entirely. That covers a zero-size tag, an
     * over-large one, a tag written by a tool that lied, and no tag at all with
     * one code path instead of four cases.
     */
    {
        /* WHERE TO START LOOKING. The declared tag length is used only when it
         * is plausible -- strictly inside the file -- because that is the case it
         * is there for, and honouring it turns a 1 MB cover-art tag from a scan
         * into a seek. A size of zero, or one that claims more than the file, is
         * treated as no information and the search starts at the top. */
        long start = 0;

        if (got >= 10 && memcmp(scratch, "ID3", 3) == 0)
        {
            const long skip = 10 + (long)(((size_t)(scratch[6] & 0x7F) << 21) +
                                          ((size_t)(scratch[7] & 0x7F) << 14) +
                                          ((size_t)(scratch[8] & 0x7F) << 7) +
                                          (size_t)(scratch[9] & 0x7F));

            if (skip > 10 && skip < file_size)
                start = skip;
        }

        const long frame = mp3_first_frame(f, scratch, head_len, file_size, start);

        if (frame >= 0)
        {
            const size_t got_frames = fread(scratch, 1, head_len, f);
            const long audio = file_size - frame;

            if (got_frames >= 4 && audio > 0)
                return mp3_duration(scratch, got_frames, audio);
        }
    }

    return 0;
}
