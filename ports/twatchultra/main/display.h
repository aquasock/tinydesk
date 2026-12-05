/*
 * display.h - the T-Watch Ultra's 410x502 AMOLED as a terminal.
 *
 * The panel is a CO5300 on a four-lane QSPI bus. ESP-IDF 5.3's esp_lcd panel
 * IO has no quad mode, so this port drives the bus with the SPI master driver
 * directly and the CO5300 command set by hand. That is the one part of this
 * port that is not modelled on ports/crowpanel7.
 *
 * The desktop's output goes into a td_vterm, and a task paints its cells onto
 * the panel: 8x16 pixels, 40 across and 26 down in the area the glass offers.
 *
 * WHY 320x400 AND NOT 410x502. The glass is 410x502 with 45-degree chamfers,
 * so the corners are not addressable as a rectangle. 320x400 is the largest
 * rectangle that fits inside the visible area, and it is what the Escapement
 * project measured and used for its own Linux framebuffer. The panel window
 * below is set to the same sub-rectangle rather than to the full glass so the
 * offsets match what the driver writes.
 *
 * This build adds one row below that rectangle, for 40x26: see the note on
 * DISPLAY_H below. DISPLAY_W is still 320.
 */
#ifndef TWATCH_DISPLAY_H
#define TWATCH_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define DISPLAY_W         320
#define DISPLAY_H         416
#define DISPLAY_MAX_COLS  (DISPLAY_W / 8)    /* 40 */
#define DISPLAY_MAX_ROWS  (DISPLAY_H / 16)   /* 26 */
#define DISPLAY_MAX_CELLS (DISPLAY_MAX_COLS * DISPLAY_MAX_ROWS)

/* Where the framebuffer sits on the 410x502 glass. The panel is
 * addressed in glass coordinates, so anything that converts between the two
 * needs these: the display driver adds them when it writes a pixel, and the
 * touch driver subtracts them to turn a reported touch into a cell. Without
 * the subtraction every touch is 45 px off and scaled as though the desktop
 * were the whole glass.
 *
 * EXPERIMENT: 40 x 26, one row (16 px) taller than the 400 px that was
 * measured as the largest unclipped rectangle, added at the BOTTOM -- the top
 * stays at 45 and the framebuffer now runs to 461 instead of 445.
 *
 * The safe rectangle is 45 inset on every side, so its bottom edge is at
 * 502 - 45 = 457, and the new row's last 4 px are past it. That is the point
 * of the experiment: they may be inside the visible glass anyway, since the
 * chamfers cut the corners rather than the middle of the edges. Set
 * DISPLAY_H back to 400 to undo. */
#define DISPLAY_ORIGIN_X  45        /* (410 - 320) / 2 */
#define DISPLAY_ORIGIN_Y  45        /* top edge, unchanged */

/* The glass itself. The touch controller reports the panel's own resolution,
 * not the framebuffer's -- 410x502, measured (TCH-006) -- so this is what its
 * attribute register is checked against. */
#define DISPLAY_PANEL_W   410
#define DISPLAY_PANEL_H   502

/* The controller's RAM starts 22 columns to the LEFT of the visible glass, so a
 * column written to the panel needs this added (LCD-004: the first column of a
 * window is swallowed). Everything outside the framebuffer -- the button bars
 * and the margins -- works in these controller coordinates, which is also what
 * the touch controller reports. */
#define PANEL_COL_OFFSET  22

/* The cells the panel shows (after display_init()). */
int display_cols(void);
int display_rows(void);

/* Called with the terminal's answers (to the desktop's size and status
 * queries); they go back to the desktop as input. */
typedef void (*display_reply_fn)(const char *data, int len);

/* Panel, terminal and painting task; false on error. */
bool display_init(display_reply_fn reply);

/*
 * Whether display_init() draws the red/green/blue boot bands. Default OFF.
 *
 * THE BANDS ARE A BRING-UP INSTRUMENT, not decoration: they prove the panel is
 * lit before anything else paints, which is the only way to tell a dark panel
 * apart from a controller that is drawing into memory nobody can see. Three
 * display faults in this project reported success while drawing nothing, so the
 * bands earn their place.
 *
 * But they FLASH: display_init() pushes them, then `panel_fill(0)` blacks the
 * whole panel a moment later, so the wearer sees roughly a hundred milliseconds
 * of colour at every boot. Now that both personalities boot cleanly they are
 * noise on both paths, so the default is OFF and `board.conf`'s
 * `lcd.boot_pattern = 1` turns them back on for a panel fault -- no rebuild.
 *
 * Call before display_init().
 */
