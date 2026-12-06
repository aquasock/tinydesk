/*
 * music_player.c - the FLAC player: a playback task, a playlist, and the two
 * shell commands that drive it (`music` and its alias `modflac`).
 *
 * WHAT THIS PROVES AND WHY IT EXISTS. micro-flac costs 31.7 KB inline in the app,
 * where only ~24 KB of headroom remained. As a module it costs the app image
 * nothing: the code lives in the 2 MB `modules` partition and executes from
 * there by XIP, so loading it spends no internal SRAM either. This command is
 * the integration point -- it decodes real audio through the module and plays it
 * through the same I2S path `music` uses.
 *
 * THE LOOP IS `music`'s WITH A FUNCTION POINTER IN THE MIDDLE:
 *
 *   read a window -> call the module's entry -> write the PCM -> repeat
 *
 * and the module gets its buffers from here, never from itself, which is what
 * keeps the memory cost visible to the firmware that has to live within it.
 *
 * THE TWO THINGS A MODULE NEEDS THAT THE APP MUST DO FOR IT:
 *   1. zero its .bss -- the firmware lends `g_modbss` and the module's linker
 *      script places .bss there, but nothing zeroes it unless the loader does.
 *   2. give it a state block -- the decoder object has no home in read-only
 *      flash, so it is placement-new'd inside a caller-provided buffer.
 */
#include "music_player.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "modhost.h"
#include "modload.h"
#include "music_duration.h"
#include "sound.h"
#include "tdsh.h"
#include "tdsh_board.h"
#include "uac2.h"
#include "usbhost.h"

__attribute__((unused)) static const char *TAG = "music";

#define MODFLAC_IN_BYTES    (16 * 1024)
/* A FLAC block is at most 4608 frames in this decoder's configuration, and the
 * module is handed this many samples at a time. Generous so an 8192-block
 * stream still fits. */
#define MODFLAC_OUT_FRAMES  8192
/*
 * The decoder object lives in here: a 40-byte handle the firmware reads, then
 * either micro-flac's FLACDecoder or minimp3's mp3dec_t placed after it.
 *
 * 8192 because mp3dec_t is 6,668 bytes -- measured with this toolchain's struct
 * rules, with minimp3's large tables left `static const` so they stay in the
 * module's flash. FLAC needs a few hundred. Anything smaller would have the
 * module refuse the block (it checks state_size) or, worse, the caller hand it
 * less than it places.
 */
#define MODFLAC_STATE_BYTES 8192

/*
 * THE MODULE'S HANDLE, AS WORD OFFSETS.
 *
 * `flac_handle_t` in modules/src/flacmod.cpp is the authority on this layout --
 * it is the module's own state and the module is what writes it. These offsets
 * exist because the firmware needs to read the stream rate before it opens the
 * amplifier, and because the status command reports the rest. Named once here
 * so the two places that decode the handle cannot drift apart.
 */
#define MODH_WORD_MAGIC   0
#define MODH_WORD_READY   1
#define MODH_WORD_RATE    2
#define MODH_WORD_CH      3
#define MODH_WORD_BITS    4
#define MODH_WORD_LAST    5
#define MODH_WORD_CONSUMED 6
#define MODH_WORD_CALLS   7
#define MODFLAC_WRITE_MS    1000
/*
 * THE PLAY TASK'S STACK IS SIZED BY THE BIGGEST DECODER, NOT BY THE FIRST ONE.
 *
 * 8,192 was enough for micro-flac and is not enough for minimp3:
 * `mp3dec_decode_frame()` has a 16,592-byte frame on this toolchain (measured
 * with -fstack-usage on the module object), because its synthesis and IMDCT
 * scratch live on the stack. Against an 8 KB stack that is a guaranteed
 * overflow -- and the symptom is not an error message, it is the watch
 * rebooting the moment an MP3 is started.
 *
 * 24,576 leaves 16,592 for the decoder and about 8 KB above it, which is more
 * than the 4,096 this project requires of a task running arbitrary code
 * (entry 41's rule). The stack lives in PSRAM, so the cost is PSRAM and not the
 * internal pool that is scarce here.
 */
#define MODFLAC_STACK       24576
#define MODFLAC_PRIO        3

static char s_path[MUSIC_PATH_MAX];
static TaskHandle_t s_task;
static volatile bool s_stop;
static volatile int s_state;
/* Which sink the last track played to, so the status line can say it. A track
 * that went silent is a routing question before it is a decoder question. */
static volatile bool s_out_dac;
/*
 * PAUSED IS A FLAG, NOT A STATE, AND THAT IS THE WHOLE DESIGN.
 *
 * The play loop's pause is "stop asking the amplifier for room", which needs no
 * unwinding: the stream stays open, the decoder keeps its position, and the I2S
 * ring drains over a few milliseconds so the speaker goes quiet by having
 * nothing to say rather than by being switched off. Resume clears the flag and
 * the loop carries on from the same sample.
 *
 * s_state therefore stays 1 while paused -- the task IS still playing a stream,
 * it is just not feeding it -- and the flag is what the status reports. Making
 * paused a fourth state would have meant every existing test of "== 1" (running,
 * end-of-track, auto-advance) had to learn about it, for a condition that lasts
 * as long as a thumb is on a button.
 */
static volatile bool s_pause;
static volatile uint32_t s_frames;
static volatile uint32_t s_calls;
/* The playlist entry being played, or -1 when a bare path was given. */
static volatile int s_index = -1;
static volatile int32_t s_verdict;

