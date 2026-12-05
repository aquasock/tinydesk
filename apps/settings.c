/*
 * settings.c - theme, ASCII/UTF-8 mode, desktop pattern and icons, sizes,
 * picture detail and the clock format, per user.
 *
 * Each user's settings are saved in ~/.tinydesk_settings as soon as they
 * change. A user without that file gets the device defaults: the blob the
 * port stores (NVS on ESP32, a file on the host), which is what older
 * versions saved for everyone, or the built-in defaults.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "td_apps.h"

#define SETTINGS_MAGIC 0x54445331u   /* "TDS1" */
#define SETTINGS_FILE  "/.tinydesk_settings"

typedef struct
{
    uint32_t magic;
    uint8_t theme;
    uint8_t ascii;
    uint8_t pattern;
    uint8_t hide_icons;   /* 0 in blobs saved before icons existed: shown */
    /* Added later; 0 (the defaults) in shorter, older blobs. */
    uint8_t clock_12h;
    uint8_t date_format;
    uint8_t hide_clock;
    /* Sizes: 0 medium (and in older blobs), 1 small, 2 large. */
    uint8_t icon_size;
    uint8_t menu_size;
    uint8_t bar_size;
    uint8_t editor;       /* bit 0: completion pops up in the Editor */
    uint8_t win_size;     /* 0 small (and in older blobs), 1 medium, 2 large */
    uint8_t picture_detail; /* 0 half blocks (and in older blobs), 1 quadrants */
    uint8_t trash_size;     /* Recycle Bin size code (0: 1 MB, also in older blobs) */
    uint8_t trash_keep;     /* Recycle Bin keep code (0: for ever) */
    uint8_t desk;           /* bit 0: the on-screen keyboard opens for text
                             * fields; bit 1: icons stay where they are put
                             * (not arranged); 0 in older blobs */
    uint8_t bar_top;        /* 1: the taskbar on the top edge (0 = bottom, also
                             * in older blobs, which are zero-filled past what
                             * was read) */
} settings_blob_t;

#define LEGACY_SIZE 8   /* magic + theme, ascii, pattern, hide_icons */

static const uint32_t s_patterns[] = {0x2591, 0x2592, 0x2593, 0x00B7, ' '};
static const char *const s_pattern_names[] = {"light shade", "medium shade", "dark shade", "dots", "plain"};
#define PATTERN_COUNT ((int)(sizeof(s_patterns) / sizeof(s_patterns[0])))

static td_clock_prefs_t s_clock;
static td_editor_prefs_t s_editor;
static td_trash_prefs_t s_trash;
static td_window_t *s_win;
static td_widget_t *s_theme_btn, *s_margin_btn, *s_ascii, *s_icons, *s_osk_box, *s_pattern_label, *s_status;
static td_widget_t *s_size_btn[4];      /* desktop icons, start menu, taskbar, windows */
static td_widget_t *s_bar_top;          /* the taskbar on the top edge */
static td_widget_t *s_detail_btn;       /* pictures: Normal / Fine */

static uint8_t size_code(td_ui_size_t s)
{
    return s == TD_UI_SMALL ? 1 : s == TD_UI_LARGE ? 2
                                                   : 0;
}
static td_ui_size_t code_size(uint8_t c)
{
    return c == 1 ? TD_UI_SMALL : c == 2 ? TD_UI_LARGE
                                         : TD_UI_MEDIUM;
}

td_clock_prefs_t *td_clock_prefs(void)
{
    return &s_clock;
}

td_editor_prefs_t *td_editor_prefs(void)
{
    return &s_editor;
}

td_trash_prefs_t *td_trash_prefs(void)
{
    return &s_trash;
}

static int pattern_index(void)
{
    for (int i = 0; i < PATTERN_COUNT; i++)
        if (s_patterns[i] == td_desktop_pattern())
            return i;
    return 0;
}

static void settings_path(char *out, size_t cap)
{
    snprintf(out, cap, "%.200s" SETTINGS_FILE, td_session_home());
}

