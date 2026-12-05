/*
 * music_ui.c - the Music window: a folder browser, with the transport in a band.
 *
 * THE LAYOUT IS TINYPHOSPHOR'S, SHRUNK, WITH ONE DEPARTURE. That player is the
 * reference for how a music app should read on a small screen -- the library
 * fills the window, the track it is on and its time sit just above the
 * transport, and the controls never move -- so this is the same shape at watch
 * size: a path line, the list with a scrollbar, then now-playing, elapsed time
 * and the message line. The departure is that the transport is not a row of
 * text buttons under the list but a band of three touch-art controls in the
 * space the list gave up, with a volume slider under it; a finger on a wristwatch
 * is the pointer, so the controls are sized for one and drawn rather than
 * labelled. What it does NOT have is the progress bar; see below.
 *
 * IT WALKS THE CARD ONE FOLDER AT A TIME. A music library is a tree, not a
 * list: the card this was written for holds 3774 audio files across 187 folders
 * and five levels, and the flat scan this window used to do could only ever
 * show the files sitting in one directory. Descending is a call to
 * music_dir_list() with the child path, which is the same shape gbpick.c uses
 * for cartridges -- one directory read per screen, so opening the window costs
 * one folder however large the library is.
 *
 * THE KEYS ARE THE PICKER'S, BECAUSE THEY ARE THE SAME PROBLEM. Enter on a
 * folder descends, Enter on a track plays, and the folder is left by the row
 * above it. Enter does not have to know which: it acts on whatever row is
 * highlighted, and the highlight is the whole idiom.
 *
 * THE WAY OUT IS A ROW, NOT A BUTTON. The first row of every listing below the
 * library root is "../", which is what a file manager has done for forty years
 * and therefore what a finger already reaches for. It replaced a transport
 * button, which is where this window had put it -- and that button was the
 * weaker of the two in both directions: it sat below the list rather than
 * against the tree it climbs, and at the root it had to disappear to avoid
 * being a control that is drawn and dead. A row that is simply absent at the
 * root needs no explanation and no special case, because there is nowhere for
 * it to be.
 *
 * IT IS A VIEW ONTO music_player, NEVER A SECOND PLAYER. Playback lives in one
 * task that owns the amplifier; this window calls music_play_index() and reads
 * music_status_get() twice a second. That is why closing the window does not
 * stop the music, and why the shell's `music` command and the Play button can
 * never both hold the speaker.
 *
 * THE HIGHLIGHT IS A PATH, NOT A ROW NUMBER. A listing changes as the wearer
 * browses, so "row 4 is playing" would light up whatever happens to sit fourth
 * in the folder now on the glass. music_playing_path() is compared instead,
 * which stays right in another folder, and after the track has finished.
 *
 * WHY THERE IS NO PROGRESS BAR. TinyPhosphor draws one for the formats whose
 * headers carry a length. A FLAC stream does carry total_samples in STREAMINFO,
 * but this decoder's handle is a fixed 32-byte struct with the decoder object
 * placement-new'd immediately after it, so adding a field is an ABI change that
 * needs the blob rebuilt and reflashed -- not a line of UI. Elapsed time is
 * exact, costs nothing and is what a person checks anyway. When the handle is
 * next touched, total_samples is worth adding and the bar can follow.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "music_player.h"

/* td_apps.h brings in the window manager and the widget set. */
#include "td_apps.h"

#define TICK_MS 500
#define WIN_W   38
#define WIN_H   20

/*
 * WHAT THE LIST DOES NOT GET. Above it: the path line (1 row) -- the list starts
 * at row 1. Below it: now-playing, status and the message line, anchored to the
 * bottom edge and unchanged by this. The transport is NOT counted here because
 * it does not live below the list: it is the band in the space the list itself
 * leaves, so counting it would reserve a row nothing occupies.
 */
#define LIST_ROWS_ABOVE 1
#define LIST_ROWS_BELOW 3

/*
 * Where music is looked for, in order.
 *
 * THE ORDER IS WHICH CARD IS IN THE WATCH, not which layout is nicer. This
 * watch's card keeps its library at /sd/media/audio beside the emulator trees,
 * so that is asked first and normally succeeds on the first call. /sd/ROCKBOX/
 * Audio is the layout of a card taken out of a Rockbox player -- a reference
 * tree exists for this project but is not the shipped card -- and it is kept
 * second so a card set up that way works with no code change. /sd/music is the
 * plainest name of all, so a hand-made card needs no layout at all.
 *
 * A root that does not exist costs one failed opendir and the scan moves on.
 */
static const char *const k_roots[] = {
    "/sd/media/audio",
    "/sd/ROCKBOX/Audio",
    "/sd/music",
};

static td_window_t *s_win;
static td_widget_t *s_list, *s_path, *s_now, *s_status, *s_message;
static td_widget_t *s_pp;      /* the play/pause touch button */
static td_widget_t *s_prev, *s_next;
static td_widget_t *s_prog;    /* how far through the track, 0 when it is unknown */
/*
 * THE THREE CLOCKS, EACH CENTRED UNDER ONE OF THE BAND'S CONTROLS: elapsed under
 * previous, total under play/pause, remaining under next.
 *
 * THE WIDTH CONSTRAINT DRIVES THIS WHOLE ROW. Each band cell is PP_COLS wide -- 8
 * columns -- and the three sit at columns 3-10, 15-22 and 27-34, so a label wider
 * than its cell collides with the cell beside it rather than running off the
 * window. Widening the cells is not available: three eleven-column controls with
 * the same gaps need 41 columns and the client is 38, so the row would overflow.
 *
 * THAT LEAVES EXACTLY ENOUGH ROOM, and no more. fmt_time() prints "MM:SS", which
 * is five characters and grows to "1440:00" at the 24-hour clamp; a remaining
 * time carries a leading minus. So the tightest case is eight characters and the
 * cell is eight columns -- a fit with no margin, which is worth knowing before
 * anyone lengthens a format string here.
 */
static td_widget_t *s_elapsed, *s_total, *s_remaining;

/*
 * THE TRANSPORT BUTTON'S TWO DRAWINGS, AND WHY THEY ARE BLOCKS.
 *
 * A 4-row button is 64 px tall on this port, which is the smallest thing worth
 * putting a finger on -- and 64 px of an 8-px column is 8 columns, so the
 * button is a square and the art is 8x4 cells.
 *
 * FOUR ROWS IS NOT ENOUGH VERTICAL RESOLUTION FOR AN EASY TRIANGLE. The obvious
 * half-block taper (four rows narrowing symmetrically) reads as a letter D: the
 * eye needs the apex and the base to differ by more than one row to see a slope.
 * What works is a VERTICAL LEFT EDGE and a sloping right edge, which is also
 * what a play symbol is: the stem is where the eye starts and the point is where
 * it lands. The half blocks do the slope one cell at a time, since a quadrant
 * block would be the right tool and this font does not have them.
 *
 * THE PAUSE BARS ARE TWO CELLS WIDE RATHER THAN ONE because a one-cell bar and
 * a two-cell gap at 8 px reads as a dotted line, and because the 16 px of rows
 * gives a bar height that wants matching width. U+25AE BLACK VERTICAL RECTANGLE
 * was tried first and is not usable here: it is 6 px tall inside a 16 px cell,
 * so four of them stack into four dashes rather than a column.
 */