/*
 * THE TRACK'S TOTAL LENGTH, READ FROM THE FILE ONCE WHEN IT OPENS.
 *
 * The decoder cannot supply this: its state block carries rate, channels, depth
 * and bytes consumed, and nothing about the length of the stream, and adding a
 * field would be an ABI change reaching the blob and the module. The file states
 * its own length, so music_duration.c reads it there instead -- for nothing, in
 * the buffer the task already reads through.
 *
 * 0 means UNKNOWN, which the UI draws as no bar rather than a wrong one. A FLAC
 * is allowed to declare zero total samples and an MP3 without a Xing tag can only
 * be estimated, so unknown is a normal answer and not a failure.
 *
 * It is cleared when a track starts so a previous track's length cannot be drawn
 * against a new one's clock, and it is NOT cleared when one ends: a finished
 * track still has a length, and showing its bar full is what the end of a track
 * looks like.
 */
static volatile uint32_t s_duration;
/* The two figures `music` used to report from its own loop, kept because they
 * are the ones that diagnose a bad output path: a decode ERROR means the module
 * rejected the stream, a SHORT WRITE means the I2S DMA stopped taking samples
 * and audio was lost. Both look like "no sound" from the outside and neither
 * does from these counters. */
static volatile uint32_t s_errors;
static volatile uint32_t s_short;

/* ---------------------------------------------------------------- volume */

/*
 * THE PLAYER'S OWN VOLUME, AND WHY IT IS NOT THE EMULATOR'S.
 *
 * sound.c already carries a five-position volume control for the emulators
 * (Mute/25/50/75/Max, a cubic law, applied in sound_stream_write()). It is not
 * reused here, and the reason is structural rather than stylistic: that control
 * gates itself with s_vol_applies and resets to Mute every time a stream opens,
 * which is right for a game that should start silent and wrong for a track the
 * wearer has just asked to hear. Its gain is also applied in the MONO write path,
 * and this player does not go through that one.
 *
 * SO THE GAIN LIVES HERE, in the conversion loop every decoded sample already
 * passes through exactly once. That keeps the change inside the music line: no
 * emulator's audio moves, so the four of them do not need re-verifying by ear on
 * account of a control they do not own.
 *
 * THE LAW IS AUD-001's LINEAR-IN-dB OVER 36 dB. Half of the travel is -18 dB,
 * every tenth of the travel is 3.6 dB, and no part of the dial is dead -- which is
 * the shape the operator rejected a -10 dB-at-half power law for, by ear, in entry
 * 23. The percentages are therefore loudness steps and not amplitude steps: 50
 * percent is a gain of 0.126, not 0.5.
 *
 * ZERO IS SILENCE. Linear-in-dB would put it at -36 dB, which AUD-001 notes is
 * still audible on headphones; a volume control whose bottom setting can be heard
 * is a control with no off, so 0 is a hard mute and the law covers 10 through 100.
 *
 * IT STARTS AT 100 AND NOT AT MUTE, which is the opposite of the emulator's rule
 * and for the opposite reason: that rule exists so a watch that boots into a game
 * is quiet until asked. This is a player the wearer has explicitly started, and
 * 100 is what it did before the control existed, so the default preserves the
 * behaviour rather than changing it.
 */
static volatile int s_volume_pct = 100;
static volatile int32_t s_volume_gain_q16 = 65536;

void music_volume_set(int pct)
{
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;

    int32_t gain;

    if (pct <= 0)
    {
        gain = 0;
    }
    else
    {
        /* 10^(-3.6 * (1 - pct/100)) held in Q16. Computed once per change, so
         * double precision and pow() are cheap here; the bar on floating point
         * is per-SAMPLE code (EMU-001), and the loop below is integer only. */
        const double db = -36.0 * (1.0 - (double)pct / 100.0);

        gain = (int32_t)lround(65536.0 * pow(10.0, db / 20.0));
    }

    if (gain > 65536)
        gain = 65536;

    s_volume_gain_q16 = gain;
    s_volume_pct = pct;
}

int music_volume_get(void)
{
    return s_volume_pct;
}

/* The module handle's first words, copied out before the block is freed so the
 * status command can explain a failure without a diagnostic file. The console
 * works now, which is cheaper than any file. */
static volatile uint32_t s_h_magic, s_h_ready;
static volatile int32_t s_h_rate, s_h_ch, s_h_bits, s_h_last;
static volatile uint32_t s_h_consumed, s_h_calls;

/*
 * THE STATE BLOCK, WHILE A TRACK IS PLAYING.
 *
 * The handle is copied into the s_h_* fields when the task ENDS, because it is
 * freed then. That left the status command reporting magic 00000000, rate 0,
 * ch 0 for the whole duration of a track that was playing perfectly -- a status
 * line that reads like a failure. Keeping the pointer lets a running track
 * report what the decoder actually parsed; it is cleared before the block is
 * freed, so a finished track reads the copy as before.
 */
static const void *s_state_live;
static char s_msg[160];   /* long enough for the loader's mismatch explanation */

static void set_msg(const char *m) { snprintf(s_msg, sizeof(s_msg), "%s", m); }

/*
 * WHERE THE SOUND GOES, AND WHY IT IS A BOARD KEY RATHER THAN A SETTING WIDGET.
 *
 * This board has two output paths and they cannot both be live: the built-in
 * MAX98357A on I2S, and a USB-C audio DAC when the port is running as an OTG
 * host. The port's role is already a saved setting (usb.host) applied at boot,
 * so the output is one too -- `board set audio.out dac`, and a reboot is needed
 * anyway to give the port the role the DAC needs. Unset, or anything other than
 * "dac"/"1", means the speaker, which is what every existing watch does, so
 * this changes nothing until it is asked for.
 */