/* The current user's blob, else the device defaults; false if neither. */
static bool load_blob(settings_blob_t *b)
{
    const td_sysinfo_t *si = td_sysinfo();
    memset(b, 0, sizeof(*b));
    if (si->fs && si->fs->read && td_session_home()[0])
    {
        char path[240];
        settings_path(path, sizeof(path));
        int n = si->fs->read(path, (char *)b, (int)sizeof(*b));
        if (n >= LEGACY_SIZE && b->magic == SETTINGS_MAGIC)
            return true;
        memset(b, 0, sizeof(*b));
    }
    if (si->settings_load && si->settings_load(b, LEGACY_SIZE) && b->magic == SETTINGS_MAGIC)
    {
        memset((uint8_t *)b + LEGACY_SIZE, 0, sizeof(*b) - LEGACY_SIZE);
        return true;
    }
    return false;
}

/* Desktop icon places (td_wm_icon_places), per user: ~/.tinydesk_icons. */
#define ICONS_FILE  "/.tinydesk_icons"
#define ICONS_MAGIC 0x54444931u   /* "TDI1" */
typedef struct
{
    uint32_t magic, count;
    td_icon_place_t places[TD_MAX_ICON_PLACES];
} icons_file_t;
/* Allocated while loading or saving only: no RAM while idle. */

static void icons_path(char *out, size_t cap)
{
    snprintf(out, cap, "%.200s" ICONS_FILE, td_session_home());
}

static void icons_load(void)
{
    const td_sysinfo_t *si = td_sysinfo();
    int n = 0;
    icons_file_t *f = calloc(1, sizeof(*f));
    if (f && si->fs && si->fs->read && td_session_home()[0])
    {
        char path[240];
        icons_path(path, sizeof(path));
        n = si->fs->read(path, (char *)f, (int)sizeof(*f));
    }
    bool ok = f && n >= 8 && f->magic == ICONS_MAGIC && f->count <= TD_MAX_ICON_PLACES &&
              (size_t)n >= 8 + f->count * sizeof(td_icon_place_t);
    td_wm_set_icon_places(f ? f->places : NULL, ok ? (int)f->count : 0);
    free(f);
}

/* An icon was moved: keep the places and that arranging is off. */
static void icons_moved(void)
{
    const td_sysinfo_t *si = td_sysinfo();
    icons_file_t *f = malloc(sizeof(*f));
    if (f && si->fs && si->fs->write && td_session_home()[0])
    {
        f->magic = ICONS_MAGIC;
        f->count = (uint32_t)td_wm_icon_places(f->places, TD_MAX_ICON_PLACES);
        char path[240];
        icons_path(path, sizeof(path));
        (void)si->fs->write(path, (const char *)f, (int)(8 + f->count * sizeof(td_icon_place_t)));
    }
    free(f);
    (void)td_settings_save();
}

void td_settings_apply_saved(void)
{
    settings_blob_t b;
    if (!load_blob(&b))
    {
        b.theme = TD_THEME_DEFAULT;   /* built-in defaults */
        b.ascii = td_get_ascii_mode() ? 1 : 0;
        b.pattern = 0;
        b.hide_icons = 0;
    }
    td_theme_set(b.theme < td_theme_count() ? b.theme : TD_THEME_DEFAULT);
    if ((b.ascii != 0) != td_get_ascii_mode())
    {
        td_set_ascii_mode(b.ascii != 0);
        td_full_redraw();
    }
    if (b.pattern < PATTERN_COUNT)
        td_desktop_set_pattern(s_patterns[b.pattern]);
    td_desktop_set_icons(!b.hide_icons);
    s_clock.clock_12h = b.clock_12h ? 1 : 0;
    s_clock.date_format = b.date_format < TD_DATE_FORMATS ? b.date_format : TD_DATE_DMY;
    s_clock.hide_clock = b.hide_clock ? 1 : 0;
    s_editor.completion = b.editor & 1u;
    td_wm_set_icon_size(code_size(b.icon_size));
    td_wm_set_start_menu_size(code_size(b.menu_size));
    td_wm_set_taskbar_size(code_size(b.bar_size));
    td_wm_set_taskbar_top(b.bar_top != 0);
    if (s_bar_top)
        td_checkbox_set(s_bar_top, td_wm_taskbar_top());
    td_wm_set_window_size(b.win_size == 1 ? TD_UI_MEDIUM : b.win_size == 2 ? TD_UI_LARGE
                                                                           : TD_UI_SMALL);
    td_canvas_set_detail(b.picture_detail == 1 ? TD_CANVAS_QUAD : TD_CANVAS_HALF);
    s_trash.size = b.trash_size < TD_TRASH_SIZES ? b.trash_size : 0;
    s_trash.keep = b.trash_keep < TD_TRASH_KEEPS ? b.trash_keep : 0;
    td_osk_follow_focus(b.desk & 1u);
    icons_load();
    td_wm_on_icons_moved(icons_moved);
    td_wm_set_icon_arrange(!(b.desk & 2u));
    td_wm_invalidate();
    td_trash_purge();   /* this user's bin, with this user's limits */
}

