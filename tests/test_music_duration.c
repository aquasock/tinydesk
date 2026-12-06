/*
 * test_music_duration.c - reading a track's length out of its own header.
 *
 * The progress bar is only as honest as this answer, so the tests are mostly
 * about the cases where a plausible-looking reader gives a WRONG number rather
 * than none: a FLAC that declares zero samples, an MP3 whose length can only be
 * estimated from its bitrate, an Ogg whose granule is the "-1" a mid-stream page
 * carries, and a WAV with metadata chunks in front of its samples.
 *
 * Each case builds a real byte sequence in a temp file, so this exercises the
 * dispatch on the magic as well as the parsers themselves.
 */

#include "../ports/twatchultra/main/wav.c"
#include "../ports/twatchultra/main/music_duration.c"
#include "td_test.h"

#include <stdlib.h>

static uint8_t s_buf[16384];

static size_t put_be32(uint8_t *b, size_t at, uint32_t v)
{
    b[at] = (uint8_t)(v >> 24);
    b[at + 1] = (uint8_t)(v >> 16);
    b[at + 2] = (uint8_t)(v >> 8);
    b[at + 3] = (uint8_t)v;
    return at + 4;
}

static size_t put_le32(uint8_t *b, size_t at, uint32_t v)
{
    b[at] = (uint8_t)v;
    b[at + 1] = (uint8_t)(v >> 8);
    b[at + 2] = (uint8_t)(v >> 16);
    b[at + 3] = (uint8_t)(v >> 24);
    return at + 4;
}

static size_t put_le16(uint8_t *b, size_t at, uint16_t v)
{
    b[at] = (uint8_t)v;
    b[at + 1] = (uint8_t)(v >> 8);
    return at + 2;
}

/* Probe a buffer, and say what it came back with. */
static uint32_t duration_of(const uint8_t *b, size_t n)
{
    FILE *f = tmpfile();

    if (!f)
        return 0;
    fwrite(b, 1, n, f);
    rewind(f);

    const uint32_t s = music_duration_seconds(f, s_buf, sizeof s_buf);

    fclose(f);
    return s;
}

/* --------------------------------------------------------------- FLAC */

static size_t mk_flac(uint8_t *b, uint32_t rate, uint64_t total, unsigned chan, unsigned bps)
{
    size_t at = 0;

    memcpy(b, "fLaC", 4);
    at = 4;

    /* STREAMINFO, marked last-and-only. */
    b[at++] = 0x80;
    b[at++] = 0x00;
    b[at++] = 0x00;
    b[at++] = 34;

    uint8_t *si = b + at;

    memset(si, 0, 34);
    si[0] = 0x10;                       /* min block 4096 */
    si[2] = 0x10;                       /* max block 4096 */
    si[10] = (uint8_t)(rate >> 12);
    si[11] = (uint8_t)(rate >> 4);
    si[12] = (uint8_t)(((rate & 0xF) << 4) | ((chan - 1) << 1) | (((bps - 1) >> 4) & 1));
    si[13] = (uint8_t)((((bps - 1) & 0xF) << 4) | ((total >> 32) & 0xF));
    si[14] = (uint8_t)(total >> 24);
    si[15] = (uint8_t)(total >> 16);
    si[16] = (uint8_t)(total >> 8);
    si[17] = (uint8_t)total;

    return at + 34;
}

static void test_flac(void)
{
    size_t n = mk_flac(s_buf, 44100, 44100u * 187u, 2, 16);

    CHECK_EQ(duration_of(s_buf, n), 187);

    /* 48 kHz, 8 minutes. */
    n = mk_flac(s_buf, 48000, 48000u * 480u, 2, 16);
    CHECK_EQ(duration_of(s_buf, n), 480);

    /* MONO AT 8 kHz, the low edge this port's Ogg work already measured. */
    n = mk_flac(s_buf, 8000, 8000u * 5u, 1, 8);
    CHECK_EQ(duration_of(s_buf, n), 5);

    /*
     * A FLAC IS ALLOWED TO SAY ZERO, which means "the encoder did not know" --
     * a stream written to a pipe. That must read as UNKNOWN, not as a
     * zero-length track, because zero would draw a full bar on the first tick.
     */
    n = mk_flac(s_buf, 44100, 0, 2, 16);
    CHECK_EQ(duration_of(s_buf, n), 0);

    /* A truncated header is unknown rather than a guess. */
    n = mk_flac(s_buf, 44100, 44100u * 10u, 2, 16);
    CHECK_EQ(duration_of(s_buf, n - 10), 0);

    /* Magic right, first block not STREAMINFO: not something to read. */
    n = mk_flac(s_buf, 44100, 44100u * 10u, 2, 16);
    s_buf[4] = 0x84;                    /* block type 4, VORBIS_COMMENT */
    CHECK_EQ(duration_of(s_buf, n), 0);
}