void display_boot_pattern(bool on);

/* What to call when the terminal receives a BEL.
 *
 * The renderer owns the vterm, so it is the only thing that can install this;
 * the port decides what a beep means. After display_init(), because the vterm
 * is initialised there and an earlier call would be overwritten. */
void display_set_bell(void (*fn)(void *user), void *user);

/* Feed terminal output. Bytes are parsed into the td_vterm and the painter is
 * woken; nothing is drawn on this call. */
void display_write(const uint8_t *buf, int len);

/* Sixel and pictures: not implemented, so the desktop is told it has no
 * picture support and falls back to text. The signatures must exist because
 * link.c registers them. */
bool display_picture(void *user, int x, int y, const uint8_t *pixels, int w, int h);
bool display_picture_rgb(void *user, int x, int y, const uint16_t *pixels, int w, int h);

/*
 * Push a picture that the caller converts as it goes, so no full RGB565 image
 * has to exist in memory first.
 *
 * display_picture_rgb() needs the whole picture in one buffer, writes it into
 * the framebuffer (260 KB, in PSRAM) and then reads it back out to fill the
 * transmit band. Measured on the NES at 19 fps, that round trip cost 37 ms of
 * a 53 ms frame: the bitmap was copied in and immediately copied out again, and
 * both halves crossed the PSRAM bus. This entry point exists so a caller that
 * already holds something cheaper than a converted frame -- palette indices,
 * a packed bitplane, a generator -- can hand over one row at a time instead.
 *
 * The callback fills `n` pixels starting at source column `col` of source row
 * `row`, into `dst`, ALREADY IN PANEL BYTE ORDER: the panel wants each 16-bit
 * pixel high byte first, so a native RGB565 value has to be swapped before it
 * lands in the transmit buffer. Doing that in the callback costs nothing when
 * the values come from a palette that was swapped once, whereas asking this
 * side to swap afterwards means a second pass over the band in the hot path.
 * `display_swap16()` is here for callers that have no table to pre-swap.
 *
 * REFUSES, returning false, unless display_pixels_claim(true) is in force. See
 * the definition for why that is a precondition rather than a suggestion; the
 * caller is expected to fall back to display_picture_rgb().
 */
typedef void (*display_row_fn)(void *ctx, int row, int col, uint16_t *dst, int n);

bool display_picture_rows(void *ctx, int x, int y, int w, int h, display_row_fn fn);

/* Where pushes spend their time, for turning "the blit is push-bound" into
 * numbers. Reset before a measurement, read after it. */
void display_push_stats_reset(void);

/*
 * Bands the driver skipped because another writer held the SPI bus, and the
 * worst single wait for that bus in milliseconds. Both are cumulative since the
 * last display_push_stats_reset().
 *
 * A refusal costs one band of one frame. A LONG WAIT is the interesting one: it
 * is what a stalled blitter would show, and it names the bus rather than leaving
 * a lost second unexplained. The strip in the panel's top rows pushes on its own
 * task once a minute, so this is the instrument that answers whether a stall and
 * the strip coincide.
 */
void display_bus_stats(uint32_t *misses, uint32_t *wait_max_us);

/* Where the most recent panel push is, and how long ago it got there.
 *
 * 0 idle, 1 waiting for the device lock, 2 lock held, 3 window programmed,
 * 4 inside the pixel stream, 5 finished. Read from a task other than the pusher,
 * which is the only way to see a hang inside a call that never returns. */
uint8_t display_bus_phase(int64_t *age_ms);

/* Microseconds spent inside the row callback by display_picture_rows() since the
 * last reset. The conversion cost measured directly, rather than inferred by
 * subtracting the push from the blit. */
int64_t display_convert_us(void);
void display_push_stats(int64_t *us_window, int64_t *us_xmit, uint32_t *pushes);

/* Byte-swap a pixel into the order the panel expects on the wire. */
static inline uint16_t display_swap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

/*
 * Claim or release the framebuffer for an app that draws pixels.
 *
 * While claimed the desktop's paint task does not paint, so a blitted image
 * survives cursor blinks and taskbar ticks. On release the painter repaints the
 * whole screen, because by then the glass holds a picture rather than the cells
 * it was tracking.
 *
 * An app that owns the screen MUST claim before its first blit and release when
 * it exits or hands the screen back, or the two writers fight: the painter will
 * repaint cells over the image, which looks like the console bleeding through.
 */
