/*
 * music_player.h - the FLAC player, and the track list the UI walks.
 *
 * THE DECODER IS NOT IN THE APP IMAGE. It runs out of the `modules` partition,
 * mapped as instructions, so a codec costs the app nothing -- see
 * music_player.c for why that matters and what it took.
 *
 * TWO FRONTS, ONE PLAYER. The shell commands `music` and `modflac` play a path
 * directly, and music_ui.c drives the same task through a playlist. They share
 * every buffer, the decoder and the I2S stream, because two players would mean
 * two amplifier opens and a race over which one owns the speaker.
 *
 * THE SCAN IS THE UI'S JOB TO TRIGGER, not the player's to do at boot: a card
 * that is absent, slow or has 3000 files in it should cost nothing until
 * somebody opens the Music window.
 */
#ifndef TWATCH_MUSIC_PLAYER_H
#define TWATCH_MUSIC_PLAYER_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* One row of a directory listing: a folder, or a FLAC.
 *
 * THE SIZES ARE MEASURED FROM THE LIBRARY ON THE CARD, not guessed. The longest
 * single filename there is 95 characters (Gorillaz, Plastic Beach) and a FAT
 * long name may reach 255, so 160 is generous without being silly. A name that
 * still does not fit is SKIPPED rather than truncated, because a truncated name
 * builds a path that opens nothing and reads as a broken file -- the rule
 * gbpick.c already applies to cartridges.
 *
 * A PATH IS LONGER THAN A NAME, and the two limits have to be consistent or a
 * composed path silently truncates -- which builds a path that opens nothing and
 * reads as a broken track. The worst case on this card is /sd/ROCKBOX/Audio plus
 * six levels of folders plus a 95-character name, measured at 160 characters.
 *
 * SO THE ARITHMETIC IS EXPLICIT: a directory this app will descend into is at
 * most MUSIC_DIR_MAX-1 characters and a name at most MUSIC_NAME_MAX-1, so the
 * path buffer is their sum plus the slash and the terminator, and every path
 * this app builds fits by construction. music_dir_list() refuses a deeper
 * directory rather than composing one that cannot be opened. */
#define MUSIC_NAME_MAX   160
#define MUSIC_DIR_MAX    224
#define MUSIC_PATH_MAX   (MUSIC_DIR_MAX + MUSIC_NAME_MAX + 1)

/* The largest single folder in either library tree holds 349 files (Eragon 2),
 * which the old 256-entry flat playlist could not have shown. */
#define MUSIC_ENTRY_MAX  512

/* Player state, as the UI reads it. A snapshot: everything is a copy, so a
 * caller can print or draw without holding anything. */
typedef struct
{
    bool running;         /* the playback task exists */
    bool paused;          /* running but not feeding the amplifier */
    int state;            /* 0 idle, 1 playing, 2 finished, 3 error */
    int index;            /* playlist entry, -1 for a path played directly */
    uint32_t frames;      /* stereo frames written to the amplifier */
    uint32_t rate;        /* Hz, as the file's STREAMINFO said; 0 before then */
    uint32_t seconds;     /* frames / rate, 0 when the rate is not known yet */
    uint32_t duration;    /* total seconds from the file's header, 0 when unknown */
    uint32_t errors;      /* decode errors */
    uint32_t short_writes;/* amplifier writes that took fewer frames than given */
    const char *message;  /* why it stopped, or "" -- a static string */
} music_status_t;

/* -------------------------------------------------------------- browser */

/*
 * Read `dir` and replace the listing with its FOLDERS and its FLAC files, in
 * one pass. Returns the row count (0 for an empty directory -- an empty folder
 * is not an error), or -1 when the directory cannot be opened or the pool
 * cannot be allocated, which is what lets the window tell "not the library"
 * from "a folder with nothing in it" while it looks for a root.
 *
 * ONE LEVEL AT A TIME. The walk is the window's: it descends by calling this
 * again with a child path, exactly as gbpick.c walks the cartridge tree, so the
 * cost of a 3774-file library is never paid at once -- only the folder that is
 * on the glass is read.
 *
 * IT DOES NOT STOP PLAYBACK. Browsing while a track plays is a normal thing to
 * want, and the highlight does not depend on the row index (see
 * music_playing_path()), so the listing may change underneath a playing track.
 */