static const char *const k_art_play[] = {
    "  \xe2\x96\x88\xe2\x96\x84    ",   /* 2sp, full, lower-half, 4sp */
    "  \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x84 ",
    "  \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x80 ",
    "  \xe2\x96\x88\xe2\x96\x80    ",
};

static const char *const k_art_pause[] = {
    " \xe2\x96\x88\xe2\x96\x88  \xe2\x96\x88\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x88  \xe2\x96\x88\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x88  \xe2\x96\x88\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x88  \xe2\x96\x88\xe2\x96\x88 ",
};

/*
 * THE SKIP GLYPHS, ON THE SAME CONSTRUCTION AS THE TRIANGLE.
 *
 * The triangle reuses play's own shape -- vertical left edge, half-block slope
 * -- with a full-height bar added on the side it points to. The tip's half
 * block reaches the bar in the middle rows, which is what makes the pair read as
 * one glyph ("skip") rather than as a triangle beside a line ("play, and a
 * thing"). At four rows that contact is the whole difference, so it is not
 * decoration.
 *
 * THE BAR IS ONE CELL OF FULL BLOCK, not a U+25AE or a half block. Both were
 * tried: U+25AE is 6 px tall inside a 16 px cell and stacks into a dashed
 * column, and a half block leaves a visible gap that detaches the bar from the
 * triangle. A cell is the only unit here that is continuous.
 *
 * PREV IS THE MIRROR OF NEXT, not an independent drawing, so the pair cannot
 * drift apart: same bar, same triangle, reflected.
 */
static const char *const k_art_next[] = {
    " \xe2\x96\x88\xe2\x96\x84   \xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x84\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x80\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x80   \xe2\x96\x88 ",
};

static const char *const k_art_prev[] = {
    " \xe2\x96\x88   \xe2\x96\x84\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x84\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88 ",
    " \xe2\x96\x88\xe2\x96\x80\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88 ",
    " \xe2\x96\x88   \xe2\x96\x80\xe2\x96\x88 ",
};

#define PP_ROWS 4
#define PP_COLS 8

/*
 * THE WIDEST TIME STRING THIS ROW CAN PRINT, AND THE ASSERTION THAT THE CELL
 * STILL HOLDS IT.
 *
 * Each of the three clocks under the band is one band cell wide, because that is
 * what keeps them from colliding with each other. A cell is PP_COLS columns, so
 * any string longer than that is silently clipped -- which looks like a truncated
 * clock rather than like a layout fault, and would be found by looking at the
 * glass rather than by the compiler.
 *
 * The widest case is a remaining time at the 24-hour clamp: a minus sign, then
 * fmt_time()'s "1440:00". That is eight characters and the cell is eight columns,
 * so the fit is exact. SHRINK PP_COLS AND THIS STOPS BUILDING, which is the point:
 * the band is what sets the cell width, and a future change to it must not quietly
 * start cutting digits off a clock.
 */
#define CLOCK_WIDEST_CHARS 8

_Static_assert(PP_COLS >= CLOCK_WIDEST_CHARS,
               "a band cell is too narrow for the widest time string");
/*
 * THREE BUTTONS AND NO MORE, WHICH IS WHY THE GAPS ARE THE SPARE CELLS RATHER
 * THAN A CHOSEN NUMBER. Eight columns each is twenty-four of the client's
 * thirty-six; the twelve left over divide into two margins and two gaps, and
 * four cells between controls of eight reads as a group rather than as a row of
 * three separate things.
 */
#define PP_SLOTS 3
#define PP_GAP   4

/* The root that was found, and the directory the list is showing. Both are ""
 * before the first scan, and s_root == s_cwd means "at the top". */
static char s_root[MUSIC_PATH_MAX];
static char s_cwd[MUSIC_PATH_MAX];

/* Last drawn state, so the window only repaints when something moved: a 500 ms
 * tick that invalidated unconditionally would redraw the whole desktop twice a
 * second for nothing. */
static int s_shown_state = -1;
static int s_shown_index = -2;
static uint32_t s_shown_seconds;
static bool s_shown_running;
static bool s_shown_paused;

/* The row the playing track was started from, so "next" after it finishes means
 * the next row after the one it came from rather than after wherever the
 * highlight has since been moved to. */
static int s_play_row = -1;

/* The player state as of the last tick THIS WINDOW ran, which is what makes an
 * ending witnessed rather than assumed. Seeded on open; see on_tick(). */
static int s_last_state = -1;

/* The last component of a path: what a status line has room to name. */
static const char *base_name(const char *path);

static void fmt_time(char *out, size_t cap, uint32_t seconds)
{
    snprintf(out, cap, "%02u:%02u", (unsigned)(seconds / 60u),
             (unsigned)(seconds % 60u));
}

static bool at_root(void)
{
    return s_root[0] && strcmp(s_cwd, s_root) == 0;
}

/*
 * THE LIST INDEX IS NOT THE DIRECTORY INDEX, AND ONE ROW IS THE WHOLE REASON.
 *
 * Below the library root the list carries a "../" row at position 0 that the
 * directory does not have. Everything the widget knows -- which row is selected,
 * how many rows there are, which row is highlighted as playing -- is therefore
 * in LIST space, while everything music_player knows is in DIRECTORY space, and
 * these four functions are the only place the two meet.
 *
 * THE ALTERNATIVE WAS TO TEACH music_player A FAKE ENTRY, and it is the wrong
 * shape: the directory module would then answer questions about a folder entry
 * that is not on the card, its count would disagree with what a listing scan
 * finds, and every future caller of music_dir_* would have to know which
 * convention it was in. The virtual row belongs to the window that draws it.
 *
 * `row_to_dir()` RETURNS -1 FOR THE PARENT ROW and every music_dir_* accessor
 * treats an out-of-range index as absent -- name "", path NULL, is_folder
 * false -- so the parent row is inert by construction in every path that was
 * not written for it. That is why these helpers can be dropped into the
 * existing code without each call site growing a guard.
 */
static bool has_parent(void)
{
    return s_cwd[0] && !at_root();
}

static int list_count(void)
{
    return music_dir_count() + (has_parent() ? 1 : 0);
}

static bool row_is_parent(int row)
{
    return row == 0 && has_parent();
}