void display_pixels_claim(bool on);
bool display_pixels_claimed(void);

/*
 * Paint the whole framebuffer one colour and push it.
 *
 * The other half of claiming the screen. A blit only writes the rectangle it is
 * given, so whatever the desktop painter left in the framebuffer outside it
 * stays -- and once ownership is claimed, nothing will ever overwrite it. On
 * the glass that is the app sitting on top of the console it was launched
 * from, with the shell's text still legible around the picture.
 *
 * The glass margins are untouched: the button bars and key columns live outside
 * the framebuffer in controller coordinates and are painted once at init, so
 * the watch's own controls keep working while an app owns the screen.
 *
 * Call ONLY after display_pixels_claim(true) -- the painter must not be using
 * s_tx when this flushes (DSP-001, DSP-005).
 */
bool display_fill(uint16_t colour);

/*
 * Paint the terminal's block cursor on the glass, or leave the cell alone.
 *
 * OFF by default, and that is the fix for a long-standing artifact: the render layer
 * shows and homes the cursor when it leaves a full-screen screen, which leaves
 * `cursor_visible` true at cell (0,0), and the painter draws the cursor by inverting
 * the cell's colours -- a solid light block, exactly one character, in the top-left
 * corner of the framebuffer, that stays there.
 *
 * Nothing on this port needs a block cursor: the desktop draws cells and a terminal
 * window's caret is the shell's own content. Call with true only for a screen that
 * genuinely wants a text caret.
 */
void display_cursor_draw(bool on);

/*
 * How the tearing-effect synchronisation is doing, for a status line.
 *
 * `edges` counts interrupts from the panel, `waits` the pictures that asked for a frame
 * boundary, `timeouts` the waits that gave up, and `wait_max_us` the longest successful
 * one. The pair that matters is edges against waits: ZERO EDGES WITH A NON-ZERO TIMEOUT
 * COUNT means the pin is not delivering and every push is paying the full timeout, which
 * is a fault the frame rate alone would not name. Any pointer may be NULL.
 */
void display_te_stats(uint32_t *edges, uint32_t *waits, uint32_t *timeouts,
                      uint32_t *wait_max_us);

/*
 * What the margin buttons say, and by implication what they do.
 *
 * DESKTOP is the default: the columns carry their key names and the strip
 * carries Tab, Enter and Ctrl+Q, matching what pressing them sends.
 *
 * APP is for while an application owns the screen. The columns go blank and the
 * strip shows a degree circle, because under ownership touch.c refuses the
 * margins outright -- they are wired to a guest application in the next cycle --
 * and a label naming a key that is no longer sent is the label/duty
 * disagreement edges.h exists to prevent.
 *
 * The glass outside the framebuffer is never blanked as a side effect of
 * display_fill(): these are separate, and the margins stay painted in both
 * modes, only with different text.
 */
typedef enum
{
    DISPLAY_MARGINS_DESKTOP = 0,
    DISPLAY_MARGINS_APP,
} display_margins_t;

/*
 * Set the mode and repaint the margins.
 *
 * CALL ONLY AS THE SOLE WRITER OF THE GLASS: from display_init(), before the
 * paint task exists, or just after display_pixels_claim(true). It paints
 * synchronously because the transition into APP happens while the painter is
 * suppressed and a request left for the painter would be dropped exactly then.
 * See the definition for the whole argument.
 */
void display_margins_set(display_margins_t mode);
display_margins_t display_margins_get(void);

/*
 * Relabel one column button while an app owns the screen, and repaint that
 * column. col is 0 (left) or 1 (right); an empty label restores the default from
 * edges.h.
 *
 * For the toggles whose meaning changes: Pause/Resume, the current Speed, Sound
 * on or off. Same sole-writer requirement as display_margins_set().
 */
void display_margin_label(int col, int index, const char *text);