bool td_settings_save(void)
{
    const td_sysinfo_t *si = td_sysinfo();
    settings_blob_t b = {
        .magic = SETTINGS_MAGIC,
        .theme = (uint8_t)td_theme_index(),
        .ascii = td_get_ascii_mode() ? 1 : 0,
        .pattern = (uint8_t)pattern_index(),
        .hide_icons = td_desktop_icons() ? 0 : 1,
        .clock_12h = s_clock.clock_12h,
        .date_format = s_clock.date_format,
        .hide_clock = s_clock.hide_clock,
        .icon_size = size_code(td_wm_icon_size()),
        .menu_size = size_code(td_wm_start_menu_size()),
        .bar_size = size_code(td_wm_taskbar_size()),
        .bar_top = td_wm_taskbar_top() ? 1 : 0,
        .editor = s_editor.completion ? 1 : 0,
        .win_size = (uint8_t)(td_wm_window_size() == TD_UI_MEDIUM ? 1 : td_wm_window_size() == TD_UI_LARGE ? 2
                                                                                                           : 0),
        .picture_detail = td_canvas_detail() == TD_CANVAS_QUAD ? 1 : 0,
        .trash_size = s_trash.size,
        .trash_keep = s_trash.keep,
        .desk = (uint8_t)((td_osk_follows_focus() ? 1u : 0u) | (td_wm_icon_arrange() ? 0u : 2u)),
    };
    if (!si->fs || !si->fs->write || !td_session_home()[0])
        return false;
    char path[240];
    settings_path(path, sizeof(path));
    return si->fs->write(path, (const char *)&b, (int)sizeof(b)) == 0;
}

static void update_labels(void)
{
    int idx = td_theme_index();
    td_widget_printf(s_theme_btn, " %.20s ", td_theme_get(idx)->name);

    /* The board's own on-glass controls, when it has any. Absent on a board whose
     * margins are the desktop's, so this is a NULL test rather than a
     * compile-time choice. */
    if (s_margin_btn)
    {
        const td_margin_ops_t *m = td_sysinfo()->margin;
        const char *name = m && m->name ? m->name(m->get()) : NULL;

        td_widget_printf(s_margin_btn, " %.20s ", name ? name : "");
    }
    td_checkbox_set(s_ascii, td_get_ascii_mode());
    td_checkbox_set(s_icons, td_desktop_icons());
    td_checkbox_set(s_osk_box, td_osk_follows_focus());
    td_widget_set_text(s_size_btn[0], td_ui_size_name(td_wm_icon_size()));
    td_widget_set_text(s_size_btn[1], td_ui_size_name(td_wm_start_menu_size()));
    td_widget_set_text(s_size_btn[2], td_ui_size_name(td_wm_taskbar_size()));
    td_widget_set_text(s_detail_btn, td_canvas_detail() == TD_CANVAS_QUAD ? "Fine" : "Normal");
    td_widget_set_text(s_size_btn[3], td_ui_size_name(td_wm_window_size()));
    uint8_t utf8[4];
    int n = td_utf8_encode(td_desktop_pattern(), utf8);
    char ch[5];
    memcpy(ch, utf8, (size_t)n);
    ch[n] = '\0';
    td_widget_printf(s_pattern_label, "Desktop: %s %s%s%s", s_pattern_names[pattern_index()], ch, ch, ch);
}

