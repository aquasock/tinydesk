/*
 * td_widgets.h - the v1 widget set: label, button, checkbox, textbox, list,
 * progress bar, slider, scrollbar, and the message box helper.
 *
 * Widget positions are relative to the window's client area. A negative x
 * or y is measured from the right / bottom edge (y = -1 is the last row).
 * A width or height <= 0 extends to that many cells before the right /
 * bottom edge, so td_list(win, td_rect(0, 0, 0, -2), ...) fills the window
 * except for two rows at the bottom. Such widgets follow window resizes.
 */
#ifndef TD_WIDGETS_H
#define TD_WIDGETS_H

#include <stdbool.h>
#include <stdint.h>

#include "td_wm.h"

typedef enum
{
    TD_WT_LABEL,
    TD_WT_BUTTON,
    TD_WT_CHECKBOX,
    TD_WT_TEXTBOX,
    TD_WT_LIST,
    TD_WT_PROGRESS,
    TD_WT_SCROLLBAR,
    TD_WT_TOUCHART,
    TD_WT_SLIDER,
} td_widget_type_t;

/*
 * THE FLOOR FOR A CONTROL A FINGER MAY AIM AT, IN CELLS.
 *
 * The desktop's cell is 8x16 px on this port, which is why a touch on the
 * framebuffer normally does nothing at all: a one-row control is a 16-pixel
 * target, and a finger that has to land inside 16 px misses as often as it
 * hits. A touch-art widget exists to be the exception, so it declares the size
 * it needs rather than hoping every caller remembers -- td_touchart() refuses
 * art smaller than this and says so on the console.
 *
 * 64 px square is the smallest thing that is comfortable rather than merely
 * possible, and it is larger than the 41 px margin columns this port already
 * asks thumbs to use.
 */
#define TD_TOUCHART_MIN_ROWS 4
#define TD_TOUCHART_MIN_COLS 8
/* Room for the art itself. Rows are NUL-terminated strings. */
#define TD_TOUCHART_MAX_ROWS 8
#define TD_TOUCHART_MAX_COLS 24

typedef enum
{
    TD_ALIGN_LEFT,
    TD_ALIGN_CENTER,
    TD_ALIGN_RIGHT
} td_align_t;

/* Colour value meaning "use the theme". */
#define TD_COLOR_DEFAULT (-1)

typedef void (*td_widget_fn)(td_widget_t *w, void *user);

/* Return the text of list item `index`. *fg may be set to a palette colour
 * for this item (it starts as TD_COLOR_DEFAULT). */
typedef const char *(*td_list_item_fn)(td_widget_t *w, int index, int *fg, void *user);

/* A widget. Read the fields freely; change them through the functions. */
struct td_widget
{
    bool used;
    uint8_t type;
    uint8_t align;
    bool focusable;
    bool visible;
    bool pressed;            /* button held down with the mouse */
    bool secret;             /* textbox: show '*' instead of the text */
    td_rect_t rect;          /* relative to the client area (see above) */
    td_window_t *win;
    td_widget_t *next;
    char text[TD_TEXT_MAX];  /* label / caption / textbox contents (see td_widget_text) */
    char *ext;               /* textbox: a longer buffer of the app's own, or NULL */
    int ext_cap;             /* its size in bytes */
    int value;               /* checked, percent, selected item, cursor */
    int scroll;              /* first visible item / column */
    int count;               /* list item count */
    int maxlen;              /* textbox maximum length in bytes */
    int fg, bg;              /* TD_COLOR_DEFAULT or a palette index */
    td_widget_fn on_activate;
    td_list_item_fn get_item;
    td_widget_t *target;     /* scrollbar: the list it controls */
    uint32_t last_click_ms;  /* list double-click detection */
    void *user;
    /* A list with several selected items (td_list_set_multi). */
    bool multi;
    bool band;               /* the press started selecting by dragging */
    int anchor;              /* where Shift+click and a drag select from */
    uint8_t *marks;          /* one bit per item, from the heap */
    int marks_cap;           /* items it has room for */
    /* touch-art: the drawing, and how much of the rect it fills. NULL and 0
     * for every other widget type. */
    const char *const *art;
    uint8_t art_rows;
    uint8_t art_cols;
};

/* Static or dynamic text. width <= 0 means "to the right edge". */
td_widget_t *td_label(td_window_t *win, int x, int y, int width, const char *text);