static bool out_is_dac(void)
{
    const char *v = tdsh_board_get("audio.out");

    return v && (strcasecmp(v, "dac") == 0 || strcmp(v, "1") == 0);
}

/*
 * Write one decoded chunk to the DAC, paced by its ring.
 *
 * uac2_write_wait() is all-or-nothing and refuses a chunk larger than the ring,
 * so the chunk is cut to ring frames. One send is the ordinary case -- the ring
 * is about 500 ms and a decode chunk is 8192 frames -- but a short count must
 * never be silent, because it reports as dropped samples with no cause.
 */
static size_t dac_write(const int16_t *stereo, int frames)
{
    const int ring = uac2_ring_frames();
    size_t done = 0;

    while (frames > 0 && ring > 0)
    {
        const int n = frames < ring ? frames : ring;
        const int got = uac2_write_wait((const uint8_t *)(stereo + done * 2), n * 4,
                                        MODFLAC_WRITE_MS);

        if (got <= 0)
            break;
        done += (size_t)got / 4;
        frames -= got / 4;
    }
    return done;
}

/*
 * THERE IS NO PER-TRACK DIAGNOSTIC FILE ANY MORE, AND ITS REMOVAL IS MEASURABLE.
 *
 * Until this cycle every track ended by writing /sd/modflac.txt: the frame and
 * call counters, the verdict, and the decoder handle's first words. It existed
 * because the display mirror could not be trusted to carry a multi-field answer
 * -- and since entry 52 the bare `music` command reports exactly those fields,
 * from the live handle, on demand. So the file is redundant.
 *
 * It is also not free. It is a card write at the end of EVERY track: a FATFS
 * open, write and close on a wearer's music player, and FATFS takes DMA-capable
 * internal buffers when a file is open. Removing it is why this cycle could
 * measure the internal low-water without that transient in the way.
 *
 * If a post-mortem of a failed track is ever needed again, `music` with no
 * argument is the instrument: it prints the same fields for the track that just
 * ended, because the handle's words are copied out before the block is freed.
 */