/* Every change is saved for the current user right away. */
static void changed(void)
{
    update_labels();
    if (td_settings_save())
        td_widget_printf(s_status, "Saved for %.24s.", td_session_user());
    else
        td_widget_set_text(s_status, "Saving is not available here.");
}

static void on_margin(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;

    const td_margin_ops_t *m = td_sysinfo()->margin;

    if (!m || !m->count || !m->set || !m->get)
        return;

    const int n = m->count();

    if (n <= 0)
        return;

    /* CYCLES, like the theme button above it, and for the same reason: a board
     * adds a preset by adding a row to its own table, and this page must not
     * need a layout change to reach it. */
    if (m->set((m->get() + 1) % n))
    {
        update_labels();
        td_widget_printf(s_status, "Saved for %.24s.", td_session_user());
    }
    else
    {
        /* The colour went on the glass and was not remembered -- say which, so
         * a wearer who sees it change and then revert after a reboot is not left
         * guessing. */
        update_labels();
        td_widget_set_text(s_status, "Changed, but could not be saved here.");
    }
}

static void on_theme(td_widget_t *w, void *user)
{
    (void)w;

    /* A BUTTON THAT CYCLES, rather than one checkbox per theme.
     *
     * It was a pair of checkboxes, which meant the third theme added to
     * src/theme.c was unreachable from this page and every further one would have
     * needed another place to put a box in a layout with no spare rows. Cycling
     * costs one widget of space and works for any number of themes, and it is the
     * shape this page already uses for the desktop pattern and the four size
     * buttons.
     *
     * `user` is unused now; the current index is read from the theme itself so
     * there is no second copy of it to fall out of step. */
    (void)user;

    const int next = (td_theme_index() + 1) % td_theme_count();

    td_theme_set(next);
    changed();
}

static void on_ascii(td_widget_t *w, void *user)
{
    (void)user;
    td_set_ascii_mode(td_checkbox_get(w));
    td_full_redraw();
    changed();
}

static void on_icons(td_widget_t *w, void *user)
{
    (void)user;
    td_desktop_set_icons(td_checkbox_get(w));
    changed();
}

static void on_osk(td_widget_t *w, void *user)
{
    (void)user;
    td_osk_follow_focus(td_checkbox_get(w));
    changed();
}

static void on_pattern(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_desktop_set_pattern(s_patterns[(pattern_index() + 1) % PATTERN_COUNT]);
    changed();
}

/* Small -> Medium -> Large -> Small. */
static td_ui_size_t next_size(td_ui_size_t s)
{
    return s == TD_UI_SMALL ? TD_UI_MEDIUM : s == TD_UI_MEDIUM ? TD_UI_LARGE
                                                               : TD_UI_SMALL;
}

static void on_size(td_widget_t *w, void *user)
{
    (void)w;
    switch ((int)(intptr_t)user)
    {
    case 0:
        td_wm_set_icon_size(next_size(td_wm_icon_size()));
        break;
    case 1:
        td_wm_set_start_menu_size(next_size(td_wm_start_menu_size()));
        break;
    case 3:
        td_wm_set_window_size(next_size(td_wm_window_size()));
        break;
    default:
        td_wm_set_taskbar_size(next_size(td_wm_taskbar_size()));
        break;
    }
    changed();
}

/* Pictures: Normal (two pixels a cell) <-> Fine (four). Every window is
 * drawn again, so canvases fit themselves to the new detail. */
static void on_detail(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_canvas_set_detail(td_canvas_detail() == TD_CANVAS_QUAD ? TD_CANVAS_HALF : TD_CANVAS_QUAD);
    td_wm_invalidate();
    changed();
    /* Courier New and Consolas (PuTTY's usual fonts) lack the quadrants. */
    if (td_canvas_detail() == TD_CANVAS_QUAD)
        td_widget_set_text(s_status, "Needs a font like Cascadia Mono");
}