/* Push button drawn as "[ caption ]"; fn runs on click, Enter or Space. */
td_widget_t *td_button(td_window_t *win, int x, int y, const char *caption,
                       td_widget_fn fn, void *user);

/* "[x] caption" toggle; fn runs after every change. */
td_widget_t *td_checkbox(td_window_t *win, int x, int y, const char *caption,
                         bool checked, td_widget_fn fn, void *user);

/* Single-line text entry; fn runs when Enter is pressed. */
td_widget_t *td_textbox(td_window_t *win, int x, int y, int width, int maxlen,
                        td_widget_fn fn, void *user);

/* Pasted text (TD_EV_PASTE) into the window's focused text box; false if
 * no text box has the focus. */
bool td_widgets_paste(td_window_t *win);

/* Scrollable list. get_item supplies the text, fn runs on Enter or
 * double-click. Set the number of items with td_list_set_count(). */
td_widget_t *td_list(td_window_t *win, td_rect_t rect, td_list_item_fn get_item,
                     td_widget_fn fn, void *user);

/* Horizontal bar, 0..100 %. */
td_widget_t *td_progress(td_window_t *win, int x, int y, int width);

/* Vertical scrollbar that follows and controls `target` (a list). */
td_widget_t *td_scrollbar(td_window_t *win, int x, int y, int height, td_widget_t *target);

/*
 * A LABEL WITH A TOUCH REGION OVER IT: art drawn as text, and taps that reach it.
 *
 * THE ONLY WIDGET A TOUCH ON THE FRAMEBUFFER CAN REACH. The desktop is not a
 * touch surface -- see touch.c -- because a cell is 8x16 px and a one-row
 * control is a 16-pixel target. This type exists to be the exception rather
 * than to abolish the rule: it is defined in CELLS BY CELLS (art of
 * `rows` strings, `cols` wide, so the widget's rect is exactly that), it
 * refuses to be created under TD_TOUCHART_MIN_ROWS by TD_TOUCHART_MIN_COLS,
 * and the window manager routes a framebuffer touch only to a point this type
 * covers. Everything else on the desktop stays as unreachable by finger as it
 * was, which is the property that kept a finger on the grid from selecting
 * list rows and dragging windows.
 *
 * IT DOES NOT TAKE FOCUS, AND THAT IS NOT AN OPTION -- IT IS WHAT THE TYPE IS
 * FOR. It is drawn in the window's own text colours and appears in no tab order,
 * so a tap on it leaves the keyboard where the wearer left it: a transport
 * button that stole focus forced a person to tab back to the file list before
 * choosing another track. The widget layer already derives all of that from one
 * flag, so this is the state a scrollbar is in -- drawn, clickable, not part of
 * the tab order -- rather than a new mode.
 *
 * THE TRADE: the keyboard cannot reach it. Its `fn` runs on click or touch only.
 * Where a control is wanted on the keyboard too, put a normal button beside it;
 * a control reachable by two routes also wants them to agree about focus, which
 * is the coupling this type avoids.
 *
 * `art` must outlive the window: it is the caller's static storage, like a
 * caption. Rows shorter than `cols` are space-filled, and a row wider than the
 * widget is clipped rather than wrapping -- art that wrapped would draw outside
 * its own rect and the hit test would disagree with the picture.
 */
td_widget_t *td_touchart(td_window_t *win, int x, int y, const char *const *art,
                         int rows, td_widget_fn fn, void *user);

/* Replace a touch-art widget's drawing, and its size with it. False when the
 * alternative is under the size floor or the widget is not a touch-art. */
bool td_touchart_set_art(td_widget_t *w, const char *const *art, int rows);

/*
 * Is a touch-art control covering this CLIENT point? Asked by the port's touch
 * driver before a framebuffer touch becomes a pointer event, so that a finger
 * can reach these and nothing else. A hidden widget is not a target.
 */
bool td_widgets_touch_hit(td_window_t *win, int cx, int cy);

/* Common setters. */
void td_widget_set_text(td_widget_t *w, const char *text);

/* The widget's text ("" for NULL): use it instead of w->text, which is
 * empty for a text box with its own buffer. */
const char *td_widget_text(const td_widget_t *w);

/* Give a text box a buffer of the app's own, longer than TD_TEXT_MAX (for
 * a URL, say). The buffer must live as long as the window; its contents
 * become the text, and maxlen becomes cap - 1. */