static int row_to_dir(int row)
{
    return has_parent() ? row - 1 : row;
}

static int dir_to_row(int dir)
{
    return has_parent() ? dir + 1 : dir;
}

/* The path line's own shaping rule lives in music_player.h, because it is the
 * one piece of this window with edges worth a host test (see music_path_line). */
#define PATH_LINE_MAX (WIN_W)

/*
 * One row of the list, drawn as the list reaches it.
 *
 * A FOLDER GETS A TRAILING SLASH, which is the whole visual grammar: the row is
 * something to descend into, and the slash says so without a second column or an
 * icon. A track loses its audio extension -- ".flac", ".mp3" or ".wav" -- because
 * on a library where every admitted file carries one of a few known extensions the
 * extension is four or five cells of a 34-cell row spent saying nothing, and
 * saying WHICH of the two it is says nothing a wearer acts on. It is the same
 * reasoning that removed the console prefix from the cartridge rows (entry 4).
 *
 * The return value is a single scratch buffer. That is safe because the list
 * callbacks are consumed immediately -- widgets.c draws each row as it asks for
 * it, and the type-ahead helper does the same -- not retained.
 */
static char s_row[MUSIC_NAME_MAX + 2];

static const char *item_text(td_widget_t *w, int index, int *fg, void *user)
{
    (void)w;
    (void)user;

    s_row[0] = '\0';

    /*
     * THE PARENT ROW IS DRAWN HERE RATHER THAN STORED ANYWHERE, because it is
     * not a file: there is no name on the card to read and no path to compose.
     * No trailing slash -- the slash on a folder row means "this is something
     * to descend into", and "../" already carries its own punctuation; two would
     * read as a folder whose name ends in a dot.
     */
    if (row_is_parent(index))
    {
        snprintf(s_row, sizeof(s_row), "../");
        return s_row;
    }

    const int dir = row_to_dir(index);
    const char *name = music_dir_name(dir);
    const char *path = music_dir_path(dir);

    if (!name || !name[0] || !path)
        return "";

    if (music_dir_is_folder(dir))
    {
        snprintf(s_row, sizeof(s_row), "%s/", name);
    }
    else
    {
        const size_t n = strlen(name);

        if (n > 5 && strcasecmp(name + n - 5, ".flac") == 0)
            snprintf(s_row, sizeof(s_row), "%.*s", (int)(n - 5), name);
        else if (n > 4 && strcasecmp(name + n - 4, ".mp3") == 0)
            snprintf(s_row, sizeof(s_row), "%.*s", (int)(n - 4), name);
        else if (n > 4 && strcasecmp(name + n - 4, ".wav") == 0)
            snprintf(s_row, sizeof(s_row), "%.*s", (int)(n - 4), name);
        else if (n > 4 && (strcasecmp(name + n - 4, ".ogg") == 0 ||
                           strcasecmp(name + n - 4, ".oga") == 0))
            snprintf(s_row, sizeof(s_row), "%.*s", (int)(n - 4), name);
        else
            snprintf(s_row, sizeof(s_row), "%s", name);

        /* THE ROW THAT IS PLAYING, MATCHED BY PATH. music_playing_path() is
         * "" until something has been started, so an unplayed window highlights
         * nothing rather than row 0. */
        const char *playing = music_playing_path();

        if (playing[0] && strcmp(playing, path) == 0)
            *fg = td_theme()->accent;
    }

    return s_row;
}

/* The last component of a path: what a status line has room to name. */
static const char *base_name(const char *path)
{
    const char *slash;

    if (!path || !path[0])
        return "Nothing";

    slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}

/* Redraw everything that depends on WHICH directory is showing: the path line,
 * the list's contents, the bar's duty, and the count in the status line. */
static void show_dir(void)
{
    /* SIZED TO THE LINE, NOT TO THE PATH: fmt_path_line() decides what to show
     * from the space it is given, and handing it a buffer the size of a path
     * would make it think the whole path fits. */
    char line[PATH_LINE_MAX + 1];

    music_path_line(line, sizeof(line), s_cwd);
    td_widget_printf(s_path, "%s", line);

    td_list_set_count(s_list, list_count());

    /*
     * LAND ON THE FIRST THING THAT CAN BE ACTED ON, NOT ON THE WAY OUT. The
     * parent row is real and reachable, but a fresh listing that opens with
     * "../" highlighted would put Enter one keystroke from climbing straight
     * back out of the folder the wearer just opened. On a folder that holds
     * nothing but the parent row there is nothing else to select.
     */
    td_list_select(s_list, has_parent() && music_dir_count() > 0 ? 1 : 0);

    /*
     * AN EMPTY LIST NEEDS A REASON, because there are two of them and they mean
     * opposite things. A folder with nothing in it is the wearer's card; a
     * folder full of MP3s is this build's limit, and this cycle only admits
     * audio this build can play. Showing an empty list for the second case is the sort of
     * silence that reads as a broken card -- and it is exactly what the
     * "Various" folder on this card did before this line existed: 105 files,
     * no rows, nothing said.
     */
    const int rows = music_dir_count();
    const int others = music_dir_other_count();

    if (rows == 0 && others > 0)
        td_widget_printf(s_message, "no playable audio (%d other file%s)", others,
                         others == 1 ? "" : "s");
    else if (rows == 0 && s_cwd[0])
        td_widget_printf(s_message, "empty folder");
    else
        td_widget_printf(s_message, "");
}