/*
 * Set a WHOLE COLUMN's labels and repaint it ONCE.
 *
 * `texts` is COL_N strings; a NULL or empty entry clears that slot's override, as
 * display_margin_label() does.
 *
 * WHY THIS EXISTS rather than COL_N calls to display_margin_label(). Each of those
 * repaints the entire column, so relabelling five slots would push 46x417 pixels
 * five times AND show the change as a cascade -- the first word gone, then the
 * second, each about 14 ms apart, which on the glass reads as the column coming
 * apart rather than as one state change. This sets every override under one lock
 * and then paints the column once.
 *
 * Built for the Hold button, whose whole point is that five labels change together.
 * Same sole-writer requirement as display_margin_label().
 *
 * `last_slot` IS A STOP, NOT TIDINESS. The column's window can sit over a control the
 * app has drawn -- on the Game Boy, A's right 22 px are under the right column at rows
 * 341..414, which belong to slots 3 and 4. Repainting the full height there covers A,
 * and the app then has to draw it again, which the operator saw as the clipped edge
 * being clipped again and redrawn on every press of Hold. Passing the last slot whose
 * words actually changed stops the window above A and leaves it untouched. Pass
 * COL_N - 1 for the full column, and remember that a full repaint needs the app's
 * controls redrawn afterwards.
 */
void display_margin_labels(int col, const char *const *texts, int last_slot);

/*
 * Nudge one column slot's label vertically by `dy` pixels, positive is down the
 * glass; 0 restores the centred position. For a short word at the top of a
 * column, whose centring leaves more slack above than the eye wants.
 *
 * Same sole-writer rule as display_margin_label(), and the same column numbering
 * (0 left, 1 right). The bottom strip has no nudge: its bars are laid out
 * horizontally and centred, which is the case centring is right for.
 */
void display_margin_label_dy(int col, int index, int dy);

/*
 * Relabel one bottom-strip bar while an app owns the screen, and repaint the
 * strip. index is 0..2, left to right; an empty label restores the edges.h
 * default. Same sole-writer requirement as display_margins_set().
 *
 * Separate from display_margin_label() because the strip has its own table in
 * edges.h (the Tamagotchi's), which an app cannot reach through the column
 * overrides.
 */
void display_margin_btn_label(int index, const char *text);

/*
 * The colours the margin buttons are painted with: face, border and label.
 * Any pointer may be NULL. For an app drawing its own controls on the
 * framebuffer, so its furniture matches the margins rather than approximating
 * them.
 */
void display_margin_colours(uint16_t *fill, uint16_t *edge, uint16_t *label);

/*
 * Set those colours, in RGB565, and repaint the margins at once.
 *
 * `label` of 0 keeps the terminal's own label colour; any other value replaces
 * it. The painter redraws whole columns rather than diffing, so this is safe to
 * call from the desktop's task but not from an interrupt.
 *
 * The values are raw RGB565 rather than palette indices because the margins are
 * drawn straight to the panel, outside the framebuffer's 256-colour space.
 */
void display_margin_colours_set(uint16_t fill, uint16_t edge, uint16_t label);

/*
 * Define what the theme's reserved palette slot renders as, in RGB565, and
 * redraw. 0 clears it.
 *
 * For a theme colour that has to be an EXACT value: the desktop stores a cell's
 * colour as a 256-colour index, so a theme field can only name a palette entry,
 * and the palette is a fixed cube with no very dark browns or similar in it. The
 * theme names the reserved index (TD_THEME_COLOUR_SLOT) and the port says here
 * what that index means.
 */
void display_theme_colour_set(uint16_t rgb565);

/*
 * Remove or restore a slot's button graphic. col is 0 left, 1 right, 2 bottom
 * strip. With on == false the slot paints black and only its label appears.
 * Same sole-writer requirement as display_margins_set().
 */
void display_margin_chrome(int col, int index, bool on);

/*
 * How many column slots this app draws, out of COL_N. The buttons keep their
 * shared geometry and the column below the last one is painted black, so an app
 * can claim the space under them for its own controls. Defaults to COL_N; pass
 * COL_N to restore.
 */
void display_margin_column_slots(int n);

/*
 * IS THIS SLOT A LIVE BUTTON?
 *
 * A slot that is not drawn must not act. The painter and the touch driver were
 * deciding that separately -- the painter from `s_col_n` and `s_nochrome`, the
touch driver from nothing at all -- so an app that hid slots left them live: the
 * boxes vanished and a finger on the black glass underneath still sent a key and
 * still buzzed. Reported on the NES, where the blank slots sit right beside the
 * drawn d-pad and fired while the operator was testing it.
 *
 * One predicate, asked by both, so "not drawn" and "not live" are the same fact
 * rather than two that can disagree (the fault TCH-011 records for ownership).
 * `col` is 0 left, 1 right, 2 bottom strip.
 */
bool display_margin_slot_live(int col, int index);

