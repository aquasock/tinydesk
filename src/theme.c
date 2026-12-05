/*
 * theme.c - the built-in colour themes and the desktop pattern.
 *
 * Colours are xterm 256-colour palette indexes; 0..15 are the classic
 * ANSI colours (0 black, 1 red, 2 green, 3 yellow/brown, 4 blue,
 * 5 magenta, 6 cyan, 7 light grey, 8..15 the bright versions).
 */
#include "tinydesk/td_wm.h"

static const td_theme_t s_themes[] = {
    {
        .name = "Classic",
        .desktop_fg = 3,
        .desktop_bg = 4,
        .win_fg = 0,
        .win_bg = 7,
        .frame_fg = 8,
        .frame_active_fg = 15,
        .title_fg = 15,
        .title_bg = 6,
        .title_inactive_fg = 7,
        .title_inactive_bg = 8,
        .button_fg = 0,
        .button_bg = 2,
        .focus_fg = 15,
        .focus_bg = 10,
        .input_fg = 15,
        .input_bg = 1,
        .select_fg = 0,
        .select_bg = 6,
        .shadow_fg = 8,
        .shadow_bg = 0,
        .taskbar_fg = 0,
        .taskbar_bg = 7,
        .taskbar_active_fg = 15,
        .taskbar_active_bg = 6,
        .menu_fg = 0,
        .menu_bg = 7,
        .menu_select_fg = 15,
        .menu_select_bg = 6,
        .accent = 1,
        .dim = 8,
        .icon_fg = 15,
        .close_hover_fg = 15,
        .close_hover_bg = 1,
    },
    {
        .name = "Dark",
        .desktop_fg = 24,
        .desktop_bg = 234,   /* a clearly visible teal pattern */
        .win_fg = 252,
        .win_bg = 236,
        .frame_fg = 240,
        .frame_active_fg = 75,
        .title_fg = 231,
        .title_bg = 25,
        .title_inactive_fg = 246,
        .title_inactive_bg = 238,
        .button_fg = 252,
        .button_bg = 239,
        .focus_fg = 231,
        .focus_bg = 31,
        .input_fg = 252,
        .input_bg = 233,
        .select_fg = 231,
        .select_bg = 24,
        .shadow_fg = 236,
        .shadow_bg = 232,
        .taskbar_fg = 250,
        .taskbar_bg = 233,
        .taskbar_active_fg = 231,
        .taskbar_active_bg = 25,
        .menu_fg = 252,
        .menu_bg = 238,
        .menu_select_fg = 231,
        .menu_select_bg = 25,
        .accent = 75,
        .dim = 244,
        .icon_fg = 252,
        .close_hover_fg = 231,
        .close_hover_bg = 160,
    },

    /*
     * AMBER, for a dark display that is not blue.
     *
     * EVERY FILL THAT IS BRIGHT AMBER CARRIES BLACK TEXT, and every fill that is
     * dark carries white. Amber is a bright hue and white on it is unreadable, so
     * the rule is inverted from the Dark theme rather than copied: titles,
     * selections and menu highlights are amber fills with black lettering, while
     * the focused-widget fill and the active taskbar button use a darker burnt
     * orange so the highlight does not shout on a screen this small.
     *
     * THE DESKTOP IS TRUE BLACK AND THE WINDOWS ARE GREY, which is the split that
     * matters on this panel and took two cycles to find. Black is `#000000`, index
     * 16, on the AMOLED argument that a black pixel is a pixel that is switched
     * off -- no power, and deeper than any grey. THE WINDOW BODY IS THEN THE GREY,
     * #303030, so every window reads as a lit panel floating on a dark screen
     * rather than as a slightly lighter rectangle on an almost-black one. The
     * first version had both near-black and the result was a window that could not
     * be told from its own shadow.
     *
     * WHAT USES WIN_BG IS EXACTLY THE TRANSPORT: the three band buttons, the
     * progress bar and the volume slider all draw on `win_bg`, so this one value
     * is the field around every control in the Music window. Lists and text boxes
     * use `input_bg` (index 233, #121212) and stay dark, which leaves the library
     * as a recessed well in a grey frame rather than every surface at one value.
     *
     * THE SHADOW BASE IS #1C1C1C, LIGHTER THAN THE WINDOW AND DARKER THAN NOTHING:
     * a shadow on a true-black desktop has to be a grey that exists, or it is
     * black-on-black and invisible.
     *
     * THE RED STAYS RED. close_hover_bg is the one place a colour means something
     * rather than decorating, and a close button that turns amber would read as a
     * normal control.
     */
    {
        .name = "Amber",
        .desktop_fg = 94,             /* #875F00, dim amber pattern */
        .desktop_bg = 16,             /* #000000, true black: the pixel is off */
        .win_fg = 252,
          /* The theme's own slot, not a palette entry: the window body has to
         * match the margin buttons' face exactly, and that colour (#382008, a
         * very dark brown) is not in the standard palette at any lightness. The
         * port defines what this index renders as -- see TD_THEME_COLOUR_SLOT.
         *
         * A PORT THAT DOES NOT DEFINE THE SLOT renders the standard palette's
         * colour for 46, which is bright green. That is the cost of an exact
         * colour in an index-only colour system, and it is paid only by a port
         * that enables this theme: the watch defines the slot from its margin
         * preset, and the desktop's own defaults never name it. */
        .win_bg = TD_THEME_COLOUR_SLOT,
        .frame_fg = 240,
        .frame_active_fg = 214,       /* #FFAF00 */
        .title_fg = 16,               /* black on amber */
        .title_bg = 214,
        .title_inactive_fg = 246,
        .title_inactive_bg = 238,
        .button_fg = 252,
        .button_bg = 239,
        .focus_fg = 16,
        .focus_bg = 166,              /* #D75F00, burnt orange, quieter */
        .input_fg = 252,
        .input_bg = 233,
        .select_fg = 16,
        .select_bg = 214,
        .shadow_fg = 236,
        .shadow_bg = 234,             /* #1C1C1C, so a shadow reads on black */
        .taskbar_fg = 250,
        .taskbar_bg = 233,
        .taskbar_active_fg = 16,
        .taskbar_active_bg = 166,
        .menu_fg = 252,
        .menu_bg = 238,
        .menu_select_fg = 16,
        .menu_select_bg = 214,
        .accent = 214,                /* #FFAF00: progress + volume fill */
        .dim = 244,
        .icon_fg = 252,
        .close_hover_fg = 231,
        .close_hover_bg = 160,
    },
};

#define THEME_COUNT ((int)(sizeof(s_themes) / sizeof(s_themes[0])))

static int s_current = TD_THEME_DEFAULT;
static uint32_t s_pattern = 0x2591;   /* light shade */
static bool s_icons = true;

const td_theme_t *td_theme(void)
{
    return &s_themes[s_current];
}
int td_theme_count(void)
{
    return THEME_COUNT;
}
int td_theme_index(void)
{
    return s_current;
}

const td_theme_t *td_theme_get(int index)
{
    if (index < 0 || index >= THEME_COUNT)
        return NULL;
    return &s_themes[index];
}

void td_theme_set(int index)
{
    if (index < 0 || index >= THEME_COUNT)
        return;
    s_current = index;
    td_wm_invalidate();
}

void td_desktop_set_pattern(uint32_t ch)
{
    s_pattern = ch ? ch : ' ';
    td_wm_invalidate();
}

uint32_t td_desktop_pattern(void)
{
    return s_pattern;
}

void td_desktop_set_icons(bool on)
{
    s_icons = on;
    td_wm_invalidate();
}

bool td_desktop_icons(void)
{
    return s_icons;
}