static void show_status(void)
{
    music_status_t st;

    music_status_get(&st);

    /* RUNNING, NOT "running from the playlist": a track started from the shell
     * has index -1, and testing the index made this window say "Nothing playing"
     * over audible music. The name comes from the path either way. */
    if (st.running)
    {
        /* Long enough for the word and the rate with every field at its widest;
         * the label on the glass clips what does not fit, which is a display
         * concern rather than a buffer one. */
        char line[64];

        /*
         * The rate is 0 between pressing Play and the decoder parsing
         * STREAMINFO -- a few hundred milliseconds. Printing "0 Hz" there is a
         * number that is not true, so the field is left out until it is known
         * rather than shown wrong and corrected half a second later.
         */
        /*
         * A HELD STREAM IS NOT A PLAYING ONE. The task is still on a stream and
         * the clock is still the elapsed position, but no sound is coming out,
         * so "playing" over a frozen clock is a status line lying about the one
         * thing it exists to report. PAUSED says what the glass is doing, and it
         * is the same word the button's own drawing promises.
         */
        const char *what = st.state != 1 ? "stopping" : (st.paused ? "paused" : "playing");

        /* The clock lives ON THE PROGRESS BAR now, so this line carries only what
         * the bar cannot: the state and the rate. The duration suffix went with
         * it -- printing "0:42 / 3:58" here and again over the bar would be the
         * same fact in two places, which is the duplication this window keeps
         * having to be corrected for. */
        if (st.rate)
            snprintf(line, sizeof(line), "%s  %lu Hz", what, (unsigned long)st.rate);
        else
            snprintf(line, sizeof(line), "%s", what);
        /* The NAME COMES FROM THE PATH, not from st.index: the index is a row
         * in whatever listing is on the glass, and the wearer may have browsed
         * away from the folder the track was started in. */
        td_widget_printf(s_now, "%s", base_name(music_playing_path()));
        td_widget_printf(s_status, "%s", line);
    }
    else if (st.state == 2 || st.state == 3)
    {
        /* Finished or failed: say which, and keep the last track named so the
         * window does not look empty once a track ends. */
        td_widget_printf(s_now, "%s", base_name(music_playing_path()));
        td_widget_printf(s_status, "%s%s%s", st.state == 2 ? "finished" : "error",
                         st.message[0] ? ": " : "", st.message);
    }
    else
    {
        td_widget_printf(s_now, "Nothing playing");
        td_widget_printf(s_status, "%d items%s", music_dir_count(),
                         music_dir_truncated() ? " (partial)" : "");
    }

    const uint32_t secs = st.seconds;

    /*
     * THE PROGRESS BAR, FED FROM THE SAME TWO NUMBERS AS THE CLOCKS.
     *
     * Frames over (duration x rate) rather than elapsed seconds over duration,
     * because seconds are already rounded down: a bar stepped from whole seconds
     * would sit still for a second and then jump, and on a bar this short that is
     * most of a cell at a time.
     *
     * THE NUMBER IS NOT ON THE BAR. The three clocks have their own row under the
     * band, one per control, so the bar is now only the level.
     *
     * IT IS HIDDEN IN THREE CASES AND ALL THREE ARE DELIBERATE. No duration --
     * the file did not say. No rate -- the decoder has not parsed its header yet,
     * which lasts a few hundred milliseconds at the start of a track. And IDLE
     * after a track has ended by an explicit stop, because the length of the last
     * track is not a fact about nothing playing. A FINISHED track keeps its bar
     * full, which is what the end of a track should look like.
     */
    if (s_prog)
    {
        const bool live = st.running || st.state == 2 || st.state == 3;

        if (st.duration && st.rate && live)
        {
            const uint64_t whole = (uint64_t)st.duration * st.rate;
            uint32_t pct = whole ? (uint32_t)(((uint64_t)st.frames * 100u) / whole) : 0;

            if (pct > 100)
                pct = 100;

            td_progress_set(s_prog, (int)pct);
            td_widget_set_visible(s_prog, true);

            /*
             * ELAPSED, TOTAL, REMAINING -- one under each control, in the order
             * the operator asked for.
             *
             * THREE FIGURES RATHER THAN TWO, and they are not redundant even
             * though any two of them determine the third: elapsed is what the bar
             * has already drawn, total is the size of the whole, and remaining is
             * the subtraction a person actually wants when deciding whether to
             * start something else. Each answers a different question and none of
             * them has to be computed in the wearer's head.
             *
             * REMAINING IS CLAMPED AT ZERO. `seconds` is frames over rate and the
             * frame count can step past the declared duration by a fraction of a
             * second on the last block, so an unclamped subtraction would print
             * -0:00 for an instant as a track ends -- which reads as a fault rather
             * than as the end of a track.
             *
             * td_widget_printf COMPARES BEFORE IT WRITES, so a tick inside the
             * same second costs nothing.
             */
            const uint32_t left = st.seconds < st.duration ? st.duration - st.seconds : 0;
            char buf[12];

            fmt_time(buf, sizeof(buf), st.seconds);
            td_widget_printf(s_elapsed, "%s", buf);

            fmt_time(buf, sizeof(buf), st.duration);
            td_widget_printf(s_total, "%s", buf);

            fmt_time(buf, sizeof(buf), left);
            td_widget_printf(s_remaining, "-%s", buf);

            td_widget_set_visible(s_elapsed, true);
            td_widget_set_visible(s_total, true);
            td_widget_set_visible(s_remaining, true);
        }
        else
        {
            td_widget_set_visible(s_prog, false);
            td_widget_set_visible(s_elapsed, false);
            td_widget_set_visible(s_total, false);
            td_widget_set_visible(s_remaining, false);
        }
    }

    if (st.state != s_shown_state || st.index != s_shown_index ||
        st.running != s_shown_running || secs != s_shown_seconds ||
        st.paused != s_shown_paused)
    {
        s_shown_state = st.state;
        s_shown_index = st.index;
        s_shown_running = st.running;
        s_shown_seconds = secs;
        s_shown_paused = st.paused;
        if (s_win)
            td_win_invalidate(s_win);
    }
}

static void on_play(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;

    const int sel = td_list_selected(s_list);

    if (sel < 0 || sel >= list_count())
    {
        td_widget_printf(s_message, "no track selected");
        return;
    }

    const int dir = row_to_dir(sel);

    if (row_is_parent(sel) || music_dir_is_folder(dir))
    {
        /* Play on a folder is not an error worth a message box; it is the same
         * thing the window does when Enter lands on one. The parent row takes
         * the same path because it is one. */
        td_widget_printf(s_message, "that is a folder");
        return;
    }
    if (!music_play_index(dir))
    {
        td_widget_printf(s_message, "cannot start the player");
        return;
    }
    s_play_row = sel;
    td_widget_printf(s_message, "");
    show_status();
}

/* The next row after `from` that is a FILE, or -1 when the folder has none
 * further on. Folders are skipped rather than played, which is what makes Next
 * mean "the next track of this album" instead of "descend into the next CD". */
static int next_track_row(int from)
{
    const int count = list_count();

    for (int i = from + 1; i < count; i++)
        if (!row_is_parent(i) && !music_dir_is_folder(row_to_dir(i)))
            return i;
    return -1;
}

static void play_row(int row)
{
    td_list_select(s_list, row);

    /* The parent row is not a track. Callers walk to a file before getting
     * here, so this is the guard that makes that a guarantee rather than a
     * property of every caller staying correct. */
    if (!row_is_parent(row) && music_play_index(row_to_dir(row)))
        s_play_row = row;
    else
        td_widget_printf(s_message, "cannot start the player");
    show_status();
}

/* Prev and Next step the selection AND play it when something is already
 * playing, which is what a transport button means. With nothing playing they
 * only move the highlight, so browsing does not start audio. */