int music_dir_list(const char *dir);

int music_dir_count(void);

/* Folder or file, and the raw name as the card spells it (extension included).
 * Both are NULL / "" when the index is out of range. */
bool music_dir_is_folder(int index);
const char *music_dir_name(int index);

/* The full path: the listed directory, a slash, and the name. NULL when the
 * index is out of range. */
const char *music_dir_path(int index);

/* The directory the last listing read, or "" if none. */
const char *music_dir_current(void);

/* --------------------------------------------------------------- row order */

/*
 * HOW ROWS SORT, and why it is not strcasecmp.
 *
 * A real library names its discs and tracks with numbers, and a plain byte
 * comparison orders them wrongly the moment a set reaches ten: "Disc 10" sorts
 * before "Disc 2", and so does "10 - Track" before "2 - Track" on a card whose
 * ripper did not zero-pad. On the 100 Classical Masterpieces set this was
 * written for, that is the difference between a shelf and a shuffled pile.
 *
 * So digits are compared as NUMBERS: each run of digits, from either side,
 * compares by value first -- leading zeros ignored -- and only then does the
 * comparison fall through to the characters around them. Case is ignored, as
 * FAT is, so "the wall" and "The Wall" sort together.
 *
 * INLINE IN THE HEADER for the same reason music_path_line() is: the caller is
 * music_player.c, which cannot be linked into a host test, and an ordering bug
 * here is invisible on the glass until someone scrolls a hundred rows.
 */
static inline int music_name_cmp(const char *a, const char *b)
{
    /* Byte-wise, but letters by lower-case ASCII value and digit runs by value.
     * A non-ASCII byte is compared as-is (both sides go through the same fold,
     * so UTF-8 stays self-consistent). */
    unsigned char ca, cb;

    while (*a && *b)
    {
        const bool da = (*a >= '0' && *a <= '9');
        const bool db = (*b >= '0' && *b <= '9');

        if (da && db)
        {
            /* Skip leading zeros on both sides. */
            while (*a == '0' && a[1] >= '0' && a[1] <= '9')
                a++;
            while (*b == '0' && b[1] >= '0' && b[1] <= '9')
                b++;

            /* Longer run is a bigger number. */
            const char *ea = a;
            const char *eb = b;

            while (*ea >= '0' && *ea <= '9')
                ea++;
            while (*eb >= '0' && *eb <= '9')
                eb++;

            const size_t la = (size_t)(ea - a);
            const size_t lb = (size_t)(eb - b);

            if (la != lb)
                return la < lb ? -1 : 1;
            if (la)
            {
                const int c = memcmp(a, b, la);

                if (c)
                    return c < 0 ? -1 : 1;
            }
            a = ea;
            b = eb;
            continue;
        }

        ca = (unsigned char)*a;
        cb = (unsigned char)*b;

        if (ca >= 'A' && ca <= 'Z')
            ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (unsigned char)(cb - 'A' + 'a');

        if (ca != cb)
            return ca < cb ? -1 : 1;
        a++;
        b++;
    }

    if (*a)
        return 1;
    if (*b)
        return -1;
    return 0;
}

/* ------------------------------------------------------------- the path line */

/*
 * HOW A DIRECTORY IS NAMED ON A 38-CELL LINE, and why it is a rule rather than a
 * snprintf.
 *
 * A real path in the library this was written for runs to 130 characters and the
 * Music window is 38 cells. Handing the widget the whole string does not
 * degrade gracefully: a label's text is capped at TD_TEXT_MAX and then clipped
 * to the window width from the RIGHT, so the component that gets dropped is
 * exactly the one the wearer needs -- the folder they are standing in.
 *
 * So the line is formed for the glass, by four rules in order:
 *   1. A path that fits is shown whole.
 *   2. Otherwise "../" and the LAST TWO components ("../Pink Floyd/1979 - The
 *      Wall"), which says where you are in about 30 cells.
 *   3. Otherwise "../" and the last component, so a name is only cut where the
 *      line truly cannot hold it.
 *   4. Otherwise "../" and the final characters of the whole path.
 *
 * IT IS INLINE IN THE HEADER, NOT IN music_ui.c, for the reason maps.h keeps its
 * CRC here: music_ui.c pulls the window manager, so nothing in it can be linked
 * into a host test, and these are exactly the edges (root, deep path, a single
 * long name, a narrow window) that go wrong quietly and then look like a
 * browsing bug.
 */