static void play_task(void *arg)
{
    (void)arg;

    /* Declared up here, not beside the loop: several of the early failure
     * paths jump to cleanup, and one of them is above the loop. Teardown is
     * only meaningful after a decoder could have been constructed. */
    bool teardown_ok = false;

    /* The track's output, decided once before the SD file is opened and held
     * for the whole track, so a board-key change mid-track cannot split a
     * stream across two sinks. */
    bool dac_out = false;

    /*
     * NO MAPPING HERE. This task runs on a PSRAM stack, and esp_partition_mmap()
     * disables the flash cache -- which PSRAM is reached through -- so mapping
     * from here panics with "esp_task_stack_is_sane_cache_disabled()". The boot
     * task mapped the partition and read the header already; this takes those.
     */
    /*
     * ASK, DO NOT MAP. This task runs on a PSRAM stack, so calling
     * modload_prepare() here would retry a mapping that disables the flash
     * cache -- the panic is quoted in modload.h. Only the boot task maps.
     */
    if (!modload_ready())
    {
        /* The loader knows exactly why -- an empty partition and a blob built
         * for a different mapping are different problems, so report its reason
         * rather than a generic one. */
        set_msg(modload_why());
        s_state = 3;
        goto done;
    }

    const modload_header_t *h = modload_header();

    if (!h || strcmp(h->name, "audio") != 0)
    {
        set_msg("no audio module in the partition");
        s_state = 3;
        goto done;
    }

    const mod_entry_fn fn = (mod_entry_fn)modload_entry();

    /*
     * THE OUTPUT IS CHOSEN AND THE DAC IS CLAIMED BEFORE THE FILE IS OPENED, AND
     * THAT ORDER IS THE WHOLE POINT (reference USB-005). Claiming the DAC's
     * interface allocates its pipe and transfer-descriptor lists from internal
     * DMA-capable RAM, and IDF ASSERTS rather than returning when that pool is
     * short. Opening an SD file takes DMA-capable buffers of its own, so
     * claiming after the open is the sequence that panicked in task `uac2play`
     * on 2026-11-15. uac2_open() does the claim and the transfer allocation and
     * keeps both, which is what makes opening here safe.
     */
    dac_out = out_is_dac();
    s_out_dac = dac_out;

    if (dac_out)
    {
        if (!usbhost_installed())
        {
            /* The host stack is what the DAC hangs off, and installing it now
             * would take the USB-C port away from the PC mid-session. Refuse and
             * say what to set: the role is read at boot. */
            set_msg("USB is in device mode -- board set usb.host 1, then reboot");
            s_state = 3;
            goto done;
        }
        if (!uac2_open())
        {
            set_msg(uac2_start_error());
            s_state = 3;
            goto done;
        }
    }

    FILE *f = fopen(s_path, "rb");

    if (!f)
    {
        set_msg("cannot open file");
        s_state = 3;
        goto done;
    }

    uint8_t *in = (uint8_t *)heap_caps_malloc(MODFLAC_IN_BYTES, MALLOC_CAP_SPIRAM);
    int16_t *out = (int16_t *)heap_caps_malloc(MODFLAC_OUT_FRAMES * 2 * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM);
    /* int32 samples in, as the module produces them left-justified */
    int32_t *pcm = (int32_t *)heap_caps_malloc(MODFLAC_OUT_FRAMES * 2 * sizeof(int32_t),
                                               MALLOC_CAP_SPIRAM);
    void *state = heap_caps_malloc(MODFLAC_STATE_BYTES,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    if (!in || !out || !pcm || !state)
    {
        set_msg("no memory");
        s_state = 3;
        goto cleanup;
    }

    /* Readable by the status command from here on; cleared before the free. */
    s_state_live = state;

    /*
     * HOW LONG THE TRACK IS, BEFORE A SAMPLE IS DECODED.
     *
     * The probe borrows the read buffer rather than allocating its own, and it
     * leaves the file position arbitrary -- so the rewind below is not tidiness,
     * it is what makes the first frame of audio reach the decoder at all.
     *
     * A ZERO FROM HERE IS NOT AN ERROR and is not reported as one: the bar simply
     * does not appear, which is the honest rendering of "this file did not say".
     */
    s_duration = 0;

    {
        const uint32_t secs = music_duration_seconds(f, in, MODFLAC_IN_BYTES);

        if (secs > 0 && secs < 24u * 3600u)      /* a track, not a corrupt read */
            s_duration = secs;
    }

    rewind(f);

    size_t have = 0;
    bool started = false;
    int consecutive_errors = 0;

    while (!s_stop)
    {
        if (have < MODFLAC_IN_BYTES)
        {
            const size_t n = fread(in + have, 1, MODFLAC_IN_BYTES - have, f);

            have += n;
            if (n == 0 && have == 0)
                break;
        }

        size_t consumed = 0, samples = 0;
        modcall_t call = {
            .in = in,
            .in_len = have,
            .consumed = &consumed,
            .pcm = pcm,
            .pcm_capacity = MODFLAC_OUT_FRAMES * 2,
            .pcm_samples = &samples,
            .state = state,
            .state_size = MODFLAC_STATE_BYTES,
        };

        const int32_t r = fn(&call);

        teardown_ok = true;
        s_calls++;
        s_verdict = r;

        if (consumed > 0 && consumed <= have)
        {
            memmove(in, in + consumed, have - consumed);
            have -= consumed;
        }

        if (r == MODCALL_OK)
        {
            consecutive_errors = 0;

            if (!started)
            {
                /* The module reports the rate once STREAMINFO is parsed, which
                 * is signalled by a first OK with no samples. */
                if (samples == 0)
                {
                    if (feof(f) && have == 0)
                        break;
                    continue;
                }

                /*
                 * THE RATE COMES FROM THE FILE, NOT FROM A CONSTANT. The module
                 * wrote it into its handle when it parsed STREAMINFO, which is
                 * the OK-with-no-samples call just above -- so by the time a
                 * call returns samples, the true rate is here. Opening at a
                 * hard-coded 44100 made every 48 kHz file play sharp by a
                 * semitone and a half, which sounds like a decoder bug and is
                 * not one.
                 */
                const int32_t rate = ((const int32_t *)state)[MODH_WORD_RATE];

                /* A rate outside what the I2S clock can divide sensibly means
                 * the handle was not what we think it was; the common case is a
                 * better guess than a clock that will not lock. */
                const int32_t open_rate = (rate < 8000 || rate > 96000) ? 44100 : rate;

                if (open_rate != rate)
                    set_msg("odd stream rate, assuming 44100");

                /*
                 * THE DAC HAS A CEILING THE AMPLIFIER DOES NOT. Its transfer
                 * buffer is sized for 48 kHz, so rate_ok() refuses anything
                 * above it -- and a refused start would show only as a dead
                 * stream after the interface had already been claimed. Name the
                 * rate and the limit instead: an 88.2 or 96 kHz FLAC is a real
                 * file a wearer may own.
                 */
                if (dac_out && (uint32_t)open_rate > uac2_max_rate())
                {
                    set_msg("track is above the DAC's 48000 Hz limit");
                    s_state = 3;
                    break;
                }

                if (dac_out ? !uac2_start_rate((uint32_t)open_rate)
                            : !sound_stream_open(open_rate))
                {
                    /* The specific call and its error, not a generic message:
                     * sound_stream_error() for I2S, uac2_start_error() for the
                     * DAC. */
                    set_msg(dac_out ? uac2_start_error() : sound_stream_error());
                    s_state = 3;
                    break;
                }
                started = true;
            }

            if (samples > 0)
            {
                /*
                 * THE PAUSE HOLDS HERE, BETWEEN DECODE AND WRITE, AND THE WAIT
                 * IS BOUNDED SO THE TASK STAYS RESPONSIVE. Nothing is written
                 * while paused, so the ring drains and the speaker falls
                 * silent; on resume the same `samples` are written and no audio
                 * is lost. The 10 ms wait is a delay, not a poll loop with a
                 * spin: this task runs on the same core the decoder does and
                 * has nothing to do until it is resumed.
                 */
                while (s_pause && !s_stop)
                    vTaskDelay(pdMS_TO_TICKS(10));

                if (s_stop)
                    break;

                const size_t frames = samples / 2;
                const int32_t gain = s_volume_gain_q16;

                /*
                 * THE GAIN IS APPLIED HERE BECAUSE THIS IS THE ONLY PLACE EVERY
                 * SAMPLE PASSES, exactly once, already being copied.
                 *
                 * The two fast paths exist so the ordinary cases cost what they
                 * did: at 100 percent the loop is the copy it always was, and at 0
                 * the samples are zeroed without a multiply. Only the attenuated
                 * middle pays for anything, and it pays one integer multiply per
                 * sample -- no floating point, no new buffer, nothing allocated.
                 *
                 * RANGE: gain is at most 65536 and a sample at most 32767 or
                 * -32768, so the product spans exactly int32_t. That is why this
                 * branch is only reached below full scale, where the largest
                 * product is 32767 * 65535 and still fits.
                 */
                if (gain >= 65536)
                {
                    for (size_t i = 0; i < samples; i++)
                        out[i] = (int16_t)(pcm[i] >> 16);
                }
                else if (gain <= 0)
                {
                    for (size_t i = 0; i < samples; i++)
                        out[i] = 0;
                }
                else
                {
                    for (size_t i = 0; i < samples; i++)
                        out[i] = (int16_t)(((int32_t)(int16_t)(pcm[i] >> 16) * gain) >> 16);
                }

                const size_t got = dac_out ? dac_write(out, (int)frames)
                                           : sound_stream_write_stereo_wait(
                                                 out, (int)frames, MODFLAC_WRITE_MS);

                s_frames += (uint32_t)got;
                if (got < frames)
                    s_short++;
            }
        }
        else if (r == MODCALL_NEED_INPUT)
        {
            if (consumed == 0 && have == MODFLAC_IN_BYTES)
            {
                have = 0;
                if (++consecutive_errors > 8)
                {
                    set_msg("decoder stuck");
                    break;
                }
            }
            if (feof(f) && have == 0)
                break;
        }
        else if (r == MODCALL_END)
        {
            set_msg("end of track");
            break;
        }
        else
        {
            s_errors++;
            if (++consecutive_errors > 8)
            {
                set_msg("decode error");
                break;
            }
            have = 0;
        }
    }

    if (s_state == 1)
        s_state = s_stop ? 0 : 2;
    if (started)
    {
        if (dac_out)
            uac2_stop();
        else
            sound_stream_close();
    }
    /* Copy the handle out before it is freed: the status command reports these,
     * and they are what explain a decode that returned an error. */
    {
        const uint32_t *w = (const uint32_t *)state;

        s_h_magic = w[MODH_WORD_MAGIC];
        s_h_ready = w[MODH_WORD_READY];
        s_h_rate = (int32_t)w[MODH_WORD_RATE];
        s_h_ch = (int32_t)w[MODH_WORD_CH];
        s_h_bits = (int32_t)w[MODH_WORD_BITS];
        s_h_last = (int32_t)w[MODH_WORD_LAST];
        s_h_consumed = w[MODH_WORD_CONSUMED];
        s_h_calls = w[MODH_WORD_CALLS];
    }

cleanup:
    s_state_live = NULL;

    /*
     * TELL THE MODULE TO DESTROY THE DECODER. Its working buffer lives until
     * ~FLACDecoder() and is allocated through the host table, so freeing only
     * the state BLOCK here leaks it -- measured at 41 KB of PSRAM per track,
     * which is what made the player fail after a few tracks. The entry point
     * with no input is the teardown (MODLOAD_ABI_VERSION 3).
     */
    if (state && teardown_ok)
    {
        modcall_t bye = {.in = NULL, .in_len = 0, .state = state,
                         .state_size = MODFLAC_STATE_BYTES};

        (void)fn(&bye);
    }

    if (in) heap_caps_free(in);
    if (out) heap_caps_free(out);
    if (pcm) heap_caps_free(pcm);
    if (state) heap_caps_free(state);
    fclose(f);

done:
    s_task = NULL;
    /*
     * vTaskDeleteWithCaps, NOT vTaskDelete. The contract in idf_additions.h is
     * explicit: a task created with xTaskCreateWithCaps() "must only be deleted
     * using vTaskDeleteWithCaps()". Plain vTaskDelete puts the task on the
     * termination list and the idle task frees the TCB it knows about -- but not
     * the PSRAM stack this API allocated, and not the caps-aware TCB.
     *
     * Measured cost of getting this wrong: 8,196 bytes of PSRAM and 356 bytes
     * of internal RAM leaked PER TRACK, which is what stopped playback after
     * four or five songs with the misleading message "no amplifier". The leak
     * was invisible until the module's allocations were counted separately and
     * came back clean -- the remaining 8,196/356 was exactly this.
     */
    vTaskDeleteWithCaps(NULL);
}

static void task_entry(void *arg) { play_task(arg); }

/*
 * ONE TRACK AT A TIME, AND STOP MEANS STOP.
 *
 * Starting while a track is playing is refused rather than queued: the caller
 * is either a person pressing Play on a row or the shell, and in both cases the
 * honest answer to "play that now" is to stop this one first. The UI does
 * exactly that, so the refusal is a guard against a double press rather than a
 * policy the caller has to work around.
 */
static bool start(const char *path, int index)
{
    if (s_task || strlen(path) >= sizeof(s_path))
        return false;

    snprintf(s_path, sizeof(s_path), "%s", path);
    s_index = index;
    s_stop = false;
    s_pause = false;
    s_state = 1;
    s_frames = 0;
    s_calls = 0;
    s_verdict = 0;
    s_errors = 0;
    s_short = 0;
    set_msg("");

    if (xTaskCreateWithCaps(task_entry, "musicplay", MODFLAC_STACK, NULL, MODFLAC_PRIO, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    {
        s_task = NULL;
        s_state = 0;
        return false;
    }
    return true;
}

static int cmd_modflac(tdsh_session_t *session, int argc, char **argv)
{
    (void)session;

    if (argc >= 2 && strcmp(argv[1], "stop") == 0)
    {
        s_stop = true;
        printf("music: stopping\n");
        return 0;
    }

    if (argc < 2)
    {
        printf("music <file.flac> | music stop   [audio.out = %s]\n",
               out_is_dac() ? "dac" : "speaker");
        if (s_task || s_state >= 2)
        {
            printf("state %s, %lu frames, %lu errors, %lu short writes, out %s"
                   "%s%s\n",
                   s_state == 1 ? "playing" : (s_state == 2 ? "done" : "error"),
                   (unsigned long)s_frames, (unsigned long)s_errors,
                   (unsigned long)s_short, s_out_dac ? "dac" : "speaker",
                   s_msg[0] ? ": " : "", s_msg);
            /*
             * The module handle, which is what says WHY a decode failed -- and
             * what it actually parsed when one is working. While a track runs it
             * is read from the block itself; the s_h_* copy is only filled in
             * when the task ends and the block is freed.
             */
            uint32_t w_magic = s_h_magic, w_ready = s_h_ready, w_calls = s_h_calls;
            int32_t w_rate = s_h_rate, w_ch = s_h_ch, w_bits = s_h_bits;
            int32_t w_last = s_h_last;
            uint32_t w_consumed = s_h_consumed;
            const void *live = s_state_live;

            if (live)
            {
                const uint32_t *w = (const uint32_t *)live;

                w_magic = w[MODH_WORD_MAGIC];
                w_ready = w[MODH_WORD_READY];
                w_rate = (int32_t)w[MODH_WORD_RATE];
                w_ch = (int32_t)w[MODH_WORD_CH];
                w_bits = (int32_t)w[MODH_WORD_BITS];
                w_last = (int32_t)w[MODH_WORD_LAST];
                w_consumed = w[MODH_WORD_CONSUMED];
                w_calls = w[MODH_WORD_CALLS];
            }

            printf("handle: magic %08lx ready %lu rate %ld ch %ld bits %ld\n",
                   (unsigned long)w_magic, (unsigned long)w_ready, (long)w_rate,
                   (long)w_ch, (long)w_bits);
            printf("        last %ld consumed %lu in-calls %lu, %lu decode calls\n",
                   (long)w_last, (unsigned long)w_consumed, (unsigned long)w_calls,
                   (unsigned long)s_calls);
        }
        return 0;
    }

    if (!start(argv[1], -1))
    {
        printf("music: cannot start\n");
        return 1;
    }
    printf("music: playing %s\n", argv[1]);
    return 0;
}

/*
 * TWO NAMES, ONE PLAYER. `music` is the user-facing command and `modflac` is
 * kept as its alias because every log entry, script and habit in this project
 * refers to it, and because when something goes wrong it is useful to have a
 * name that says "this is the path that goes through the partition". Before
 * this they were two separate implementations of the same loop -- music.c with
 * the decoder linked in, modflac.c with it in flash -- which is why the app
 * carried both copies.
 */
static const tdsh_command_t s_modflac_cmd = {
    "music",
    "music <file.flac> | music stop   (output: board set audio.out speaker|dac)",
    "Play a FLAC through the decoder in the modules partition",
    cmd_modflac,
    TDSH_CMD_INTERACTIVE,
};

static const tdsh_command_t s_modflac_alias_cmd = {
    "modflac",
    "modflac <file.flac> | modflac stop",
    "Alias of `music`, naming the modules partition it decodes from",
    cmd_modflac,
    TDSH_CMD_INTERACTIVE,
};

/* Stops the task if one is running, then rewrites s_path. Used by both the
 * playlist and a bare path so there is one place that decides what plays. */
static bool play(const char *path, int index)
{
    if (s_task)
    {
        s_stop = true;
        /* The task clears s_task itself; wait briefly so the next open does not
         * race the amplifier close. Two frames of audio is enough. */
        for (int i = 0; i < 200 && s_task; i++)
            vTaskDelay(pdMS_TO_TICKS(10));
    }
    return start(path, index);
}

/* -------------------------------------------------------------- browser */

/*
 * THE LISTING LIVES IN PSRAM, AND IT HAS TO.
 *
 * 512 rows of 161 bytes is 82 KB, which as a static array would be internal
 * DRAM -- the pool this board is short of, and the same mistake that once
 * pushed `ssh start` under its floor when the Tamagotchi's dirty-row tables
 * were .bss (EMU-018). A static array here would also be paid whether or not
 * anyone opens the Music window, so the pool is heap-allocated on the first
 * listing.
 *
 * ONE LEVEL AT A TIME is what keeps the pool from being the library's size: the
 * walk is the window's, so only the folder that is on the glass is read. The
 * tree on this card is 3774 audio files across 187 folders and five levels.
 */
typedef struct
{
    char name[MUSIC_NAME_MAX];
    uint8_t is_dir;
} music_entry_t;

static music_entry_t *s_ent;
static int s_count;
static int s_other;          /* regular files skipped: not a format this build plays */
static bool s_truncated;
static char s_dir[MUSIC_PATH_MAX];

/*
 * What this player can decode, case-insensitively -- the card has been written
 * from a PC and from this watch, so a .FLAC or .MP3 the decoder would play must
 * be listed.
 *
 * THIS IS THE ONE PLACE A FORMAT IS ADMITTED, and it is the list of what the
 * module in the `modules` partition can decode: FLAC through micro-flac, MP3
 * through minimp3, WAV through the module's own RIFF parser, and Ogg Vorbis
 * through the vendored stb_vorbis. A format added
 * to the module is added here and nowhere else -- the browser, the player and
 * the shell all go through this test.
 *
 * THE TWO LISTS MUST AGREE. This function decides what is OFFERED and the
 * module's sniffer decides what is DECODED; a file admitted here that the
 * sniffer does not recognise plays as "decode error", and a file the sniffer
 * would accept but this refuses is invisible. They are kept in step by hand
 * because they run on opposite sides of a partition boundary.
 */
static bool name_is_audio(const char *name)
{
    const size_t n = strlen(name);

    if (n > 5 && strcasecmp(name + n - 5, ".flac") == 0)
        return true;
    if (n > 4 && strcasecmp(name + n - 4, ".mp3") == 0)
        return true;
    if (n > 4 && strcasecmp(name + n - 4, ".wav") == 0)
        return true;
    if (n > 4 && strcasecmp(name + n - 4, ".ogg") == 0)
        return true;
    /* .oga is the same container with the audio-only extension, which some
     * tools write; the sniffer cannot tell them apart and does not need to. */
    if (n > 4 && strcasecmp(name + n - 4, ".oga") == 0)
        return true;
    return false;
}

/*
 * HOW A ROW IS CLASSIFIED, AND WHY IT IS NOT stat().
 *
 * The obvious way to ask "is this a folder" is stat() on the composed path.
 * That is what sdpaths.c does for one path, and it is fine there. Here it would
 * be paid once per entry, and FatFS's f_stat() scans a directory from its first
 * sector every call -- so classifying n entries costs O(n squared) directory
 * reads. The largest folder on the library this was written for holds 349 files
 * (Eragon 2), which is about 61,000 entry comparisons on an SD card, for a
 * question the directory listing already answered.
 *
 * ESP-IDF's FATFS VFS sets d_type on every entry it returns
 * (components/fatfs/vfs/vfs_fat.c, vfs_fat_readdir_r: AM_DIR -> DT_DIR,
 * otherwise DT_REG), so the classification is free with the readdir that
 * produced the name. DT_UNKNOWN is what a backend that does not fill it reports,
 * and only then is stat() used -- so this is correct on any VFS and cheap on the
 * one this board has.
 */
static char s_probe[MUSIC_PATH_MAX];

static bool entry_is_folder(const char *dir, const char *name, uint8_t dtype)
{
    if (dtype == DT_DIR)
        return true;
    if (dtype != DT_UNKNOWN)
        return false;

    /* The fallback. The buffer is static rather than on the stack because this
     * runs on the desktop's UI task, whose 6,144-byte stack carries a measured
     * 2,704 bytes of margin (core-log entry 41); and every caller of
     * music_dir_list() is the Music window on one task, so there is no second
     * writer to race. */
    struct stat st;

    const size_t dl = strlen(dir);
    const size_t nl = strlen(name);

    if (dl + 1 + nl >= sizeof(s_probe))
        return false;

    memcpy(s_probe, dir, dl);
    s_probe[dl] = '/';
    memcpy(s_probe + dl + 1, name, nl + 1);

    if (stat(s_probe, &st) != 0)
        return false;
    return S_ISDIR(st.st_mode);
}

/* Folders first, then names in NATURAL order -- see music_name_cmp(): a plain
 * byte comparison puts "Disc 10" before "Disc 2", which on this card's ten-disc
 * set is the difference between a shelf and a shuffled pile. A directory holding
 * "CD1", "CD2" and thirty tracks then reads as two folders and the album, which
 * is how a person looks at it. */
static int by_row(const void *a, const void *b)
{
    const music_entry_t *x = a;
    const music_entry_t *y = b;

    if (x->is_dir != y->is_dir)
        return x->is_dir ? -1 : 1;
    return music_name_cmp(x->name, y->name);
}

int music_dir_list(const char *dir)
{
    if (!dir || !dir[0])
        return -1;

    /* A directory deeper than this app can name is not descended into: every
     * path has to fit MUSIC_PATH_MAX, and refusing here is what makes that true
     * rather than hoped for. */
    if (strlen(dir) >= MUSIC_DIR_MAX)
    {
        ESP_LOGW(TAG, "refusing %s: deeper than %d characters", dir, MUSIC_DIR_MAX - 1);
        return -1;
    }

    if (!s_ent)
    {
        s_ent = heap_caps_malloc((size_t)MUSIC_ENTRY_MAX * sizeof(*s_ent),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ent)
            return -1;
    }

    s_count = 0;
    s_other = 0;
    s_truncated = false;
    snprintf(s_dir, sizeof(s_dir), "%s", dir);

    DIR *d = opendir(dir);

    /* -1, not 0: the window tries several roots in order and needs to tell "not
     * here" from "here and empty". */
    if (!d)
        return -1;

    struct dirent *e;

    while ((e = readdir(d)) != NULL)
    {
        /* ".", ".." and the card's own dotfiles. */
        if (e->d_name[0] == '.')
            continue;

        /* Decided before the name is copied, because it decides whether the row
         * is shown at all. The type comes with the listing; see entry_is_folder. */
        const bool folder = entry_is_folder(dir, e->d_name, e->d_type);

        if (!folder && !name_is_audio(e->d_name))
        {
            /* Counted rather than silently dropped, so the window can explain an
             * apparently empty folder (see music_dir_other_count). */
            s_other++;
            continue;
        }

        /* A name that does not fit is SKIPPED, not truncated: a truncated name
         * builds a path that opens nothing, which reads as a broken track. */
        if (strlen(e->d_name) >= MUSIC_NAME_MAX)
        {
            ESP_LOGW(TAG, "skip %s/%s: name does not fit", dir, e->d_name);
            continue;
        }

        if (s_count >= MUSIC_ENTRY_MAX)
        {
            s_truncated = true;
            break;
        }

        snprintf(s_ent[s_count].name, MUSIC_NAME_MAX, "%s", e->d_name);
        s_ent[s_count].is_dir = folder ? 1 : 0;
        s_count++;
    }
    closedir(d);

    if (s_count > 1)
        qsort(s_ent, (size_t)s_count, sizeof(s_ent[0]), by_row);

    return s_count;
}

int music_dir_count(void)
{
    return s_count;
}

bool music_dir_is_folder(int index)
{
    if (!s_ent || index < 0 || index >= s_count)
        return false;
    return s_ent[index].is_dir != 0;
}

const char *music_dir_name(int index)
{
    if (!s_ent || index < 0 || index >= s_count)
        return "";
    return s_ent[index].name;
}

const char *music_dir_current(void)
{
    return s_dir;
}

bool music_dir_truncated(void)
{
    return s_truncated;
}

int music_dir_other_count(void)
{
    return s_other;
}

const char *music_dir_path(int index)
{
    static char path[MUSIC_PATH_MAX];

    if (!s_dir[0] || index < 0 || index >= s_count)
        return NULL;

    /* COMPOSED WITH LENGTHS, not with "%s/%s", so the guarantee music_dir_list()
     * makes about the two sizes is the one the compiler can see too. Both are
     * checked rather than trusted: a returned NULL is a row the window cannot
     * play, which is honest, and a silently shortened path would be a track that
     * fails to open for no visible reason. */
    const size_t dl = strlen(s_dir);
    const size_t nl = strlen(s_ent[index].name);

    if (dl + 1 + nl >= sizeof(path))
        return NULL;

    memcpy(path, s_dir, dl);
    path[dl] = '/';
    memcpy(path + dl + 1, s_ent[index].name, nl + 1);
    return path;
}

/* --------------------------------------------------------------- player */

bool music_play_index(int index)
{
    /* A folder is not a track: the window descends into it instead. Refusing
     * here as well keeps the shell and the self-test from handing the decoder a
     * directory, which would fail as "cannot open file" and read as a fault. */
    if (music_dir_is_folder(index))
        return false;

    const char *path = music_dir_path(index);

    if (!path)
        return false;
    return play(path, index);
}

const char *music_playing_path(void)
{
    /* s_path is what start() wrote, and it is NOT cleared when a track ends: the
     * last track started is the useful answer for a window that keeps naming it
     * after it finishes. */
    return s_path;
}

bool music_play_path(const char *path)
{
    if (!path || !path[0])
        return false;
    return play(path, -1);
}

void music_stop(void)
{
    s_stop = true;
}

/*
 * PAUSE AND RESUME, WHICH ARE THE SAME CALL.
 *
 * Only meaningful while a task is running: asking to pause an idle player is
 * not an error, it is a request with nothing to hold, so it is ignored rather
 * than remembered. A flag set while idle would otherwise pause the NEXT track
 * the wearer started, which is the sort of latched state a person reads as the
 * player being broken.
 */
void music_set_paused(bool paused)
{
    if (s_task)
        s_pause = paused;
}

bool music_paused(void)
{
    return s_task && s_pause;
}

void music_status_get(music_status_t *out)
{
    if (!out)
        return;

    out->running = s_task != NULL;
    out->state = s_state;
    out->index = s_index;
    out->frames = s_frames;
    out->duration = s_duration;

    /*
     * THE RATE HAS TO COME FROM THE LIVE HANDLE WHILE A TRACK PLAYS.
     *
     * s_h_rate is only copied out of the caller-owned state block when the task
     * ENDS, because that is when the block is freed. Reading it here during
     * playback gave 0 -- which made the elapsed time 0 as well, so the UI's
     * clock sat at 00:00 for a whole track. The self-test caught it: frames
     * 253440 with rate 0 is impossible, and only one of those figures was wrong.
     */
    out->rate = (uint32_t)s_h_rate;

    if (s_state_live)
    {
        const uint32_t *w = (const uint32_t *)s_state_live;

        /* The handle's magic says which decoder built it, and ALL FOUR are
         * trusted for the rate: 0x464C4143 "FLAC" (micro-flac), 0x4D503320
         * "MP3 " (minimp3), 0x57415620 "WAV " (the RIFF parser) and 0x564F5242
         * "VORB" (stb_vorbis). A block that is being constructed has none of
         * them yet, and its other words are garbage. */
        if (w[MODH_WORD_MAGIC] == 0x464C4143U || w[MODH_WORD_MAGIC] == 0x4D503320U ||
            w[MODH_WORD_MAGIC] == 0x57415620U || w[MODH_WORD_MAGIC] == 0x564F5242U)
            out->rate = (uint32_t)w[MODH_WORD_RATE];
    }
    /* Frames over rate is the elapsed time. The total comes from the file's own
     * header (s_duration), because the decoder does not report one; when it is 0
     * the UI shows no bar rather than a bar that cannot be right. */
    out->seconds = out->rate ? out->frames / out->rate : 0;
    /* Paused is reported separately from the state, because the task is still
     * playing a stream -- see s_pause. A window that wants to know whether
     * sound is coming out has to ask both. */
    out->paused = s_task && s_pause;
    out->errors = s_errors;
    out->short_writes = s_short;
    out->message = s_msg;
}

bool music_player_register_commands(void)
{
    return tdsh_register_command(&s_modflac_cmd) == 0 &&
           tdsh_register_command(&s_modflac_alias_cmd) == 0;
}