/* ---------------------------------------------------------------- WAV */

static size_t mk_wav(uint8_t *b, uint32_t rate, uint16_t chan, uint16_t bits, uint32_t data_bytes)
{
    const uint16_t block = (uint16_t)(chan * (bits / 8));
    size_t at = 0;

    memcpy(b, "RIFF", 4);
    at = 4;
    at = put_le32(b, at, (uint32_t)(36 + data_bytes));
    memcpy(b + at, "WAVE", 4);
    at += 4;

    memcpy(b + at, "fmt ", 4);
    at += 4;
    at = put_le32(b, at, 16);
    at = put_le16(b, at, 1);            /* PCM */
    at = put_le16(b, at, chan);
    at = put_le32(b, at, rate);
    at = put_le32(b, at, rate * block);
    at = put_le16(b, at, block);
    at = put_le16(b, at, bits);

    memcpy(b + at, "data", 4);
    at += 4;
    at = put_le32(b, at, data_bytes);

    return at;
}

static void test_wav(void)
{
    /* Ten seconds of 44.1 kHz stereo 16-bit, declared but not present -- the
     * parser reads the length, not the samples. */
    size_t n = mk_wav(s_buf, 44100, 2, 16, 44100u * 4u * 10u);
    CHECK_EQ(duration_of(s_buf, n), 10);

    n = mk_wav(s_buf, 8000, 1, 8, 8000u * 1u * 3u);
    CHECK_EQ(duration_of(s_buf, n), 3);

    n = mk_wav(s_buf, 48000, 2, 24, 48000u * 6u * 60u);
    CHECK_EQ(duration_of(s_buf, n), 60);
}

/* ---------------------------------------------------------------- MP3 */

/* One MPEG-1 Layer III frame header, stereo, 128 kbps, 44.1 kHz, no CRC. */
static size_t mk_mp3_frame_tag(uint8_t *b, size_t at, uint32_t frames)
{
    b[at] = 0xFF;
    b[at + 1] = 0xFB;                   /* MPEG-1, Layer III, no CRC */
    b[at + 2] = 0x90;                   /* 128 kbps, 44100 Hz */
    b[at + 3] = 0x00;                   /* stereo */
    at += 4;

    /* 32 bytes of side information, then the tag. */
    memset(b + at, 0, 32);
    at += 32;

    memcpy(b + at, "Xing", 4);
    at += 4;
    at = put_be32(b, at, 1);            /* flags: frames present */
    at = put_be32(b, at, frames);
    return at;
}