static void step(int direction)
{
    const int count = list_count();

    if (count <= 0)
        return;

    music_status_t st;
    int sel = td_list_selected(s_list);

    music_status_get(&st);

    /*
     * WALK IN `direction` UNTIL A FILE IS FOUND, WRAPPING ONCE. The parent row
     * is skipped exactly as a folder is skipped, and for the same reason: Next
     * means "the next track of this album", and climbing out of the album is
     * not that. Reaching it by wrapping is fine -- the walk keeps going.
     */
    bool found = false;

    for (int n = 0; n < count; n++)
    {
        sel += direction;

        if (sel < 0)
            sel = count - 1;
        if (sel >= count)
            sel = 0;

        if (!row_is_parent(sel) && !music_dir_is_folder(row_to_dir(sel)))
        {
            found = true;
            break;
        }
    }

    td_list_select(s_list, sel);

    /* A FOLDER OF FOLDERS HAS NO NEXT TRACK. The walk then ends on something
     * that cannot be played, so the highlight moves and nothing starts --
     * asking the player for a directory would report a failure the wearer
     * cannot act on, since they asked for the next track and there is none. */
    if (found && st.running)
    {
        if (music_play_index(row_to_dir(sel)))
            s_play_row = sel;
    }
    show_status();
}

/* Strip the last component from a path in place. "/sd/a/b" becomes "/sd/a",
 * and one component below the root becomes the root itself. */
static void path_parent(char *path)
{
    char *slash = strrchr(path, '/');

    if (!slash || slash == path)
        return;
    *slash = '\0';
}

/* Leave the folder now showing, and put the highlight back on the folder just
 * left out of. Called from Enter on the parent row and from nothing else --
 * there is no button any more, which is why this takes no widget arguments. */
static void climb_out(void)
{
    if (!s_cwd[0] || at_root())
        return;

    /* Remember what is about to be left, so coming back out puts the highlight
     * on the folder that was just inside rather than at the top of the list. A
     * name too long to be a row cannot be reselected, because no listing could
     * have held it; that case is skipped rather than truncated into a name that
     * matches a different folder. */
    char left[MUSIC_NAME_MAX];
    const char *here = base_name(s_cwd);

    left[0] = '\0';
    if (here && strlen(here) < sizeof(left))
        snprintf(left, sizeof(left), "%s", here);

    /* A parent is still a directory, so it has to fit MUSIC_DIR_MAX -- the
     * listing this window is showing was admitted under that limit. Checked
     * rather than assumed, because a truncated parent is a path that goes
     * somewhere else entirely. */
    char parent[MUSIC_DIR_MAX];
    const size_t cl = strlen(s_cwd);

    if (cl >= sizeof(parent))
    {
        td_widget_printf(s_message, "path too deep to climb");
        return;
    }

    memcpy(parent, s_cwd, cl + 1);
    path_parent(parent);

    /* A parent that walked out of the root is not a place this app goes. The
     * root was itself admitted by music_dir_list(), so it fits; checked anyway
     * for the same reason as above. */
    if (strlen(parent) < strlen(s_root))
    {
        const size_t rl = strlen(s_root);

        if (rl >= sizeof(parent))
        {
            td_widget_printf(s_message, "library path is too long");
            return;
        }
        memcpy(parent, s_root, rl + 1);
    }

    if (music_dir_list(parent) < 0)
    {
        td_widget_printf(s_message, "cannot read that folder");
        return;
    }

    snprintf(s_cwd, sizeof(s_cwd), "%s", parent);
    td_widget_printf(s_message, "");
    show_dir();

    /* Reselect the folder just left. The scan is in DIRECTORY space because the
     * names it compares are the card's; the result is converted to the row that
     * draws it. */
    if (!left[0])
        return;

    for (int i = 0; i < music_dir_count(); i++)
    {
        if (strcmp(music_dir_name(i), left) == 0)
        {
            td_list_select(s_list, dir_to_row(i));
            break;
        }
    }
}

/*
 * THE CHILD PATH IS A STATIC, NOT A STACK ARRAY, for the same reason the walker's
 * probe is: this runs on the desktop's UI task, whose stack margin is 2,704
 * bytes, and 385 bytes of frame in the deepest path this app has is worth not
 * spending. The copy is taken before music_dir_list() runs because that call
 * overwrites the player's own path buffer, which is what `path` points into.
 */
static char s_child[MUSIC_PATH_MAX];

static void descend(int index)
{
    const char *path = music_dir_path(index);

    if (!path)
        return;

    const size_t pl = strlen(path);

    if (pl >= sizeof(s_child))
    {
        td_widget_printf(s_message, "path too long");
        return;
    }

    memcpy(s_child, path, pl + 1);

    if (music_dir_list(s_child) < 0)
    {
        td_widget_printf(s_message, "cannot read that folder");
        return;
    }

    snprintf(s_cwd, sizeof(s_cwd), "%s", s_child);
    td_widget_printf(s_message, "");
    show_dir();
}

/* Enter or a double click: descend into a folder, play a track. */
static void on_activate(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;

    const int sel = td_list_selected(s_list);

    if (sel < 0 || sel >= list_count())
        return;

    /*
     * ENTER ON THE PARENT ROW IS ENTER ON THE WAY OUT. That is the whole point
     * of putting it in the list: the key that goes into a folder is the key
     * that comes out of one, so nothing has to be remembered and no second
     * control has to be found on the glass.
     */
    if (row_is_parent(sel))
    {
        climb_out();
        return;
    }

    const int dir = row_to_dir(sel);

    if (music_dir_is_folder(dir))
    {
        descend(dir);
        return;
    }

    if (music_play_index(dir))
    {
        s_play_row = sel;
        td_widget_printf(s_message, "");
    }
    else
    {
        td_widget_printf(s_message, "cannot start the player");
    }
    show_status();
}

/* Which drawing is on the button now, so the art is only replaced when the
 * answer changes: td_touchart_set_art() invalidates the window, and a 500 ms
 * tick that redrew unconditionally would repaint the desktop twice a second. */
static bool s_pp_shows_pause;

/*
 * THE BUTTON SHOWS THE ACTION, NOT THE STATE.
 *
 * While sound is coming out it shows pause bars, because that is what pressing
 * it will do; when stopped, paused or finished it shows the triangle. The
 * alternative -- bars while paused, so the picture means "this is paused" --
 * makes the button a status light the wearer has to read before deciding
 * whether pressing it starts or stops.
 *
 * A PAUSED PLAYER SHOWS THE TRIANGLE, which is the same rule: the action
 * available is "carry on". That is also why paused is not a fourth player
 * state: the pause is a hold on the stream, and what the wearer can DO with a
 * held stream is resume.
 */
static void show_pp(void)
{
    music_status_t st;

    music_status_get(&st);

    const bool want_pause = st.running && st.state == 1 && !st.paused;

    if (want_pause == s_pp_shows_pause && s_pp)
        return;

    s_pp_shows_pause = want_pause;

    if (s_pp)
        td_touchart_set_art(s_pp, want_pause ? k_art_pause : k_art_play, PP_ROWS);
}

