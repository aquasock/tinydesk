/*
 * test_music_order.c - how the Music window orders the rows of a folder.
 *
 * WHY THIS IS WORTH A FILE. Order is the difference between a shelf and a
 * shuffled pile, and a byte comparison gets it wrong exactly where a music
 * library puts its numbers: "Disc 10" before "Disc 2", "10 - Track" before
 * "2 - Track". Nobody notices until they scroll a hundred rows, and by then it
 * reads as the browser having lost the album rather than as a sort rule.
 *
 * The names below are taken from the library on this card: the ten-disc
 * "100 Classical Masterpieces" set, the numbered tracks of The Wall, and the
 * artist folders that begin with a number.
 */
#include "td_test.h"

#include "music_player.h"

#include <stdlib.h>

static int cmp_qsort(const void *a, const void *b)
{
    return music_name_cmp(*(const char *const *)a, *(const char *const *)b);
}

static void sign_is(int got, int want)
{
    CHECK((got < 0 ? -1 : got > 0 ? 1 : 0) == want);
}

int main(void)
{
    /* The case that motivated the rule: a ten-disc set. */
    {
        const char *discs[] = {
            "Disc 10 - 1894-1928",
            "Disc 1 - 1685-1730",
            "Disc 3 - 1776-1787",
            "Disc 2 - 1731-1775",
            "Disc 9 - 1877-1893",
        };

        qsort(discs, 5, sizeof(discs[0]), cmp_qsort);

        CHECK(strcmp(discs[0], "Disc 1 - 1685-1730") == 0);
        CHECK(strcmp(discs[1], "Disc 2 - 1731-1775") == 0);
        CHECK(strcmp(discs[2], "Disc 3 - 1776-1787") == 0);
        CHECK(strcmp(discs[3], "Disc 9 - 1877-1893") == 0);
        CHECK(strcmp(discs[4], "Disc 10 - 1894-1928") == 0);
    }

    /* Zero-padded tracks, which a byte comparison already gets right -- the rule
     * must not break them. */
    {
        const char *tracks[] = {
            "10 - Vera",
            "02 - The Thin Ice",
            "01 - In the Flesh?",
            "09 - Run Like Hell",
        };

        qsort(tracks, 4, sizeof(tracks[0]), cmp_qsort);

        CHECK(strcmp(tracks[0], "01 - In the Flesh?") == 0);
        CHECK(strcmp(tracks[1], "02 - The Thin Ice") == 0);
        CHECK(strcmp(tracks[2], "09 - Run Like Hell") == 0);
        CHECK(strcmp(tracks[3], "10 - Vera") == 0);
    }

    /* Unpadded tracks: this is where a byte comparison fails and the rule earns
     * its place. */
    {
        const char *tracks[] = { "10 - Ten", "2 - Two", "1 - One", "3 - Three" };

        qsort(tracks, 4, sizeof(tracks[0]), cmp_qsort);

        CHECK(strcmp(tracks[0], "1 - One") == 0);
        CHECK(strcmp(tracks[1], "2 - Two") == 0);
        CHECK(strcmp(tracks[2], "3 - Three") == 0);
        CHECK(strcmp(tracks[3], "10 - Ten") == 0);
    }

    /* Padding is not part of the value: "01" and "1" are the same number, so the
     * comparison falls through to what follows. */
    sign_is(music_name_cmp("01 - a", "1 - a"), 0);
    sign_is(music_name_cmp("001", "1"), 0);

    /* Case is folded, so an artist whose folder was written either way sorts in
     * one place rather than two. */
    sign_is(music_name_cmp("the wall", "The Wall"), 0);
    sign_is(music_name_cmp("PINK FLOYD", "pink floyd"), 0);

    /* Letters still order by letter, and a prefix sorts before the longer name. */
    sign_is(music_name_cmp("Animals", "Meddle"), -1);
    sign_is(music_name_cmp("The Wall", "The Wallflower"), -1);
    sign_is(music_name_cmp("Zebra", "Apple"), 1);

    /* A number is compared as a number against a name that starts with one, and
     * the natural rule is applied wherever the digits appear -- not only at the
     * start of the name. */
    sign_is(music_name_cmp("CD2", "CD10"), -1);
    sign_is(music_name_cmp("CD10", "CD2"), 1);
    sign_is(music_name_cmp("2003 - Converting Vegetarians (2CD)/CD2", "2003 - Converting Vegetarians (2CD)/CD10"), -1);

    /* Numbered artist folders: "1200 Micrograms" is greater than "3 Doors Down",
     * which is what a person expects when the leading token is a number at all. */
    sign_is(music_name_cmp("3 Doors Down", "1200 Micrograms"), -1);

    /* Degenerate inputs are ordered rather than compared, and equal strings are
     * equal. */
    sign_is(music_name_cmp("", ""), 0);
    sign_is(music_name_cmp("a", ""), 1);
    sign_is(music_name_cmp("", "a"), -1);
    sign_is(music_name_cmp("0", "00"), 0);
    sign_is(music_name_cmp("9", "10"), -1);
    sign_is(music_name_cmp("100", "99"), 1);

    /* The comparator must be a total order on a real folder, or qsort may drop
     * or duplicate a row. Expressed as: every pair is antisymmetric, and the
     * sorted order is reproducible from a shuffled start. */
    {
        const char *names[] = {
            "01 - In the Flesh?", "02 - The Thin Ice", "03 - Another Brick in the Wall, Pt. 1",
            "Disc 10 - 1894-1928", "Disc 2 - 1731-1775", "CD1", "CD2", "Cover.jpg",
            "Various", "the wall", "The Wall", "Zebra", "Apple", "1200 Micrograms",
        };
        const size_t n = sizeof(names) / sizeof(names[0]);

        for (size_t i = 0; i < n; i++)
            for (size_t j = 0; j < n; j++)
            {
                const int a = music_name_cmp(names[i], names[j]);
                const int b = music_name_cmp(names[j], names[i]);

                CHECK((a < 0) == (b > 0));
                CHECK((a == 0) == (b == 0));
            }

        const char *copy[sizeof(names) / sizeof(names[0])];

        memcpy(copy, names, sizeof(names));
        qsort(copy, n, sizeof(copy[0]), cmp_qsort);

        /* Sorting the sorted result again must not move anything: the order is
         * stable under repetition even though qsort is not stable. */
        const char *again[sizeof(names) / sizeof(names[0])];

        memcpy(again, copy, sizeof(copy));
        qsort(again, n, sizeof(again[0]), cmp_qsort);
        CHECK(memcmp(copy, again, sizeof(copy)) == 0);

        /* And the numbered tracks come out in track order. */
        CHECK(strcmp(copy[0], "01 - In the Flesh?") == 0);
        CHECK(strcmp(copy[1], "02 - The Thin Ice") == 0);
    }

    return TD_TEST_RESULT();
}