static void on_draw(td_window_t *win, int w, int h)
{
    (void)win;
    (void)w;
    (void)h;
    const td_theme_t *t = td_theme();
    /*
     * THE SIZE ROW'S CAPTIONS ARE DRAWN TEXT, NOT WIDGETS.
     *
     * In the wide layout the four size buttons sit at column 18 and these words
     * label them from column 3. A narrow window moves the buttons to column 1,
     * so the words were drawn UNDERNEATH them and only their tails showed --
     * which is what "… ]icons" and "… ]nu" were. They go to the right of the
     * button on a narrow window.
     */
    const int cap_x = w < 60 ? 12 : 3;

    td_text(1, 7, "Sizes", t->win_fg, t->win_bg, TD_BOLD);
    td_text(cap_x, 8, "Desktop icons", t->win_fg, t->win_bg, 0);
    td_text(cap_x, 9, "Start menu", t->win_fg, t->win_bg, 0);
    td_text(cap_x, 10, "Taskbar", t->win_fg, t->win_bg, 0);
    td_text(cap_x, 11, "Windows", t->win_fg, t->win_bg, 0);
    td_text(cap_x, 12, "Pictures", t->win_fg, t->win_bg, 0);
}

/* The taskbar's edge. Everything geometric follows from td_wm_taskbar_top(),
 * so this only has to set it and let the desktop redraw. */
static void on_bar_top(td_widget_t *w, void *user)
{
    (void)user;
    td_wm_set_taskbar_top(td_checkbox_get(w));
    changed();
    td_full_redraw();
}

static void on_network(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_app_launch("Network");
}

static void on_bluetooth(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_app_launch("Bluetooth");
}

static void on_displays(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_app_launch("Displays");
}

static void on_update(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_app_launch("Software Update");
}

static void on_usb(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_usb_settings_open();
}

static void on_datetime(td_widget_t *w, void *user)
{
    (void)w;
    (void)user;
    td_datetime_open();
}

static void on_close_btn(td_widget_t *w, void *user)
{
    (void)user;
    td_win_close(w->win);
}

static void on_close(td_window_t *win)
{
    (void)win;
    s_win = NULL;

    /* EVERY WIDGET HANDLE GOES WITH THE WINDOW. This page had never cleared any
     * of them: `update_labels()` and the handlers behind every control test
     * these pointers for NULL and then write through them, so a closed window
     * left all of them aimed at freed widgets. Nothing had crashed because every
     * caller runs while the window is open, which is the same "waits for a second
     * caller" shape that the Music window's progress bar turned out to have --
     * worth fixing in both places rather than leaving the next one to find. */
    s_theme_btn = NULL;
    s_margin_btn = NULL;
    s_ascii = NULL;
    s_icons = NULL;
    s_osk_box = NULL;
    s_pattern_label = NULL;
    s_status = NULL;
    s_bar_top = NULL;
    s_detail_btn = NULL;

    for (int i = 0; i < 4; i++)
        s_size_btn[i] = NULL;
}