/*
 * PRESSING THE BUTTON DOES WHAT IT SHOWS: hold a running track, resume a held
 * one, and start the selected row when there is nothing to hold or resume.
 *
 * The last case calls on_play(), the same function Enter uses on a highlighted
 * row, rather than reimplementing it, so "no track selected" and "that is a
 * folder" say what they always said. One start path, not two.
 */
static void on_play_pause(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;

    music_status_t st;

    music_status_get(&st);

    if (st.running && st.state == 1)
    {
        music_set_paused(!st.paused);
        s_shown_state = -1;      /* force the next show_status to redraw */
        show_status();
        show_pp();
        return;
    }

    on_play(NULL, NULL);
    show_pp();
}

/*
 * SKIP, WHICH IS THE TRANSPORT ROW'S OWN STEP -- INCLUDING ITS RULE THAT PREV
 * AND NEXT ONLY START AUDIO WHEN SOMETHING IS ALREADY PLAYING.
 *
 * Reused rather than reimplemented, so a skip and the ">" button cannot come to
 * mean different things: `step()` walks to the next FILE in the listing (skipping
 * folders and the parent row), moves the highlight there, and plays it only if
 * the player is already running. Reading the same call in two places is cheaper
 * than keeping two opinions about what Next does.
 */
static void on_prev_click(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    step(-1);
}

static void on_next_click(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    step(1);
}

/*
 * THE VOLUME SLIDER'S CALLBACK.
 *
 * It does nothing but hand the new value to the player, because the widget has
 * already redrawn itself and already shows the number -- echoing it onto the
 * message line would be the same fact in two places, which is the shape this
 * window keeps having to be corrected for. The status line is not touched either:
 * it reports what the PLAYER is doing, and the volume is what the WEARER set.
 */
static void on_volume(td_widget_t *w, void *user)
{
    (void)user;

    music_volume_set(td_slider_get(w));
}

static void on_tick(td_window_t *win)
{
    (void)win;

    music_status_t st;

    music_status_get(&st);

    /*
     * WHEN A TRACK ENDS, CARRY ON DOWN THE FOLDER. An album is a sequence and a
     * wearer who started track 3 of 17 did not ask for one track; this is what
     * "play a folder" means on every player a person has used.
     *
     * IT FIRES ON THE TRANSITION INTO "finished" -- state 2 seen after state 1 --
     * so a folder whose last track ends stops there rather than looping, and
     * pressing Stop (a transition to 0) never advances.
     *
     * THE TRANSITION IS THE TEST AND `running` IS NOT, which is the part worth
     * recording: the playback task sets state 2 and closes its stream BEFORE it
     * clears s_task, and the gap between those is long enough to cover a
     * dump_state() file write. Testing `!st.running` as well would therefore miss
     * the ending entirely whenever a tick landed in that gap -- the track would
     * stop and the folder would never move on. Watching the state alone cannot
     * miss it, because 2 is only ever left by starting another track.
     *
     * s_last_state is seeded when the window opens, so a track that finished
     * while the window was closed does not start something unasked on reopening:
     * this only acts on an ending it witnessed.
     */
    const bool just_finished = (st.state == 2 && s_last_state == 1);

    s_last_state = st.state;

    if (just_finished && s_play_row >= 0)
    {
        const char *playing = music_playing_path();
        const char *here = music_dir_path(row_to_dir(s_play_row));

        if (here && playing[0] && strcmp(here, playing) == 0)
        {
            const int next = next_track_row(s_play_row);

            if (next >= 0)
                play_row(next);
        }
    }

    show_status();
    /* The button's art follows the player, so it is refreshed on the same tick
     * that refreshes the clock. It compares before it redraws, so a track that
     * is simply playing costs nothing. */
    show_pp();
}

static void on_close(td_window_t *win)
{
    (void)win;
    /* The track keeps playing: this is a view, and a person who closes the
     * window to look at something else has not asked for the music to stop. */
    s_win = NULL;
    /* The widgets went with the window; the pointer must not outlive them or
     * the next tick would draw art into a freed widget. */
    s_pp = NULL;
    s_prev = NULL;
    s_next = NULL;
    /* THE BAR AND THE CLOCK WERE MISSING FROM THIS LIST, and had been since the
     * bar arrived: both are guarded with `if (s_prog)` / `if (s_elapsed)`, which
     * tests a POINTER, not a live widget -- so a closed window left them pointing
     * at freed widgets and the next show_status() would have written into one.
     * The tick timer belongs to the window and stops with it, which is why this
     * never showed up; it is a fault that only waits for a second caller. */
    s_prog = NULL;
    s_elapsed = NULL;
    s_total = NULL;
    s_remaining = NULL;
    s_pp_shows_pause = false;
}