static void test_mp3(void)
{
    /*
     * WITH A Xing TAG the length is exact: frames x 1152 samples at 44.1 kHz.
     * 1000 frames is 26.12 s, which truncates to 26.
     */
    size_t n = mk_mp3_frame_tag(s_buf, 0, 1000);
    CHECK_EQ(duration_of(s_buf, n), 26);

    /* 5000 frames: 130.6 s -> 130. */
    n = mk_mp3_frame_tag(s_buf, 0, 5000);
    CHECK_EQ(duration_of(s_buf, n), 130);


    /*
     * AN ID3v2 TAG IS NOT AUDIO, and the CBR estimate divides a byte count by
     * the bitrate -- so the tag's bytes have to be subtracted or the answer is
     * inflated by their share. A 1 MB cover on a 30-second track reported 95
     * seconds before this was fixed.
     */
    {
        uint8_t *big = (uint8_t *)calloc(2000000, 1);
        CHECK(big != NULL);
        if (big)
        {
            /* ID3v2 header claiming a 1,000,000-byte tag, then a valid frame. */
            memcpy(big, "ID3", 3);
            big[3] = 3;
            size_t tsz = 1000000;
            big[6] = (uint8_t)((tsz >> 21) & 0x7F);
            big[7] = (uint8_t)((tsz >> 14) & 0x7F);
            big[8] = (uint8_t)((tsz >> 7) & 0x7F);
            big[9] = (uint8_t)(tsz & 0x7F);

            /* The size field excludes the 10-byte header, so the audio starts
             * at 10 + tsz -- getting this wrong was a bug in this test, not in
             * the parser. */
            size_t at = 10 + tsz;
            big[at] = 0xFF; big[at+1] = 0xFB; big[at+2] = 0x90; big[at+3] = 0x00;

            /* 160,000 bytes of audio after the tag at 128 kbps = 10 s. */
            const size_t total = at + 160000;
            CHECK_EQ(duration_of(big, total) >= 9 && duration_of(big, total) <= 11, 1);

            /*
             * AND A TAG WHOSE SIZE FIELD CLAIMS MORE THAN THE FILE. That used to
             * return 0, which hid the whole progress bar and its clocks; the
             * parser must still estimate from what it can see.
             */
            memset(big, 0, 64);
            memcpy(big, "ID3", 3);
            big[3] = 3;
            big[6] = big[7] = big[8] = big[9] = 0x7F;   /* ~256 MB */
            big[40] = 0xFF; big[41] = 0xFB; big[42] = 0x90; big[43] = 0x00;
            CHECK(duration_of(big, 160040) > 0);        /* not silently zero */
            free(big);
        }
    }


    /*
     * A ZERO-SIZE ID3 TAG WITH COVER ART BEHIND IT -- the real failure.
     *
     * This is what `01. American Idiot` on the watch's card has: "ID3" present,
     * the 32-bit size field zero, and then tens of kilobytes of tag payload
     * before any audio. The parser used to skip ten bytes, scan 4 KB of art for
     * a frame sync, find none and answer 0 -- which hid the whole progress bar.
     * The frame is now FOUND anywhere in the first 512 KB.
     */
    {
        const size_t art = 50000;
        uint8_t *big = (uint8_t *)calloc(art + 200000, 1);
        CHECK(big != NULL);
        if (big)
        {
            memcpy(big, "ID3", 3);
            big[3] = 3;
            /* size bytes 6..9 stay zero -- the defect being reproduced */
            memset(big + 10, 0x5A, art - 10);      /* "cover art" */

            size_t at = art;
            big[at] = 0xFF; big[at+1] = 0xFB; big[at+2] = 0x90; big[at+3] = 0x00;

            const size_t total = at + 160000;      /* 10 s at 128 kbps */
            const uint32_t d = duration_of(big, total);

            if (!(d >= 9 && d <= 11))
                printf("  zero-size tag: got %u, expected ~10\n", d);
            CHECK(d >= 9 && d <= 11);
            free(big);
        }
    }

    /*
     * WITHOUT A TAG the answer is the file size over the bitrate, which is
     * exact for CBR. 160,000 bytes at 128 kbps is exactly 10 s -- allocated
     * rather than built in the scratch above, because the point of the case is a
     * file whose SIZE is the only thing that says how long it is.
     */
    uint8_t *big = (uint8_t *)calloc(160000, 1);

    CHECK(big != NULL);

    if (big)
    {
        big[0] = 0xFF;
        big[1] = 0xFB;
        big[2] = 0x90;
        big[3] = 0x00;
        CHECK_EQ(duration_of(big, 160000), 10);

        /* Half the size, half the length: the relationship has to be linear or
         * it is not reading the file size at all. */
        CHECK_EQ(duration_of(big, 80000), 5);
        free(big);
    }
}

/* ---------------------------------------------------------------- Ogg */