static inline void music_path_line(char *out, size_t cap, const char *src)
{
    if (!out || cap == 0)
        return;

    /* Below eight there is no room for "../x" worth writing. */
    if (cap < 8)
    {
        out[0] = '\0';
        return;
    }

    if (!src || !src[0])
    {
        snprintf(out, cap, "(no card)");
        return;
    }

    size_t n = strlen(src);

    while (n > 1 && src[n - 1] == '/')
        n--;

    /* Rule 1: it fits. */
    if (n <= cap - 1)
    {
        snprintf(out, cap, "%.*s", (int)n, src);
        return;
    }

    /* Start of the last component, then of the one before it. */
    size_t last = n;

    while (last > 0 && src[last - 1] != '/')
        last--;

    size_t start = last;

    if (start > 0)
    {
        start--;                                  /* step onto the separator */
        while (start > 0 && src[start - 1] != '/')
            start--;
    }

    /* Rule 2: "../" and the last two components. */
    const size_t two = n - start;

    if (two + 3 <= cap - 1)
    {
        snprintf(out, cap, "../%.*s", (int)two, src + start);
        return;
    }

    /* Rule 3: "../" and the last component alone. */
    const size_t one = n - last;

    if (one + 3 <= cap - 1)
    {
        snprintf(out, cap, "../%.*s", (int)one, src + last);
        return;
    }

    /* Rule 4: the very end of the path. A single name too long for the line is
     * shown by its tail rather than its head, because a name's distinguishing
     * part is at the end far more often than at the start. */
    snprintf(out, cap, "../%s", src + (n - (cap - 4)));
}

/* True when the directory held more rows than MUSIC_ENTRY_MAX could hold, so a
 * window can say the list is a prefix rather than pretend it is complete. */
bool music_dir_truncated(void);

/*
 * Regular files the listing SKIPPED because this build cannot play them.
 *
 * A library folder of MP3s therefore lists as empty, which is honest but reads
 * as a fault: the wearer sees rows on the card, an empty window, and nothing
 * saying why. This count is what lets the window say "no FLAC in this folder"
 * instead of leaving them to conclude the card is broken. It is a count of
 * FILES only -- folders are always listed, whatever they contain.
 */
int music_dir_other_count(void);

/* --------------------------------------------------------------- player */

/* Play listing entry `index`. False when the row is a folder, the index is out
 * of range, or the task could not be created. Replaces a track already
 * playing. */
bool music_play_index(int index);

/* The full path of the track playing, or of the last one started, and "" when
 * nothing has been played. THE WINDOW COMPARES PATHS, NOT ROW NUMBERS: a listing
 * changes as the wearer browses, so an index would highlight whatever row
 * happens to sit at that position in another folder. */
const char *music_playing_path(void);

/* Play an arbitrary path, as the shell command does. */
bool music_play_path(const char *path);

/* Stop. Returns at once; the task closes the stream and frees its buffers. */
void music_stop(void);

/*
 * Hold the stream where it is, or let it carry on.
 *
 * The stream stays open and the decoder keeps its position, so the speaker
 * falls silent because the amplifier's ring drains rather than because the amp
 * is switched off. Ignored when nothing is playing -- a pause requested while
 * idle must not latch onto the next track started.
 */
void music_set_paused(bool paused);
bool music_paused(void);

void music_status_get(music_status_t *out);

/*
 * The player's output level, 0 to 100 percent, clamped.
 *
 * The percentages are LOUDNESS steps, not amplitude: a linear-in-dB law over 36
 * dB (AUD-001), so 50 percent is a gain of about 1/8, not 1/2. 0 is a hard mute.
 *
 * It starts at 100, which is what the player did before this control existed, so
 * a track is heard at full scale unless someone asks otherwise. It belongs to the
 * player and not to sound.c's emulator control: that one resets to Mute whenever a
 * stream opens, which is the right rule for a game and the wrong one for music.
 *
 * The UI drives this through td_slider(); nothing else needs to interpolate it.
 */
#define MUSIC_VOLUME_DEFAULT 100

void music_volume_set(int pct);
int music_volume_get(void);

/* ------------------------------------------------------------- commands */

bool music_player_register_commands(void);

#endif