static void launch(void)
{
    if (td_win_is_open(s_win))
    {
        td_win_focus(s_win);
        return;
    }

    td_window_desc_t d = {
        .title = "Music",
        .rect = td_rect(-1, -1, WIN_W, WIN_H),
        .flags = TD_WIN_MOVABLE | TD_WIN_CLOSABLE | TD_WIN_RESIZABLE,
        .min_w = 24,
        .min_h = 11,
        .on_tick = on_tick,
        .tick_ms = TICK_MS,
        .on_close = on_close,
    };

    s_win = td_win_create(&d);

    if (!s_win)
        return;

    /*
     * FIND A ROOT ONCE, AND KEEP IT. A card pulled and re-seated is a different
     * question (and wants a rescan); a window opened and closed is not, and
     * re-listing the root on every open would also undo wherever the wearer had
     * browsed to. Only the first open decides where the library is.
     */
    if (!s_root[0])
    {
        for (size_t i = 0; i < sizeof(k_roots) / sizeof(k_roots[0]); i++)
        {
            if (music_dir_list(k_roots[i]) >= 0)
            {
                snprintf(s_root, sizeof(s_root), "%s", k_roots[i]);
                break;
            }
        }

        if (!s_root[0])
            s_root[0] = '\0';    /* no card: the window says so, and does not crash */
        else
            snprintf(s_cwd, sizeof(s_cwd), "%s", s_root);
    }
    else if (s_cwd[0])
    {
        /* Re-open where the wearer left off; the card may have changed under us,
         * so a failed re-list falls back to the root rather than to an empty
         * window with a path that is no longer there. */
        if (music_dir_list(s_cwd) < 0)
        {
            snprintf(s_cwd, sizeof(s_cwd), "%s", s_root);
            (void)music_dir_list(s_cwd);
        }
    }

    /*
     * THE LAYOUT, top to bottom. The path line and the list are measured from
     * the top; everything below is anchored to the bottom edge. The list takes
     * half of what is left between them -- see the block below for why it is
     * computed from the client rect rather than from a row count.
     */
    s_path = td_label(s_win, 0, 0, 0, "");
    td_widget_set_color(s_path, td_theme()->dim, TD_COLOR_DEFAULT);

    /*
     * THE LIST IS HALF THE WINDOW, AND THAT IS A DELIBERATE ALLOCATION RATHER
     * THAN A LEFT-OVER.
     *
     * It used to run from below the path line all the way down to the
     * transport, which on this port's maximised window was 17 rows: more
     * library than a wrist needs to see at once, bought with the space a
     * player's own information would want. Halving it gives that space back to
     * the bottom of the window.
     *
     * COMPUTED FROM THE CLIENT RECT, NOT FROM A FIXED ROW COUNT, because the
     * window opens MAXIMISED here (TD_OPEN_MAXIMIZED is set for this board) and
     * the client is whatever the desktop's grid gives -- 23 rows on a 40x26
     * screen today, and not the 20x38 the window descriptor asks for. A literal
     * "-12" would be half of one particular size and wrong on the next.
     *
     * THE FLOOR OF THREE ROWS is the smallest list worth scrolling; below that
     * the path line and the band would be fighting over the window, and a
     * window that small is not one this app is designed for.
     */
    {
        const td_rect_t client = td_win_client(s_win);

        /* Rows 0 and 1 are the path line and the list's first row; the bottom
         * three are now-playing, status and the message line. */
        const int available = client.h - LIST_ROWS_ABOVE - LIST_ROWS_BELOW;
        int rows = available > 0 ? available / 2 : 0;

        if (rows < 3)
            rows = 3;
        if (rows > available)
            rows = available > 0 ? available : 3;

        s_list = td_list(s_win, td_rect(0, LIST_ROWS_ABOVE, -1, rows), item_text,
                         on_activate, NULL);
        td_scrollbar(s_win, -1, LIST_ROWS_ABOVE, rows, s_list);

        /*
         * THE PLAY/PAUSE BAND, ONE ROW UNDER THE LIST.
         *
         * The band between the list and the now-playing line is the space the
         * library gave up when its rows were halved, and the transport belongs
         * there rather than in a row of text along the bottom. Three controls
         * live in it now -- previous, play/pause, next -- and the row of four
         * that used to sit below is retired.
         *
         * THE BAND SITS ONE ROW UNDER THE LIST, NOT IN THE MIDDLE OF THE GAP.
         *
         * It used to be centred vertically in the space between the list and the
         * now-playing line, which left three or four blank rows above it and made
         * the transport look like it belonged to the bottom half of the window
         * rather than to the list it drives. The operator asked for one blank row
         * as the gap, so the band now hangs directly off the list: `band_top` is
         * the first row below the list, and the band starts one row after it.
         *
         * THE BARS BELOW FOLLOW BY CONSTRUCTION. The progress bar and the volume
         * slider are placed from `by + PP_ROWS` rather than from the bottom edge,
         * so moving the band moves them with it and the four rows stay a stack.
         * The space the centring used to absorb now falls BELOW the stack, which
         * is where it reads as margin rather than as a gap in the middle.
         *
         * IT DOES NOT RECENTRE ON A RESIZE, and that is a known and accepted
         * limit rather than an oversight: the widget set places widgets at a
         * point or against an edge, and "centred" is neither, so a window
         * dragged bigger would leave the controls where they were. This window
         * opens maximised -- TD_OPEN_MAXIMIZED is set for this board -- and the
         * desktop is a fixed 40x26, so the client it is laid out for is the one
         * it keeps.
         */
        const int band_top = LIST_ROWS_ABOVE + rows;
        const int band_bottom = client.h - LIST_ROWS_BELOW - 1;   /* last free row */
        int by = band_top + 1;                                    /* one blank row */

        if (by + PP_ROWS - 1 > band_bottom)
            by = band_bottom - PP_ROWS + 1;

        if (by < band_top)
            by = band_top;

        /*
         * THE ROW OF THREE, CENTRED AS A GROUP.
         *
         * The three controls are laid out from the GROUP's left edge rather than
         * one at a time, so that adding or removing one keeps the row centred --
         * which is what the previous cycle's arithmetic was written for ("adding
         * a neighbour should not move this one" was true of the button's own
         * position, and this is the correction: the row centres, so the middle
         * control stays on the middle cell and the outer two move out to make
         * room).
         *
         * `slack` can be negative on a window narrower than the row, and every
         * control is placed from it regardless; the client it is laid out for is
         * fixed (see below), so this is a guard against arithmetic that would
         * otherwise place a button at a negative column, not a responsive layout.
         */
        const int row_w = PP_SLOTS * PP_COLS + (PP_SLOTS - 1) * PP_GAP;
        const int slack = (client.w - row_w) / 2;
        const int first_x = slack > 0 ? slack : 0;

        s_prev = td_touchart(s_win, first_x, by, k_art_prev, PP_ROWS, on_prev_click, NULL);
        s_pp = td_touchart(s_win, first_x + PP_COLS + PP_GAP, by, k_art_play, PP_ROWS,
                           on_play_pause, NULL);
        s_next = td_touchart(s_win, first_x + 2 * (PP_COLS + PP_GAP), by, k_art_next,
                             PP_ROWS, on_next_click, NULL);

        /*
         * THE VOLUME SLIDER SITS UNDER THE BAND, IN THE ROWS THE LIST GAVE UP.
         *
         * It is placed from the BAND rather than from the bottom edge on purpose:
         * the band is what it belongs to, and anchoring it one row below the art
         * keeps the two together whatever the client height turns out to be. The
         * rows it needs already exist because the list was halved, so this costs
         * the library nothing.
         *
         * TAB REACHES IT. The slider is the second focusable widget in this window
         * after the list, which is the whole of what the operator asked for: Tab
         * between the two, and the right-hand margin's Left and Right buttons --
         * which send exactly those keys (touch.c's s_rkey) -- moving it in tens.
         *
         * IT IS GUARDED RATHER THAN ASSUMED. A window short enough to squeeze the
         * band against the status line would otherwise place the slider over the
         * now-playing text, and a control drawn on top of a label is worse than a
         * control that is not there. The band's own placement is already accepted
         * as fixed-size (see above); this refuses rather than overlapping.
         */
        const int clock_y = by + PP_ROWS;             /* remaining / total */
        const int prog_y  = by + PP_ROWS + 1;         /* the level        */
        /* by + PP_ROWS + 2 is left EMPTY on purpose -- see below      */
        const int vol_y   = by + PP_ROWS + 3;         /* the volume       */

        /*
         * THE STACK, TOP TO BOTTOM: remaining/total, the progress bar, a blank
         * row, the volume slider.
         *
         * That is the operator's order and it is worth stating why it holds up
         * rather than only recording it. The three rows are ordered from the most
         * particular to the most general: the clock is about THIS track, the bar is
         * about this track too but as a shape, and the volume is about the watch
         * and outlives every track. Putting the volume last keeps the two things
         * that change when a track does together at the top of the stack.
         *
         * THE BLANK ROW BETWEEN THE BAR AND THE VOLUME IS THE POINT rather than an
         * oversight: without it the slider reads as the fourth row of the transport
         * rather than as a separate control, which is exactly what happened when it
         * sat directly under the band and what a blank row fixed there.
         *
         * ALL FOUR ARE PLACED FROM THE BAND, not from the bottom edge, so they move
         * together as one stack. On this client that puts them at rows 15, 16, 17
         * and 18, with row 19 spare before the now-playing line at 20.
         *
         * THE PROGRESS BAR AND THE CLOCKS SHOW NOTHING UNTIL THERE IS SOMETHING
         * TRUE TO SHOW. All four are created hidden and raised by show_status()
         * only when the track's own header gave a length. A bar drawn at zero for a
         * file that cannot say how long it is would read as "stuck at the start",
         * and a clock on such a file has no total to count down from -- an absent
         * row is the honest rendering of both.
         *
         * THE BAR ONLY DISPLAYS. Making it seek is a later cycle and would replace
         * td_progress with something focusable; keeping it a progress bar now is
         * what stops the drawing from promising a control that does not answer yet.
         */

        /*
         * THE THREE CLOCKS, EACH CENTRED IN ITS OWN BAND CELL.
         *
         * `first_x + i * (PP_COLS + PP_GAP)` is the same expression the band's own
         * controls use, so a clock cannot drift away from the button it belongs to:
         * if the row is ever re-spaced, both move together because both are computed
         * from the same two constants.
         *
         * EACH LABEL IS EXACTLY PP_COLS WIDE, not the window's width. That is what
         * keeps them apart: a label given the full client width and centred would
         * compute the same centre but be allowed to overflow its cell, and at eight
         * columns and up to eight characters there is no room for that. The width IS
         * the clipping, which is why the tightest string is the one to check before
         * changing a format.
         */
        if (clock_y <= band_bottom)
        {
            td_widget_t *clocks[3];

            /*
             * THE TOTAL SITS ONE COLUMN RIGHT OF ITS CELL, by request.
             *
             * It is still centred in its own eight columns, just shifted one; at
             * eight columns wide and up to eight characters there is exactly no
             * slack, so this moves the window rather than the text inside it. The
             * gap to the remaining time closes from four columns to three and the
             * gap to elapsed opens from four to five, which is the visual effect
             * asked for: the middle clock sits a little closer to the one on its
             * right.
             */
            const int total_nudge = 1;

            clocks[0] = s_elapsed = td_label(s_win, first_x, clock_y, PP_COLS, "");
            clocks[1] = s_total = td_label(s_win,
                                           first_x + PP_COLS + PP_GAP + total_nudge,
                                           clock_y, PP_COLS, "");
            clocks[2] = s_remaining = td_label(s_win, first_x + 2 * (PP_COLS + PP_GAP),
                                               clock_y, PP_COLS, "");

            for (int i = 0; i < 3; i++)
            {
                td_widget_set_align(clocks[i], TD_ALIGN_CENTER);
                td_widget_set_color(clocks[i], td_theme()->dim, TD_COLOR_DEFAULT);
                td_widget_set_visible(clocks[i], false);
            }
        }

        if (prog_y <= band_bottom)
        {
            /*
             * ONE CELL OF MARGIN EITHER SIDE, AND THAT IS A LAYOUT CHOICE rather
             * than a limit of the widget. A bar running the full client width sat
             * hard against both frames while the volume slider beside it starts at
             * column 4 behind a "Vol" label, so the two rows read as though they
             * belonged to different windows. Pulling the bar in by one cell each
             * side is the smallest margin that separates it from the frame without
             * costing the bar a tenth of its length.
             *
             * `client.w - 2` IS EXPLICIT RATHER THAN 0, because a width of 0 means
             * "extend to the right edge" in this widget set -- which would silently
             * put the bar back at full width and undo the margin.
             */
            s_prog = td_progress(s_win, 1, prog_y, client.w - 2);
            td_widget_set_visible(s_prog, false);
        }

        if (vol_y <= band_bottom)
        {
            td_label(s_win, 0, vol_y, 4, "Vol");
            td_slider(s_win, 4, vol_y, client.w - 4, music_volume_get(), on_volume, NULL);
        }
    }

    s_now = td_label(s_win, 0, -3, 0, "");
    s_message = td_label(s_win, 0, -2, 0, "");
    td_widget_set_color(s_message, td_theme()->dim, TD_COLOR_DEFAULT);
    s_status = td_label(s_win, 0, -1, 0, "");
    td_widget_set_color(s_status, td_theme()->dim, TD_COLOR_DEFAULT);

    /*
     * THE TEXT TRANSPORT ROW IS GONE, AND THIS IS WHERE IT WENT.
     *
     * It held back / Play / forward / Stop as words along the bottom, and the
     * band above it holds the same back / play-pause / forward as touch-art.
     * Two sets of transport controls that look different is duplication that
     * reads as an accident later, and the operator chose the quiet transport:
     * the band is now the whole of the controls on the glass.
     *
     * STOP WENT WITH THE ROW, and that is the cost of the choice rather than a
     * gap left by it. Three is the operator's stated limit for the band, so a
     * fourth control was not available, and stop is the one transport action
     * a wearer reaches for least -- `music stop` on the console still does it,
     * which is why this is a smaller loss than it reads as. If stop is wanted
     * back on the glass, the band has to give something up to make room.
     *
     * THE ROW THAT IS LEFT IS THREE, anchored from the bottom edge: now-playing
     * at -3, the message line at -2, and the STATUS at -1. The band took no row
     * from them -- it sits in the space the list gave up, which is why
     * LIST_ROWS_BELOW counts three and not four.
     *
     * THE STATUS TOOK THE LAST ROW AND THE MESSAGE MOVED UP ONE, which is a swap
     * rather than a new row: the status is the line the wearer reads while a
     * track plays, so it belongs against the bottom edge where it is not moving
     * as the window is used, and the message line only appears when something
     * failed or was refused -- a transient that is fine one row higher.
     */

    show_dir();

    /* Force the first paint to compare against nothing. */
    s_shown_index = -2;
    s_shown_state = -1;

    /* Seed the ending detector with the state found on open, so a track that
     * finished with the window shut is not treated as an ending this window saw. */
    {
        music_status_t st;

        music_status_get(&st);
        s_last_state = st.state;
    }

    show_status();
}

static const td_app_t s_app = {"Music", launch, ">>"};

void music_ui_register(void)
{
    td_app_register(&s_app);
}