static size_t mk_ogg(uint8_t *b, uint32_t rate, uint64_t granule)
{
    size_t at = 0;

    /* First page: BOS, one 16-byte segment holding the ident header. */
    memcpy(b, "OggS", 4);
    at = 4;
    b[at++] = 0;                        /* version */
    b[at++] = 0x02;                     /* BOS */
    at = put_le32(b, at, 0);            /* granule low */
    at = put_le32(b, at, 0);            /* granule high */
    at = put_le32(b, at, 1);            /* serial */
    at = put_le32(b, at, 0);            /* sequence */
    at = put_le32(b, at, 0);            /* crc */
    b[at++] = 1;                        /* one segment */
    b[at++] = 16;                       /* 16 bytes */

    b[at++] = 0x01;                     /* packet type: ident */
    memcpy(b + at, "vorbis", 6);
    at += 6;
    at = put_le32(b, at, 0);            /* vorbis version */
    b[at++] = 2;                        /* channels */
    at = put_le32(b, at, rate);

    /* A last page carrying the granule, which is the PCM sample count. */
    memcpy(b + at, "OggS", 4);
    at += 4;
    b[at++] = 0;
    b[at++] = 0x04;                     /* EOS */
    at = put_le32(b, at, (uint32_t)granule);
    at = put_le32(b, at, (uint32_t)(granule >> 32));
    at = put_le32(b, at, 1);
    at = put_le32(b, at, 9);
    at = put_le32(b, at, 0);
    b[at++] = 0;

    return at;
}

static void test_ogg(void)
{
    size_t n = mk_ogg(s_buf, 44100, 44100u * 95u);
    CHECK_EQ(duration_of(s_buf, n), 95);

    n = mk_ogg(s_buf, 48000, 48000u * 300u);
    CHECK_EQ(duration_of(s_buf, n), 300);

    /*
     * A GRANULE OF -1 MEANS "NOT THE LAST PAGE", and taking it would give a
     * nonsense length. With no other page to fall back on the answer is
     * unknown rather than enormous.
     */
    n = mk_ogg(s_buf, 44100, UINT64_MAX);
    CHECK_EQ(duration_of(s_buf, n), 0);

    /*
     * A LARGE LAST PAGE, which is the case that failed on a real file. An Ogg
     * page may carry about 65 KB, so an encoder that emits big pages puts the
     * last page's header far further from the end than a single small read
     * reaches; the first version of this parser read one 8 KB window and
     * reported "unknown" for an ordinary ten-second file.
     *
     * Built here by padding the final page's payload, so the magic sits more
     * than one window back from EOF.
     */
    {
        static uint8_t big[100000];
        size_t at = 0;

        memcpy(big, "OggS", 4);
        at = 4;
        big[at++] = 0;
        big[at++] = 0x02;
        at = put_le32(big, at, 0);
        at = put_le32(big, at, 0);
        at = put_le32(big, at, 1);
        at = put_le32(big, at, 0);
        at = put_le32(big, at, 0);
        big[at++] = 1;
        big[at++] = 16;
        big[at++] = 0x01;
        memcpy(big + at, "vorbis", 6);
        at += 6;
        at = put_le32(big, at, 0);
        big[at++] = 2;
        at = put_le32(big, at, 44100);

        const size_t last_page = at;

        memcpy(big + at, "OggS", 4);
        at += 4;
        big[at++] = 0;
        big[at++] = 0x04;
        at = put_le32(big, at, 44100u * 42u);
        at = put_le32(big, at, 0);
        at = put_le32(big, at, 1);
        at = put_le32(big, at, 9);
        at = put_le32(big, at, 0);
        big[at++] = 0;

        /* Pad the payload so the header ends up ~40 KB before EOF. */
        memset(big + at, 0x5A, 40000);
        at += 40000;

        CHECK(at - last_page > 8192);        /* the window has to be walked */
        CHECK_EQ(duration_of(big, at), 42);
    }
}

/* ------------------------------------------------------------ refusals */

static void test_refusals(void)
{
    /* Nonsense magic: not one of the four, and the MP3 scan finds no sync. */
    memset(s_buf, 0x5A, 400);
    CHECK_EQ(duration_of(s_buf, 400), 0);

    /* Empty file. */
    CHECK_EQ(duration_of(s_buf, 0), 0);

    /* A file shorter than any header. */
    memcpy(s_buf, "fLaC", 4);
    CHECK_EQ(duration_of(s_buf, 4), 0);

    /* No buffer, no file. */
    CHECK_EQ(music_duration_seconds(NULL, s_buf, sizeof s_buf), 0);

    FILE *f = tmpfile();
    CHECK(f != NULL);
    if (f)
    {
        CHECK_EQ(music_duration_seconds(f, NULL, sizeof s_buf), 0);
        CHECK_EQ(music_duration_seconds(f, s_buf, 8), 0);
        fclose(f);
    }
}

int main(void)
{
    test_flac();
    test_wav();
    test_mp3();
    test_ogg();
    test_refusals();
    return TD_TEST_RESULT();
}