void td_textbox_set_buffer(td_widget_t *w, char *buf, int cap);
void td_widget_printf(td_widget_t *w, const char *fmt, ...);
void td_widget_set_align(td_widget_t *w, td_align_t align);
void td_widget_set_color(td_widget_t *w, int fg, int bg);
void td_widget_set_visible(td_widget_t *w, bool visible);
void td_widget_focus(td_widget_t *w);

/* Absolute screen rectangle of a widget (resolves <= 0 sizes). */
td_rect_t td_widget_rect(const td_widget_t *w);

/* Checkbox. */
bool td_checkbox_get(const td_widget_t *w);
void td_checkbox_set(td_widget_t *w, bool checked);

/* Progress bar. */
void td_progress_set(td_widget_t *w, int percent);

/*
 * Slider: a horizontal control holding an integer 0..100, drawn as a filled
 * track with the value written at its right end.
 *
 * IT IS FOCUSABLE, so Tab reaches it like any other control, and the arrow keys
 * move it in steps of TD_SLIDER_STEP -- Left down, Right up, Home to 0 and End to
 * 100, every result clamped into range. A slider that could not be reached from
 * the keyboard would be a control only a mouse could use, which on the watch is
 * a control nobody could use: the desktop's framebuffer is not a touch surface.
 *
 * THE CALLBACK IS THE SAME ONE A BUTTON TAKES and runs on every change, so the
 * app sees each step rather than only the value it reads back later. `value` is
 * the new percentage.
 *
 * `percent` is where the slider starts, clamped. It holds what the caller asked
 * for; interpreting it (a taper law, a device register) belongs to the app, so
 * this widget knows nothing about loudness.
 */
#define TD_SLIDER_STEP 10

td_widget_t *td_slider(td_window_t *win, int x, int y, int width, int percent,
                       td_widget_fn fn, void *user);
int td_slider_get(const td_widget_t *w);

/* Set the value without running the callback, for an app redrawing its own
 * state (a device that reports a different value, say). */
void td_slider_set(td_widget_t *w, int percent);

/* List. */
void td_list_set_count(td_widget_t *w, int count);
int td_list_selected(const td_widget_t *w);
/* Restore a live list without scrolling its selection into view. -1 clears
 * selection when the previously selected object has disappeared. */
void td_list_set_view(td_widget_t *w, int selected, int scroll);
void td_list_select(td_widget_t *w, int index);

/* Several selected items, as in a file manager: a click selects one item,
 * Ctrl+click adds or removes one, Shift+click (and Shift+Up / Down)
 * selects from the last clicked item, Ctrl+A all, Space toggles the
 * current one. Dragging from an item that is not selected selects the rows
 * dragged over; dragging from a selected one drags the selection (drag
 * and drop: td_window_desc_t on_drag_start / on_drag_more). td_list_selected() stays the current
 * item. Off by default; a list without it has just the current item
 * selected. */
void td_list_set_multi(td_widget_t *w, bool on);
bool td_list_marked(const td_widget_t *w, int index);
void td_list_mark(td_widget_t *w, int index, bool on);
void td_list_mark_all(td_widget_t *w, bool on);
int td_list_marked_count(const td_widget_t *w);

/* Type-ahead: the next item after `from` (wrapping round, -1 starts at the
 * top) whose name begins with the letter or digit `key`, ignoring case and
 * any leading symbols ("[/ ", a glyph); -1 if none. A list, the desktop's
 * icons and the start menu jump there when a letter is typed, so pressing F
 * again and again goes round the items starting with F. */
int td_type_ahead(int count, int from, uint32_t key, const char *(*name)(int index, void *user), void *user);

/* Modal message box. `buttons` is a '|' separated list such as "OK" or
 * "Yes|No". fn receives the index of the chosen button, or -1 for Esc.
 * Returns the dialog window (or NULL). */
td_window_t *td_msgbox(const char *title, const char *text, const char *buttons,
                       void (*fn)(int button, void *user), void *user);

/* Modal one-line text prompt with OK / Cancel. fn runs with the entered
 * text when OK or Enter is pressed (not on Cancel / Esc). */
td_window_t *td_inputbox(const char *title, const char *prompt, const char *initial,
                         void (*fn)(const char *text, void *user), void *user);

/* The same for passwords: the typed text is shown as '*'. */
td_window_t *td_passwordbox(const char *title, const char *prompt,
                            void (*fn)(const char *text, void *user), void *user);

/* --- used by the window manager ------------------------------------- */

#endif /* TD_WIDGETS_H */
