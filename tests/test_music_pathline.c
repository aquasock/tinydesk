/*
 * test_music_pathline.c - how a directory is named on the Music window's 38-cell
 * path line.
 *
 * WHY THIS IS WORTH A FILE. music_path_line() decides what the wearer reads to
 * know where they are in the library. Its edges are all quiet failures: a path
 * that fits being shortened anyway, a shortened line that drops the component
 * the person needs, or a name cut mid-word when the whole name would have fit.
 * None of those looks like a bug in the shaping rule -- they look like the
 * browser being in the wrong folder.
 *
 * The strings below are REAL PATHS from the library this was written for, not
 * invented shapes: /sd/ROCKBOX/Audio is the root the app looks for first, the
 * Infected Mushroom and Gorillaz paths are the deepest and the longest on that
 * card, and the Hungarian album is the one non-ASCII folder in the tree.
 */
#include "td_test.h"

#include "music_player.h"

/* The Music window's width, the size the real caller passes (WIN_W). */
#define LINE (38)

static void expect(const char *path, const char *want)
{
    char out[512];

    memset(out, 'X', sizeof(out));
    music_path_line(out, LINE + 1, path);

    if (strcmp(out, want) != 0)
        printf("  path [%s]\n   got [%s]\n  want [%s]\n", path ? path : "(null)", out, want);
    CHECK(strcmp(out, want) == 0);
    CHECK(strlen(out) <= LINE);
}

/* The buffer is always a C string and never past its cap. */
static void expect_within(const char *path, size_t cap)
{
    char out[512];

    memset(out, 'X', sizeof(out));
    music_path_line(out, cap, path);
    CHECK(strlen(out) + 1 <= cap);
    CHECK(memchr(out, 'X', sizeof(out)) != NULL);   /* never ran past what it wrote */
}

int main(void)
{
    /* Rule 1: a path that fits is shown whole, trailing slashes and all of the
     * useful part included. */
    expect("/sd/ROCKBOX/Audio", "/sd/ROCKBOX/Audio");
    expect("/sd/ROCKBOX/Audio/Artists", "/sd/ROCKBOX/Audio/Artists");
    expect("/sd/ROCKBOX/Audio/Artists/Pink Floyd",
           "/sd/ROCKBOX/Audio/Artists/Pink Floyd");
    expect("/a/b", "/a/b");
    expect("/", "/");

    /* A trailing slash is not a component: "Pink Floyd/" is "Pink Floyd". */
    expect("/sd/ROCKBOX/Audio/Artists/Pink Floyd/",
           "/sd/ROCKBOX/Audio/Artists/Pink Floyd");

    /* Rule 2: too long, so "../" and the last two components -- the shape that
     * tells a person where they are in about 30 cells. */
    expect("/sd/ROCKBOX/Audio/Artists/Pink Floyd/1969 - Ummagumma",
           "../Pink Floyd/1969 - Ummagumma");

    /* Rule 3: the two do not fit, so "../" and the last component, whole. This
     * is the case that produced "../egetarians (2CD)/CD2 The Other Side" before
     * the rule existed -- a word cut in half for no reason. */
    expect("/sd/ROCKBOX/Audio/Artists/Infected Mushroom/2003 - Converting Vegetarians (2CD)/CD2 The Other Side",
           "../CD2 The Other Side");

    /* Rule 4: one name longer than the whole line. The TAIL is kept, because a
     * name's distinguishing part is at the end far more often than the start. */
    expect("/sd/ROCKBOX/Audio/Artists/Gorillaz - Plastic Beach/03 - White Flag Ft. Kano, Bashy & The Lebanese National Orchestra for Oriental Arabic Music.flac",
           "../stra for Oriental Arabic Music.flac");

    /* Non-ASCII is passed through as bytes: the card's one Hungarian album has
     * UTF-8 in its folder name, and this function must not mangle it. */
    {
        static const char hungarian[] =
            "/sd/ROCKBOX/Audio/Artists/Groovehouse \xe2\x80\x93 Elm\xc3\xbalt A Ny\xc3\xa1r";
        char out[512];

        music_path_line(out, LINE + 1, hungarian);
        CHECK(strcmp(out, "../Groovehouse \xe2\x80\x93 Elm\xc3\xbalt A Ny\xc3\xa1r") == 0);
        CHECK(strlen(out) <= LINE);
    }

    /* No card, and a relative path (the shell's `music` can be given one). */
    expect("", "(no card)");
    expect(NULL, "(no card)");
    expect("relative/path/here", "relative/path/here");

    /* A narrower window is not a special case: the same rules at 24 cells. */
    {
        char out[64];

        music_path_line(out, 25, "/sd/ROCKBOX/Audio/Artists/Pink Floyd/1969 - Ummagumma");
        CHECK(strcmp(out, "../1969 - Ummagumma") == 0);
        CHECK(strlen(out) <= 24);

        music_path_line(out, 25, "/sd/ROCKBOX/Audio/Artists/Infected Mushroom/2003 - Converting Vegetarians (2CD)/CD2 The Other Side");
        CHECK(strcmp(out, "../CD2 The Other Side") == 0);
        CHECK(strlen(out) <= 24);
    }

    /* Degenerate caps: nothing is written past the buffer, and the result is
     * still a string. */
    expect_within("/sd/a/very/long/path/name/here", 8);
    expect_within("/sd/a/very/long/path/name/here", 16);
    expect_within("/sd/a/very/long/path/name/here", 40);
    expect_within("", 8);
    expect_within("/", 8);

    /* A zero cap must not write at all. */
    {
        char out[4] = {'X', 'X', 'X', 'X'};

        music_path_line(out, 0, "/sd/ROCKBOX/Audio");
        CHECK(out[0] == 'X');
    }

    return TD_TEST_RESULT();
}