/*
 * Give the bottom strip twice its drawn height as a touch target.
 *
 * OPT-IN PER APP, NOT DERIVED FROM OWNERSHIP, and that distinction is the whole
 * point. The doubled area reaches framebuffer rows 375..415 -- which the
 * Tamagotchi leaves empty because its picture ends at row 361, and which the
 * Pokemon Mini's d-pad and the NES's A and B circles occupy. Those two hit-test
 * their drawn controls and would win, but the Pokemon Mini does not hit-test
 * anything yet, so a taller strip there would fire Shake, A and B from a finger on
 * its d-pad.
 *
 * So an app says what it wants and the other two say nothing. Cleared by
 * display_margins_set(DISPLAY_MARGINS_DESKTOP) so an app cannot leave the glass
 * more eager than it found it.
 */
void display_margin_strip_tall(bool tall);
bool display_margin_strip_is_tall(void);

/*
 * Push a picture in PANEL coordinates, without the framebuffer's clip.
 *
 * display_picture_rows() stops at the 320x416 framebuffer; the glass is 502 rows
 * tall and the 41 rows below it are visible and addressable -- that strip already
 * carries the bottom margin buttons. This is the same row-callback push with the
 * clip moved to the panel's own bounds, for an app drawing furniture that should
 * reach the edge of the glass.
 *
 * cx, cy are panel coordinates: x from PANEL_COL_OFFSET, y from 0. From
 * framebuffer coordinates, add FB_X + PANEL_COL_OFFSET to x and FB_Y to y. The
 * callback's `row` is counted from the region's top.
 *
 * Requires display_pixels_claim(true).
 */
bool display_panel_rows(int cx, int cy, int w, int h, display_row_fn fn);

/*
 * Push a caller's pixels to a panel rectangle, with NO ownership requirement.
 *
 * For furniture that lives OUTSIDE the framebuffer and must remain visible while
 * an app owns the glass -- the status strip in rows 1..43 is the first user. The
 * caller supplies the pixels, so there is no shared buffer to race, and the push
 * is atomic against other writers because every band programs its window inside
 * one SPI bus acquisition.
 *
 * Controller coordinates: x from PANEL_COL_OFFSET, y from 0. The rectangle must
 * be entirely on the glass; a clipped one is refused rather than truncated.
 * Pixels must already be in the panel's byte order.
 */
bool display_panel_push(int cx, int cy, int w, int h, const uint16_t *pixels);

/*
 * Compare the framebuffer against the cell grid, and the grid against what the
 * painter believes it has drawn.
 *
 * fb_bad counts cells whose pixels in the framebuffer differ from what the grid
 * says they should be -- a painting or flushing fault in display.c. shown_bad
 * counts cells where the painter's record disagrees with the grid -- a fault
 * outside this file, in whatever failed to write the cells back.
 *
 * Returns -1 in either count when there is no framebuffer.
 */
void display_check_cells(int *fb_bad, int *shown_bad, int *first_col, int *first_row);

/*
 * Repaint the entire screen from the cell grid, in bands.
 *
 * THE DISCRIMINATOR for leftover strips. dcheck() compares the framebuffer with
 * the model and cannot see a fault between the framebuffer and the glass, since
 * the panel has no readback. Run this on a broken screen:
 *
 *   strips gone   -> the flush decisions dropped rectangles; the bug is in
 *                    display.c's dirty-run logic.
 *   strips remain -> the transfer itself is wrong: window registers, chunking,
 *                    or the panel's memory wrap.
 */
bool display_repaint_all(void);

/* Frames the painter drew, frames it skipped while pixels were owned, and the
 * current ownership. Lets a shell command show that suppression is real. */
void display_paint_stats(uint32_t *painted, uint32_t *suppressed, bool *owned);

/* Draw a test pattern, for checking the blit path before trusting it.
 *
 * `what` is 0 for colour bars, 1 for a 1-pixel grid, 2 for a corner-and-edge
 * frame. Each answers a different question: bars catch a stride or byte-order
 * fault, the grid catches an off-by-one in the copy, and the frame catches
 * clipping at the panel's edges. Returns false when there is no framebuffer. */
bool display_test_pattern(int what);
bool display_picture_runs(void *user, int x, int y, const uint16_t *runs, size_t words, int w, int h);
void display_scanout_snapshot(uint32_t out[12]);
void display_scanout_info(uint32_t out[8]);

#endif