static void launch(void)
{
    if (td_win_is_open(s_win))
    {
        td_win_focus(s_win);
        return;
    }
    td_window_desc_t d = {
        .title = "Settings",
        .rect = td_rect(-1, -1, 46, 23),
        .on_draw = on_draw,
        .flags = TD_WIN_MOVABLE | TD_WIN_CLOSABLE,
        .on_close = on_close,
    };
    s_win = td_win_create(&d);
    if (!s_win)
        return;

    /*
     * TWO CONTROLS OVERRUN 38 COLUMNS, AND ONE ROW OVERLAPS ITSELF.
     *
     * "On-screen keyboard for text fields" is 38 columns, which is exactly the
     * client -- a widget whose right edge lands ON the last column is inside, so
     * the test only caught it because the checkbox adds its border to the
     * caption and reaches past. And "Displays..." at column 24 shares row 17
     * with "Software update..." at column 1, which is 25 wide and so ends at 25:
     * the two overlap by two columns and Date & time... below them is clear.
     *
     * A narrow window shortens the captions that cannot fit and puts Displays...
     * on a row of its own.
     */
    const bool narrow = td_win_client(s_win).w < 60;

    td_label(s_win, 1, 1, 0, "Theme");
    /* One button where two checkboxes used to be. It sits where the first box
     * was, so nothing below it on this page moves.
     *
     * THE COLUMN IS 10, NOT 3, AND NOT CONDITIONAL ON `narrow`. A checkbox was
     * safe at column 3 because its caption was fixed; a BUTTON resizes itself to
     * its caption plus four and is centred on nothing, so at column 3 under a
     * label at column 1 it covered the label's last three letters -- "Theme"
     * read as "Th". This window's client is 44 columns, so `narrow` is true here
     * and the old conditional placed it at 3 every time. Ten clears any label a
     * five-letter word makes at column 1 and leaves room for the longest theme
     * name ("Classic" makes the button 13 wide, ending at column 22). */
    s_theme_btn = td_button(s_win, 10, 2, "", on_theme, NULL);

    /* THE BOARD'S MARGIN COLOURS, directly under the theme they sit beside.
     *
     * The label names what the control does rather than what it is, because
     * "Margin" alone would not say whether it moved them, hid them or coloured
     * them, and this page has room for one word. */
    if (td_sysinfo()->margin && td_sysinfo()->margin->count &&
        td_sysinfo()->margin->count() > 0)
    {
        td_label(s_win, 1, 3, 0, "Edges");
        s_margin_btn = td_button(s_win, 10, 3, "", on_margin, NULL);
    }
    s_ascii = td_checkbox(s_win, 1, 4, narrow ? "ASCII-only drawing"
                                              : "ASCII-only drawing (no UTF-8)",
                          false, on_ascii, NULL);
    s_icons = td_checkbox(s_win, 1, 5, "Desktop icons", true, on_icons, NULL);
    s_osk_box = td_checkbox(s_win, 1, 6, narrow ? "On-screen keyboard"
                                                : "On-screen keyboard for text fields",
                            false, on_osk, NULL);
    for (int i = 0; i < 4; i++)
        s_size_btn[i] = td_button(s_win, narrow ? 1 : 18, 8 + i, "Medium", on_size,
                                  (void *)(intptr_t)i);
    s_detail_btn = td_button(s_win, narrow ? 1 : 18, 12, "Normal", on_detail, NULL);
    s_bar_top = td_checkbox(s_win, 1, 13, narrow ? "Taskbar at top"
                                                 : "Taskbar at the top of the screen",
                            td_wm_taskbar_top(), on_bar_top, NULL);
    s_pattern_label = td_label(s_win, 1, 14, 0, "");
    td_button(s_win, 3, 15, "Next pattern", on_pattern, NULL);
    if (narrow)
    {
        /* Two per row: the client is at most 44 columns unmaximised and these
         * are 12 to 16 wide each, so a pair fits and four single rows would not
         * -- they ran past the bottom at the window's own size. */
        td_button(s_win, 0, 16, "Network...", on_network, NULL);         /* 0..11 */
        td_button(s_win, 13, 16, "Date/time...", on_datetime, NULL);     /* 13..28 */
        td_button(s_win, 0, 17, "Update...", on_update, NULL);           /* 0..11 */
        td_button(s_win, 13, 17, "Displays...", on_displays, NULL);      /* 13..27 */
        if (td_sysinfo()->bt)
            td_button(s_win, 0, 18, "Bluetooth...", on_bluetooth, NULL);
        if (td_sysinfo()->usb)
            td_button(s_win, 16, 18, "USB...", on_usb, NULL);             /* 16..23 */
    }
    else
    {
        td_button(s_win, 1, 16, "Network...", on_network, NULL);
        td_button(s_win, 16, 16, "Date & time...", on_datetime, NULL);
        td_button(s_win, 1, 17, "Software update...", on_update, NULL);
        td_button(s_win, 24, 17, "Displays...", on_displays, NULL);
        if (td_sysinfo()->bt)
            td_button(s_win, 1, 18, "Bluetooth...", on_bluetooth, NULL);
        if (td_sysinfo()->usb)
            td_button(s_win, 18, 18, "USB...", on_usb, NULL);
    }
    td_button(s_win, 1, -1, "Close", on_close_btn, NULL);
    /* "Close" is 9 columns at x1, so the status starts at 11 or it runs into
     * the button's frame. */
    s_status = td_label(s_win, 11, -1, narrow ? td_win_client(s_win).w - 11 : 33, "");
    td_widget_printf(s_status, "Settings of %.24s", td_session_user());
    update_labels();
}

static const td_app_t s_app = {"Settings", launch, "☼ "};

void td_settings_register(void)
{
    td_app_register(&s_app);
}
