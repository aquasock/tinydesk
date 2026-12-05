/*
 * display.c - the T-Watch Ultra's CO5300 AMOLED as a terminal.
 *
 * The desktop's output is parsed into a td_vterm and a task paints the cells
 * that changed. This file is the only one in the port that is NOT modelled on
 * ports/crowpanel7, because the two panels have nothing in common:
 *
 *   CrowPanel   800x480 RGB parallel, driven by esp_lcd's RGB panel driver,
 *               which scans a framebuffer continuously and needs no writes.
 *   T-Watch     410x502 AMOLED, CO5300 controller on a four-lane QSPI bus,
 *               write-only, with no scanout of its own.
 *
 * ESP-IDF 5.3's esp_lcd panel IO has no quad mode, so the bus is driven with
 * the SPI master driver directly and the CO5300 command set by hand. The
 * sequences below come from the Escapement project's working Linux driver
 * (patches/kernel/display/final/co5300.c), which in turn took them from the
 * watch's factory firmware at file offset 0x130dd4 -- they are the ones that
 * actually bring this panel up, not guesses from a datasheet.
 *
 * PIXELS ARE SWAPPED. The CO5300 takes the low byte of an RGB565 word first,
 * so every pixel written into the line buffer is byte-swapped. Black is
 * identical either way, which is exactly why a missing swap looks like a
 * working driver until something coloured is drawn.
 */

#include "display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

#include "font8x16.h"
#include "edges.h"
#include "tinydesk/td.h"          /* td_full_redraw, for a palette change */
#include "tinydesk/td_vterm.h"

#define TAG "twatch-display"

/* ---- pins, from board.example.conf ------------------------------------- */
#define LCD_SCK   40
#define LCD_D0    38
#define LCD_D1    39
#define LCD_D2    42
#define LCD_D3    45
#define LCD_CS    41
#define LCD_RST   37
#define LCD_TE    6     /* tearing-effect output from the CO5300, active high */
#define LCD_SPI_HZ (80 * 1000 * 1000)   /* LilyGo runs this panel at 80 MHz */

/* The panel's own coordinate space. The glass is 410x502; DISPLAY_W/H in
 * display.h is the 320x400 rectangle inside it that the desktop uses. The
 * offset centres one in the other. */
#define PANEL_W   410
#define PANEL_H   502

#define CELL_W    8
#define CELL_H    16

/* ---- low level ---------------------------------------------------------
 *
 * TRANSCRIBED FROM LILYGO'S OWN FIRMWARE, which is the thing that actually
 * works on this panel. Two earlier attempts in this file were wrong, and both
 * failures were silent -- no error, no busy bit, a black screen:
 *
 *   attempt 1  command and address on four lanes. Wrong.
 *   attempt 2  command and address on ONE lane, on the theory that only the
 *              pixel payload is quad. Also wrong.
 *
 * LilyGo's LilyGoDispQSPI::writeCommand() is the authority:
 *
 *     t.flags = (SPI_TRANS_MULTILINE_CMD | SPI_TRANS_MULTILINE_ADDR);
 *     t.cmd   = 0x02;
 *     t.addr  = reg << 8;
 *
 * with the DEVICE configured command_bits = 8, address_bits = 24,
 * spics_io_num = -1 (chip select driven by hand) and SPI_DEVICE_HALFDUPLEX.
 * So a register write is: multiline command byte 0x02, the register number in
 * bits 15:8 of a 24-bit address, then the payload.
 *
 * Pixels are a different shape again (pushColorsDMA): SPI_TRANS_MODE_QIO with
 * cmd 0x32 and addr 0x002C00 to open the stream, then continuations with
 * VARIABLE_CMD|VARIABLE_ADDR and zero-length command/address so CS can be
 * held across the whole transfer. There is no separate 0x2C command -- the
 * 0x002C00 address IS the memory-write marker.
 *
 * Chip select is driven by hand because the controller treats a CS edge as
 * end-of-burst and discards whatever follows.
 */

#define CMD_WRITE   0x02
#define CMD_PIXELS  0x32
#define ADDR_RAMWR  0x002C00
/*
 * WHERE THE FRAMEBUFFER SITS ON THE GLASS.
 *
 * The panel is 410x502 with 45-degree chamfered corners, so the largest
 * rectangle guaranteed to render in full is inset 45 px on every side, which
 * is 320x400. DISPLAY_ORIGIN_X/Y in display.h hold where it actually starts;
 * they are both 45, and this build is one row TALLER than 400 because it is
 * trying an extra row at the bottom (see the note there).
 *
 * On top of that the controller's own RAM starts 22 columns to the left of the
 * visible glass, so a column written to the panel needs PANEL_COL_OFFSET added
 * to its x. Both offsets are required: without them the picture appears
 * shifted up and to the left, which is exactly what the first working flash of
 * this port showed.
 *
 * These are the Escapement project's measured constants, from
 * patches/kernel/display/final/co5300.c where the Linux driver uses the same
 * geometry.
 */
#define PANEL_SAFE_INSET DISPLAY_ORIGIN_X
/* Shared with touch.c through display.h, which is the only place that has to
 * agree about where the framebuffer sits on the glass. PANEL_COL_OFFSET moved
 * there for the same reason: the margins and the touch driver are both written
 * in controller coordinates. */
#define FB_X             DISPLAY_ORIGIN_X
#define FB_Y             DISPLAY_ORIGIN_Y
#define PIX_CHUNK   16384        /* pixels per SPI transaction, as LilyGo */

static spi_device_handle_t s_spi;
static SemaphoreHandle_t s_lock;
static td_vterm_t *s_vt;
/* Set before display_init() and installed after it, since init clears the
 * struct. A BEL with nothing registered stays silent. */
static void (*s_bell)(void *user);
static void *s_bell_user;
static td_vcell_t *s_shown;
static uint16_t *s_fb;
static int s_cols, s_rows;

/*
 * WHO MAY WRITE THE FRAMEBUFFER.
 *
 * Two things draw here: the paint task, from the terminal's cell grid, and
 * display_picture_rgb(), from a bitmap. They cannot both be right, because the
 * painter decides what to redraw by comparing each cell against s_shown -- its
 * record of what it has already drawn -- and a bitmap blit does not change that
 * record. So after a blit the painter still believes the screen holds the old
 * cells, and the next notification (a blinking cursor, the taskbar clock, one
 * line of console output) repaints those cells straight back over the picture.
 * On the glass that reads as the console bleeding through the image in strips,
 * and it is the correct behaviour of an uncoordinated pair of writers.
 *
 * So ownership is explicit. An app that draws pixels claims the framebuffer,
 * the painter stops painting, and on release the painter's record is
 * invalidated so the next frame repaints everything -- because by then the
 * screen holds a picture, not the cells s_shown describes.
 *
 * This is a mode and not a lock because there is nothing to serialise: while it
 * is set there is exactly one writer, and while it is clear there is exactly
 * one other.
 */
static bool s_pixel_owner;

/* Whether display_init() pushes its RGB bring-up bands; see display_boot_pattern().
 * Default OFF: the panel is proven on both personalities and the bands are
 * visible for ~100 ms at every boot. A panel fault is diagnosed by turning them
 * back on through board.conf, not by editing this default. */
static bool s_boot_pattern = false;

/* How many frames the painter actually drew, and how many it skipped because
 * something else owned the pixels. Counters rather than a flag because the
 * question "is the painter being suppressed?" cannot be answered by looking at
 * a bitmap -- the bitmap looks the same either way until the next repaint
 * overwrites it. With these, "suppressed is climbing and painted is not" is a
 * fact rather than an inference from a photograph. */
static uint32_t s_paint_frames;

/* A full repaint has been asked for and not yet done. Set from any task, acted
 * on by paint_task, because only paint_task may touch s_tx or the SPI bus. */
static volatile bool s_force_full;
static uint32_t s_paint_suppressed;
/* Where the cursor was last drawn. paint_cell inverts a cell when the cursor is
 * on it, but the cell's own colours are unchanged, so the comparison below
 * cannot see the cursor leaving: the cell would stay inverted on the glass for
 * ever. One cursor exists at a time, so remembering where it was is enough. */
static int s_cur_col = -1, s_cur_row = -1;
static TaskHandle_t s_paint_task;
static display_reply_fn s_reply;

/* Which labels the margin buttons carry. See display_margins_set(). Read by
 * paint_buttons() and by paint_margins(), both of which run on the task that
 * currently owns the glass. */
static display_margins_t s_margin_mode;

/*
 * Per-button label overrides, and why they exist.
 *
 * Three of the app's buttons are not fixed words: Pause becomes Resume, Speed
 * reads its current rate, Sound reads whether it is on. A static label on a
 * toggle is the label/duty lie this port has now removed twice -- a button
 * reading "Pause" that resumes is worse than an unlabelled one, because it is
 * confidently wrong.
 *
 * The override is a whole label rather than a suffix, so the table in edges.h
 * remains the default and nothing has to concatenate at paint time. An unset
 * slot falls through to that default, which is what makes clearing an override a
 * matter of writing an empty string.
 */
#define OVR_MAX 12
static char s_ovr[2][COL_N][OVR_MAX];
static bool s_ovr_set[2][COL_N];

/*
 * The bottom strip's overrides, on the same principle as the columns'.
 *
 * It exists separately because the strip has its own table -- `btn_label_app()`
 * in edges.h, which is the Tamagotchi's and returns the same glyph for all three
 * bars. A second app that wants its three bars named differently cannot express
 * that through the column overrides, so the strip gets its own small array here
 * rather than a table per app in edges.h, which would have made every new app
 * edit the shared header and the test that pins it.
 */
static char s_ovr_btn[BTN_N][OVR_MAX];
static bool s_ovr_btn_set[BTN_N];

/*
 * SLOTS WITH NO BUTTON GRAPHIC.
 *
 * A button is drawn as a rounded box with a border and a face, and a slot can
 * opt out of that entirely: the painter then emits black and only the label is
 * drawn, so the control reads as text on the glass rather than as a rendered
 * button. Used for the controls whose graphic the app supplies itself -- the
 * Pokemon Mini draws its own d-pad and A/B circles on the framebuffer, so a
 * second drawn button above them would be two controls for one duty.
 *
 * Indexed [column][slot] with the same column numbering as the label overrides:
 * 0 left, 1 right, 2 the bottom strip.
 *
 * PAINT_COLUMN() USED TO READ THIS WITH THE INDEXES SWAPPED, and the damage was
 * narrow and confusing rather than obvious. It read `[desk_right ? 1 : 0]`, so the
 * LEFT column consulted the RIGHT column's state. For the Pokemon Mini nothing
 * changed, because its two tables are identical; for the NES and the Game Boy it
 * meant a right-column write decided whether a LEFT-column box was drawn. The Game
 * Boy blanks its right slots 2 to 4 and labels its left slot 2 "Save", so Save
 * lost its outline and the operator reported exactly that. The give-away is
 * `s_lab_dy[desk_right ? 0 : 1]` four lines away in the same function using the
 * opposite convention, and `display_margin_slot_live()` -- which decides whether a
 * button RESPONDS -- using the documented one. So painting and liveness disagreed
 * about which slots were bare, which is the label/duty mismatch `edges.h` exists to
 * prevent.
 */
static bool s_nochrome[3][COL_N];

/*
 * A VERTICAL NUDGE ON ONE SLOT'S LABEL, in pixels, positive is down.
 *
 * The label is centred in its button, and centring is right for a word whose
 * height is close to the face's. It is wrong for the short words at the top of
 * each column: "Exit" is four characters and "Hold" four, so both stand on end
 * in a 61-row face with more slack above than the eye wants, and they read as
 * sitting high. Rather than a second centring rule per slot -- which would be
 * one more thing to keep true for every app -- a slot can be nudged by a pixel
 * count, so the operator tunes what he sees without moving anything else.
 *
 * Indexed [column][slot] like s_nochrome, and both columns are nudged by the
 * same amount for each of their top slots, so the two columns stay level with
 * each other. Rotated labels are nudged along the glass, not along their own
 * reading direction: dy moves the whole word down the screen, which for a
 * label reading upward means toward its first character.
 */
static int s_lab_dy[2][COL_N];

/*
 * HOW MANY SLOTS THE COLUMNS DRAW WHILE AN APP OWNS THE SCREEN.
 *
 * COL_N is the desktop's count and the Tamagotchi's, and both need all five. An
 * app that only wants three needs the columns to stop after three rather than to
 * be re-divided into three taller ones -- the operator's words were that
 * everything below the third button belongs to the app's own controls, which only
 * means anything if the third button keeps its size and the bar ends under it.
 *
 * So this is a COUNT, not a height. Slot geometry stays exactly col_slot_y()'s,
 * the buttons keep the size every other screen gives them, and the bar simply
 * stops. Anything below the last slot is painted black, so the desktop's labels
 * cannot survive underneath on a mode change.
 *
 * The bottom strip is not covered by this; an app that wants no bar there marks
 * all three bare, which PM_BARE_BOTTOM already does.
 */
static int s_col_n = COL_N;

#define BAND_ROWS 16

/*
 * THE PAINTER'S STACK. It was 4,096 and it is 4,096 again, and the round trip is
 * the point.
 *
 * Enter entry 39 cut this to 3,072 on a measured high-water mark of 1,276 bytes
 * used. Re-measured after a session that actually exercised the desktop, the
 * deep point was still 1,276 -- but the cut left only 1,796 bytes of margin, and
 * entry 41 established the rule this port now applies: every task keeps at least
 * 2,048 bytes of never-touched stack at its WORST observed point, and a task
 * that runs arbitrary code keeps 4,096. This task draws; it does not run user
 * code, but it does call into the font and band code with a frame on the stack.
 * 4,096 costs 1,024 bytes of internal DRAM and buys the margin back.
 *
 * THE LESSON IS RECORDED HERE BECAUSE IT IS CHEAPER TO READ THAN TO RE-LEARN: a
 * high-water mark is a record of where a task HAS BEEN, not where it can go. One
 * session's measurement is evidence, not a bound. */
#define PAINT_STACK 4096

/*
 * The SPI DMA source: one full-width band, byte-swapped and pushed.
 *
 * STATIC, in internal DRAM, and deliberately not allocated. It has to be
 * internal -- DMA out of PSRAM goes through the cache and is markedly slower,
 * and this buffer is read by the peripheral on every flush -- but asking the
 * heap for MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA after the Bluetooth controller
 * has taken its share is a request that can simply fail, and it did: the port
 * booted to a dark screen with no output, because with CONFIG_ESP_CONSOLE_NONE
 * the failure has nowhere to be reported until the desktop link is up. A
 * static array in this component is internal DRAM by construction (only
 * libtinydesk, libtdsh and libmicropython are mapped to PSRAM by extram.lf),
 * so it costs nothing to allocate and cannot fail. 10 KB of .bss.
 */
static uint16_t s_tx[DISPLAY_W * BAND_ROWS];

/*
 * A SECOND transmit band, used only by display_picture_rows().
 *
 * The blit runs on its own task while the desktop can still repaint a margin
 * label on another core -- a Pause/Resume toggle in the NES UI does exactly that
 * mid-game. Both would otherwise fill s_tx and then push it, so a relabel could
 * overwrite a band the blitter was about to send, which appears on the glass as
 * a strip of margin colours across the game. Two buffers cost 10,240 bytes of
 * internal DRAM against 143,275 free and remove the race by construction rather
 * than by a lock the reader has to remember to take.
 */
static uint16_t s_tx_app[DISPLAY_W * BAND_ROWS];

/*
 * Where a push actually spends its time, so "the blit is push-bound" can be
 * turned into numbers instead of a diagnosis.
 *
 * us_window  -- programming CASET/RASET, two single-line register writes per
 *               band, each its own bus acquire/CS pulse/transmit.
 * us_xmit    -- spi_device_polling_transmit over the pixel bytes.
 * pushes     -- how many bands, to divide by.
 *
 * Reset by display_push_stats_reset() so a caller can measure one interval.
 */
static int64_t s_us_window, s_us_xmit;

/* Time spent inside the caller's row callback by display_picture_rows(), which
 * is the picture conversion for an app that has one. See display_convert_us(). */
static int64_t s_us_convert;
static uint32_t s_pushes;
/* Bands skipped because the SPI bus was held by the other pusher. Non-zero is
 * normal under load; a rate that climbs without bound would mean one pusher is
 * starving the other. */
static uint32_t s_bus_misses;

/*
 * HOW LONG THE WORST WAIT FOR THE SPI BUS WAS, AND WHO WAITED FOR IT.
 *
 * A blit that stops part-way through an emulator session has no signature in
 * the counters except a growing frames-minus-blits gap, and the question that
 * gap raises is whether the stall is this driver's bus or something else. The
 * strip task (statusbar.c) pushes its own bands once a minute on the same
 * `s_spi`, so contention with it is a real candidate rather than a theory:
 * measuring the wait is how that stops being a guess.
 *
 * The counter is the worst single acquisition since the last reset, because a
 * stall is one incident and an average would hide it.
 */
static uint32_t s_bus_wait_max_us;

/*
 * WHERE THE PANEL PUSH IS, AND WHEN IT GOT THERE.
 *
 * A task blocked inside this function cannot report anything, so the phase is
 * recorded here and read from another task. This exists because a blitter that
 * stopped mid-session left no trace: the counters said frames kept coming and
 * blits stopped, and a blocked task looks identical to an exited one from every
 * other angle.
 *
 * A FINITE WAIT IS NOT AVAILABLE ON THIS DRIVER. The first attempt at this used
 * spi_device_acquire_bus(s_spi, pdMS_TO_TICKS(100)) and every single acquisition
 * failed: ESP-IDF 5.3.1 begins that function with
 * SPI_CHECK(wait == portMAX_DELAY, "acquire finite time not supported now."),
 * so a finite wait returns ESP_ERR_INVALID_ARG without even trying the lock.
 * The miss count went from 29 to 43,680 in one build, which is how fast the
 * instrument caught its own mistake. So the acquisition stays infinite and the
 * phase markers are what make a hang visible instead.
 */
enum {
    BUS_PH_IDLE = 0,
    BUS_PH_ACQUIRE,     /* waiting for the device lock */
    BUS_PH_ACQUIRED,    /* lock held, before the window write */
    BUS_PH_WINDOW,      /* window programmed, before the pixel stream */
    BUS_PH_STREAM,      /* inside the pixel stream */
    BUS_PH_DONE,
};

static volatile uint8_t s_bus_phase = BUS_PH_IDLE;
static volatile int64_t s_bus_phase_us;

void display_push_stats_reset(void)
{
    s_us_window = s_us_xmit = 0;
    s_pushes = 0;
    s_us_convert = 0;

    /* The bus counters belong with the rest: a worst-case wait is only
     * meaningful for the session that produced it, and a caller resetting these
     * is starting one. */
    s_bus_misses = 0;
    s_bus_wait_max_us = 0;
    s_bus_phase = BUS_PH_IDLE;
    s_bus_phase_us = esp_timer_get_time();
}

int64_t display_convert_us(void)
{
    return s_us_convert;
}

void display_push_stats(int64_t *us_window, int64_t *us_xmit, uint32_t *pushes)
{
    if (us_window)
        *us_window = s_us_window;
    if (us_xmit)
        *us_xmit = s_us_xmit;
    if (pushes)
        *pushes = s_pushes;
}

void display_bus_stats(uint32_t *misses, uint32_t *wait_max_us)
{
    if (misses)
        *misses = s_bus_misses;
    if (wait_max_us)
        *wait_max_us = s_bus_wait_max_us;
}

uint8_t display_bus_phase(int64_t *age_ms)
{
    const uint8_t ph = s_bus_phase;

    if (age_ms)
        *age_ms = (esp_timer_get_time() - s_bus_phase_us) / 1000;
    return ph;
}

/*
 * The full xterm 256-colour palette, converted to RGB565 once at init.
 *
 * td_vterm stores COLOUR INDICES, not colours: 0-15 are the ANSI palette,
 * 16-231 a 6x6x6 cube, 232-255 a grey ramp. The first version of this file
 * masked them with 0x0F on the theory that only 16 colours mattered, which
 * folded every index into the wrong entry -- 75 became 11, 236 became 12, and
 * the desktop came out in colours nobody chose while the same bytes looked
 * correct in a PC terminal, because the PC terminal expands the indices
 * itself.
 */
static uint16_t s_palette[256];

/*
 * A PALETTE SLOT THE THEME MAY REDEFINE, so a theme colour can be an exact
 * RGB565 value rather than the nearest entry of the xterm cube.
 *
 * The desktop stores colours as 256-colour INDICES -- `uint8_t fg, bg` in every
 * cell -- so a theme's field can only name a palette entry, and the palette is a
 * fixed 6x6x6 cube plus a grey ramp. A colour like #382008 (a very dark brown)
 * simply is not in it: the cube's warm entries jump from #5F0000 to #875F00 with
 * nothing dark in between, so asking for "the theme's background is this brown"
 * could only be answered with the nearest grey.
 *
 * THAT IS A LIMIT OF THE INDEX, NOT OF THE HARDWARE, and this is the way round
 * it: one slot is declared reserved, the theme names it, and the PORT decides
 * what it renders as. The port already owns this table, and it is the only layer
 * that knows the board's real colours.
 *
 * WHY INDEX 46. It is an exact duplicate of index 10 in the standard palette
 * (both #00FF00) and no built-in theme uses it, so redefining it removes no
 * colour that cannot still be reached by asking for 10 instead. Every other
 * duplicate pair is either in the ANSI range a terminal emits for basic colour or
 * already used by a theme. The residual cost is honest and small: a program
 * drawing with 256-colour index 46 -- rather than ANSI green -- gets this colour
 * while the Amber theme is selected.
 */
#define PALETTE_RESERVED 46

static bool s_pal_reserved_set;
static uint16_t s_pal_reserved;

/* Every index-to-pixel conversion in this file goes through here, so there is one
 * place that knows about the reserved slot rather than three that must agree. */
static inline uint16_t palette_at(uint8_t ix)
{
    return (ix == PALETTE_RESERVED && s_pal_reserved_set) ? s_pal_reserved
                                                          : s_palette[ix];
}

static void palette_init(void)
{
    static const uint8_t ansi[16][3] = {
        { 0, 0, 0 },       { 205, 0, 0 },     { 0, 205, 0 },     { 205, 205, 0 },
        { 0, 0, 238 },     { 205, 0, 205 },   { 0, 205, 205 },   { 229, 229, 229 },
        { 127, 127, 127 }, { 255, 0, 0 },     { 0, 255, 0 },     { 255, 255, 0 },
        { 92, 92, 255 },   { 255, 0, 255 },   { 0, 255, 255 },   { 255, 255, 255 },
    };
    static const uint8_t lv[6] = { 0, 95, 135, 175, 215, 255 };
    int i;

    for (i = 0; i < 16; i++) {
        int r = ansi[i][0] >> 3, g = ansi[i][1] >> 2, b = ansi[i][2] >> 3;
        s_palette[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
    for (i = 0; i < 216; i++) {
        int r = lv[i / 36] >> 3, g = lv[(i / 6) % 6] >> 2, b = lv[i % 6] >> 3;
        s_palette[16 + i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
    for (i = 0; i < 24; i++) {
        int v = 8 + 10 * i;
        int r = v >> 3, g = v >> 2, b = v >> 3;
        s_palette[232 + i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

static inline uint16_t swap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

/* A register write with the SPI bus ALREADY HELD by the caller.
 *
 * Split out of reg_write() so that a window programming and the pixel transfer
 * that fills it can happen inside ONE bus acquisition. That atomicity is what
 * makes two tasks able to push at once: CASET and RASET are device state, not
 * per-transaction state, so if a second pusher could program its window between
 * another's window write and its pixel stream, the pixels would land in the
 * wrong rectangle. Before this, the window was written before the bus was
 * acquired, which was safe only while there was exactly one pusher.
 *
 * CS is still pulsed per register write, matching LilyGoDispQSPI::writeCommand()
 * -- the panel latches on CS, and holding CS low across both registers changes
 * what it sees.
 */
static void reg_write_bus(uint8_t reg, const uint8_t *data, size_t len)
{
    spi_transaction_t t = { 0 };
    t.flags = SPI_TRANS_MULTILINE_CMD | SPI_TRANS_MULTILINE_ADDR;
    t.cmd = CMD_WRITE;
    t.addr = (uint64_t)reg << 8;
    t.tx_buffer = len ? data : NULL;
    t.length = 8 * len;

    gpio_set_level(LCD_CS, 0);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    gpio_set_level(LCD_CS, 1);

    if (err != ESP_OK)
        ESP_LOGE(TAG, "reg 0x%02X failed: %s", reg, esp_err_to_name(err));
}

/* A register write, exactly as LilyGoDispQSPI::writeCommand(). */
static void reg_write(uint8_t reg, const uint8_t *data, size_t len)
{
    spi_transaction_t t = { 0 };

    t.flags = SPI_TRANS_MULTILINE_CMD | SPI_TRANS_MULTILINE_ADDR;
    t.cmd = CMD_WRITE;
    t.addr = (uint64_t)reg << 8;
    t.tx_buffer = len ? data : NULL;
    t.length = 8 * len;

    spi_device_acquire_bus(s_spi, portMAX_DELAY);
    gpio_set_level(LCD_CS, 0);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    gpio_set_level(LCD_CS, 1);
    spi_device_release_bus(s_spi);

    if (err != ESP_OK)
        ESP_LOGE(TAG, "reg 0x%02X failed: %s", reg, esp_err_to_name(err));
}

/* Program CASET/RASET. Requires the bus to be held by the caller. */
static void set_window_bus(int x, int y, int w, int h)
{
    uint8_t cas[4] = { (uint8_t)((x >> 8) & 0xFF), (uint8_t)(x & 0xFF),
                       (uint8_t)(((x + w - 1) >> 8) & 0xFF), (uint8_t)((x + w - 1) & 0xFF) };
    uint8_t ras[4] = { (uint8_t)((y >> 8) & 0xFF), (uint8_t)(y & 0xFF),
                       (uint8_t)(((y + h - 1) >> 8) & 0xFF), (uint8_t)((y + h - 1) & 0xFF) };

    reg_write_bus(0x2A, cas, 4);
    reg_write_bus(0x2B, ras, 4);
}

/* Push w*h pixels from s_tx at RAW controller coordinates, byte-swapped and
 * already in the buffer. The framebuffer converters below add their own
 * offsets; this one is for the areas outside the framebuffer, where those
 * offsets do not apply. */
static void push_pixels_raw(int cx, int cy, int w, int h);
static void push_pixels_buf(int x, int y, int w, int h, uint16_t *buf);

/*
 * TEARING-EFFECT SYNCHRONISATION: WAIT FOR THE PANEL'S OWN FRAME BOUNDARY.
 *
 * WHY THIS EXISTS. A whole-picture update leaves as a run of band transactions, and
 * that run is not aligned to the panel's scanout: the top of the glass carries the new
 * content while the bottom still carries the previous one, which on the glass is one
 * torn frame per full-screen change (LCD-015). The CO5300 emits a synchronisation pulse
 * for exactly this -- this driver has been ENABLING it since the init table was written,
 * with TEON (0x35) M=0, and nothing has ever listened to the pin.
 *
 * THE SHAPE IS LILYGO'S, TAKEN FROM THEIR DRIVER RATHER THAN INVENTED. GPIO 6 is a plain
 * input, the interrupt is on the RISING edge, and the wait DRAINS the semaphore before
 * taking it. The drain is the part that makes the wait mean anything: a give left over
 * from an earlier frame would otherwise satisfy the take immediately and the "sync" would
 * be silent nonsense.
 *
 * IT FAILS OPEN ON PURPOSE. The take is bounded at TE_WAIT_MS -- a little over one
 * refresh at 60 Hz -- and a timeout logs nothing and continues with the push. A picture
 * that is one frame late is a glitch; a pusher blocked for ever on an edge that never
 * comes is a frozen watch, and this project has already paid for one of those. The count
 * is kept so that "TE never fired and we waited the timeout on every frame" is visible
 * rather than inferred from a frame rate.
 *
 * ONE WAIT PER PICTURE, NOT PER BAND. The wait sits at the top of a whole-picture push;
 * waiting per band would cost up to a full refresh PER BAND and turn a 8 ms frame into
 * 300 ms.
 */
#define TE_WAIT_MS 20

static SemaphoreHandle_t s_te_sem;
static volatile uint32_t s_te_edges;      /* interrupts seen                     */
static volatile uint32_t s_te_waits;      /* pictures that waited for one        */
static volatile uint32_t s_te_timeouts;   /* waits that gave up                  */
static volatile uint32_t s_te_wait_max_us;

static void IRAM_ATTR te_isr(void *arg)
{
    (void)arg;

    s_te_edges++;

    if (s_te_sem)
    {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(s_te_sem, &woken);

        if (woken == pdTRUE)
            portYIELD_FROM_ISR();
    }
}

/* Arm the pin and the interrupt. Called from panel_init() once the panel is out of
 * reset, so the first edge this sees is a real one. */
static bool te_init(void)
{
    if (!s_te_sem)
        s_te_sem = xSemaphoreCreateBinary();

    if (!s_te_sem)
        return false;

    gpio_config_t te = {
        .pin_bit_mask = 1ULL << LCD_TE,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_POSEDGE,
    };

    if (gpio_config(&te) != ESP_OK)
        return false;

    /* The service is installed by power.c and reports already-installed as an error
     * rather than failing, so the return is not checked; the handler add is. */
    (void)gpio_install_isr_service(0);

    if (gpio_isr_handler_add((gpio_num_t)LCD_TE, te_isr, NULL) != ESP_OK)
        return false;

    ESP_LOGI(TAG, "TE sync armed on GPIO %d", LCD_TE);
    return true;
}

/* One frame boundary, or a bounded give-up. Returns true when an edge arrived. */
static bool te_wait(void)
{
    if (!s_te_sem)
        return false;

    while (xSemaphoreTake(s_te_sem, 0) == pdTRUE)
        ;                                   /* drain stale gives */

    const int64_t t0 = esp_timer_get_time();

    s_te_waits++;

    if (xSemaphoreTake(s_te_sem, pdMS_TO_TICKS(TE_WAIT_MS)) == pdTRUE)
    {
        const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);

        if (us > s_te_wait_max_us)
            s_te_wait_max_us = us;

        return true;
    }

    s_te_timeouts++;
    return false;
}

void display_te_stats(uint32_t *edges, uint32_t *waits, uint32_t *timeouts,
                      uint32_t *wait_max_us)
{
    if (edges)
        *edges = s_te_edges;
    if (waits)
        *waits = s_te_waits;
    if (timeouts)
        *timeouts = s_te_timeouts;
    if (wait_max_us)
        *wait_max_us = s_te_wait_max_us;
}

/* Push w*h byte-swapped pixels from s_tx, CS held across the whole stream. */
static void push_pixels(int x, int y, int w, int h)
{
    push_pixels_raw(x + FB_X + PANEL_COL_OFFSET, y + FB_Y, w, h);
}

static bool push_pixels_raw_buf(int cx, int cy, int w, int h, uint16_t *buf)
{
    size_t npix = (size_t)w * h;
    uint16_t *p = buf;
    size_t remaining = npix;
    bool first = true;
    esp_err_t err = ESP_OK;

    /*
     * WINDOW AND PIXELS UNDER ONE BUS HOLD.
     *
     * CASET/RASET live in the panel and persist across transactions, so the
     * window a pixel stream fills has to be the window this pusher programmed.
     * Acquiring per-band and programming inside that acquisition makes each band
     * atomic, which is what allows the app blit to run on one core while the
     * desktop repaints margins on the other: their bands interleave, and each
     * band still lands where it was aimed.
     *
     * Asserting CS low across the window write and the stream is deliberate.
     * Two separate CS pulses -- the old behaviour -- would let a second pusher's
     * window write land between this one's window and its pixels even with the
     * bus held, because the panel latches on CS.
     */
    /*
     * THE ACQUIRE'S RESULT HAS TO BE CHECKED, AND NOT CHECKING IT WAS A REBOOT.
     *
     * spi_device_acquire_bus() returns ESP_ERR_INVALID_STATE when a polling
     * transaction is already in flight on this device handle
     * (spi_master.c:1273, "Cannot acquire bus when a polling transaction is in
     * progress"). Two tasks reach this function on the same s_spi -- the paint
     * task through flush_rect(), and the status strip's own task through
     * display_panel_push() -- so that window really exists.
     *
     * Ignoring the failure and carrying on is what made it fatal: the function
     * went on to program CS and the window registers, and then called
     * spi_device_release_bus(), which asserts
     *
     *     assert failed: spi_device_release_bus spi_master.c:1330 (ret == ESP_OK)
     *
     * because spi_bus_lock_acquire_end() refuses to release a bus this device
     * never acquired. That assert is a panic, and with the console compiled out
     * a panic is a reboot -- the board restarted about five seconds after a USB
     * DAC was attached, which is simply when the console was busy enough for the
     * two pushers to overlap. The coredump named it in one run after three
     * guesses had failed: frames push_pixels_raw_buf -> push_pixels ->
     * flush_rect on the paint task.
     *
     * Returning here loses one band of one frame -- a cosmetic glitch -- and
     * cannot reboot the watch. s_bus_misses counts it, so the rate is
     * observable rather than assumed.
     */
    const int64_t t_bus = esp_timer_get_time();

    s_bus_phase = BUS_PH_ACQUIRE;
    s_bus_phase_us = t_bus;

    if (spi_device_acquire_bus(s_spi, portMAX_DELAY) != ESP_OK)
    {
        s_bus_misses++;
        s_bus_phase = BUS_PH_IDLE;
        return false;
    }

    {
        /* Recorded on the SUCCESSFUL path too, because the wait that matters
         * is the one that eventually got the bus. */
        const uint32_t waited = (uint32_t)((esp_timer_get_time() - t_bus) / 1000);

        if (waited > s_bus_wait_max_us)
            s_bus_wait_max_us = waited;
    }

    s_bus_phase = BUS_PH_ACQUIRED;
    s_bus_phase_us = esp_timer_get_time();

    int64_t t_w0 = esp_timer_get_time();
    uint8_t cas[4] = { (uint8_t)((cx >> 8) & 0xFF), (uint8_t)(cx & 0xFF),
                       (uint8_t)(((cx + w - 1) >> 8) & 0xFF), (uint8_t)((cx + w - 1) & 0xFF) };
    uint8_t ras[4] = { (uint8_t)((cy >> 8) & 0xFF), (uint8_t)(cy & 0xFF),
                       (uint8_t)(((cy + h - 1) >> 8) & 0xFF), (uint8_t)((cy + h - 1) & 0xFF) };

    gpio_set_level(LCD_CS, 0);
    reg_write_bus(0x2A, cas, 4);
    reg_write_bus(0x2B, ras, 4);
    s_us_window += esp_timer_get_time() - t_w0;
    s_pushes++;

    /* CS HAS TO GO LOW AGAIN HERE, and the fault this fixes is worth recording.
     * reg_write_bus() asserts CS around each register write and leaves it HIGH
     * when it returns, so without this line the pixel stream below went out with
     * chip select de-asserted: the SPI transmitted every byte, the timing
     * accounted for every microsecond, `nes status` reported a healthy frame rate
     * and a full set of blits, and the panel ignored all of it. The glass was
     * black. Nothing in the counters could see it, because from the driver's side
     * the transfer succeeded -- the only evidence was looking at the screen. */
    gpio_set_level(LCD_CS, 0);

    s_bus_phase = BUS_PH_WINDOW;
    s_bus_phase_us = esp_timer_get_time();

    int64_t t_x0 = esp_timer_get_time();

    while (remaining)
    {
        size_t chunk = remaining > PIX_CHUNK ? PIX_CHUNK : remaining;
        spi_transaction_ext_t t = { 0 };

        /* STREAM is the phase that matters if nothing ever comes back: it says
         * the blocking wait was in a transfer rather than in the lock. */
        s_bus_phase = BUS_PH_STREAM;
        s_bus_phase_us = esp_timer_get_time();

        if (first)
        {
            t.base.flags = SPI_TRANS_MODE_QIO;
            t.base.cmd = CMD_PIXELS;
            t.base.addr = ADDR_RAMWR;
            first = false;
        }
        else
        {
            /* Continuation: no command, no address, CS still low. */
            t.base.flags = SPI_TRANS_MODE_QIO | SPI_TRANS_VARIABLE_CMD |
                           SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_VARIABLE_DUMMY;
            t.command_bits = 0;
            t.address_bits = 0;
            t.dummy_bits = 0;
        }
        t.base.tx_buffer = p;
        t.base.length = chunk * 16;

        err = spi_device_polling_transmit(s_spi, (spi_transaction_t *)&t);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "pixel stream failed: %s", esp_err_to_name(err));
            break;
        }
        p += chunk;
        remaining -= chunk;
    }

    gpio_set_level(LCD_CS, 1);
    spi_device_release_bus(s_spi);
    s_us_xmit += esp_timer_get_time() - t_x0;
    s_bus_phase = BUS_PH_DONE;
    s_bus_phase_us = esp_timer_get_time();

    /*
     * THE RETURN VALUE IS THE WHOLE POINT OF THIS FUNCTION BEING `bool`.
     *
     * A dropped band is survivable for a picture -- one lost band of one frame is
     * a cosmetic glitch, which is why this used to say nothing -- but it is NOT
     * survivable for a one-line label: the top strip paints eight bands, calls it
     * a success, records the text as shown, and never tries again. The label then
     * never appears, while every counter in the system reports a healthy paint.
     * `display_panel_push()` now reports this, so a caller that cares can retry.
     */
    return remaining == 0 && err == ESP_OK;
}

static void push_pixels_raw(int cx, int cy, int w, int h)
{
    /* A picture band, where losing one band is cosmetic. See the return-value
     * note in push_pixels_raw_buf() for why the strip cannot ignore it. */
    (void)push_pixels_raw_buf(cx, cy, w, h, s_tx);
}

static void push_pixels_buf(int x, int y, int w, int h, uint16_t *buf)
{
    (void)push_pixels_raw_buf(x + FB_X + PANEL_COL_OFFSET, y + FB_Y, w, h, buf);
}

static const struct {
    uint8_t op;
    uint8_t data[4];
    uint8_t len;
} s_init[] = {
    { 0xFE, { 0x00 }, 0x01 },
    { 0xC4, { 0x80 }, 0x01 },
    { 0x3A, { 0x55 }, 0x01 },         /* RGB565 */
    { 0x35, { 0x00 }, 0x01 },
    { 0x53, { 0x20 }, 0x01 },
    { 0x63, { 0xFF }, 0x01 },
    { 0x2A, { 0x00, 0x16, 0x01, 0xAF }, 0x04 },
    { 0x2B, { 0x00, 0x00, 0x01, 0xF5 }, 0x04 },
    { 0x11, { 0x00 }, 0x80 },         /* sleep out */
    { 0x29, { 0x00 }, 0x80 },         /* display on */
    { 0x51, { 0x00 }, 0x01 },         /* brightness; 0xFF follows */
};

static bool panel_init(void)
{
    uint8_t bright = 0xFF;
    size_t i;

    /* CS is driven by hand, so it must be a plain output. */
    gpio_config_t cs = {
        .pin_bit_mask = 1ULL << LCD_CS,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config_t rst = {
        .pin_bit_mask = 1ULL << LCD_RST,
        .mode = GPIO_MODE_OUTPUT,
    };

    gpio_config(&cs);
    gpio_set_level(LCD_CS, 1);

    /*
     * The reset pulse, timed as LilyGo's own init times it: HIGH 200 ms,
     * LOW 300 ms, HIGH 200 ms. An earlier version here used 20/120 ms, which
     * is far too short for the controller's power-on reset to complete -- it
     * holds the panel in reset and every later command is discarded.
     */
    gpio_config(&rst);
    gpio_set_level(LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(300));
    gpio_set_level(LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    for (i = 0; i < sizeof(s_init) / sizeof(s_init[0]); i++) {
        reg_write(s_init[i].op, s_init[i].data, s_init[i].len & 0x1F);
        if (s_init[i].len & 0x80)
            vTaskDelay(pdMS_TO_TICKS(120));
    }
    reg_write(0x51, &bright, 1);

    /*
     * ARM TE LAST, AFTER THE PANEL IS AWAKE AND SCANNING. TEON (0x35) went out in the
     * init table above, so the panel is already emitting its pulse; arming the input
     * after the display-on command means the first edge this sees corresponds to a
     * frame the panel is actually drawing.
     *
     * A FAILURE HERE IS NOT A FAILURE TO BOOT. Without TE the picture tears exactly as
     * it always has, which is a cosmetic fault this port shipped for months; refusing to
     * start would trade a cosmetic fault for a dead watch.
     */
    if (!te_init())
        ESP_LOGW(TAG, "TE sync not armed; tearing will be unsynchronised");

    return true;
}

/* ---- painting ---------------------------------------------------------- */

/*
 * WHETHER THE TERMINAL'S BLOCK CURSOR IS PAINTED ON THE GLASS.
 *
 * OFF, and this is a fix rather than a default. The desktop's render layer shows the
 * cursor and homes it when it leaves a full-screen screen (`ESC[?25h` ... `ESC[H` in
 * src/render.c and tdsh_nano.c), which leaves `cursor_visible` true at cell (0,0) -- the
 * top-left of the framebuffer. `paint_cell()` draws the cursor by INVERTING the cell's
 * colours, so a dark cell with a light foreground becomes a solid light block: white,
 * exactly one character, in the corner, and permanent, because the paint loop keeps
 * honouring it once the cursor stops moving.
 *
 * That is the artifact the operator reported: "a single solid white block char appears
 * in the top left corner of the FB when the watch reboots into slot A", present for a
 * long time and on no other boot path.
 *
 * NOTHING ON THIS PORT NEEDS IT. The desktop is a window manager drawing cells; a
 * terminal window's caret is the shell's own cell content, not this block, and slot B's
 * screens draw their own furniture. So the cursor cell is left as its content says and
 * the glass has one fewer artifact. display_cursor_draw(true) restores it if some future
 * screen wants a text caret.
 */
static bool s_cursor_draw;

void display_cursor_draw(bool on)
{
    s_cursor_draw = on;
}

static void paint_cell(int col, int row, td_vcell_t c, bool cursor)
{
    const uint8_t *glyph = font8x16_glyph(c.ch);
    uint16_t fg = palette_at(c.fg);
    uint16_t bg = palette_at(c.bg);
    int x0 = col * CELL_W;
    int y0 = row * CELL_H;
    int y, bit;

    if (cursor)
    {
        uint16_t t = fg;
        fg = bg;
        bg = t;
    }

    for (y = 0; y < CELL_H; y++)
    {
        uint8_t bits = (fg == bg || !glyph) ? 0 : glyph[y];
        uint16_t *dst = s_fb + (size_t)(y0 + y) * DISPLAY_W + x0;

        for (bit = 0; bit < CELL_W; bit++)
            dst[bit] = (bits & (0x80 >> bit)) ? fg : bg;
    }
}

/* Push one rectangle of the framebuffer to the panel.
 *
 * x0/x1 are pixel columns (x1 exclusive), y0/y1 pixel rows, all in framebuffer
 * space. Pushing only the columns that changed is what makes a partial update
 * cheap: a change confined to one 8-pixel icon column used to be pushed as a
 * full 320-pixel band, forty times the bytes for nothing. A single mouse move
 * repaints the whole icon column on this desktop, so that waste was 96% of the
 * framebuffer per move -- which is the lag. */
static void flush_rect(int x0, int y0, int x1, int y1)
{
    int w, y, band;

    if (x0 < 0)
        x0 = 0;
    if (x1 > DISPLAY_W)
        x1 = DISPLAY_W;
    if (y1 > DISPLAY_H)
        y1 = DISPLAY_H;
    if (x0 >= x1)
        return;

    w = x1 - x0;

    /*
     * How many rows one transaction can carry: as many as fit in s_tx, CAPPED
     * AT BAND_ROWS.
     *
     * The cap is the fix for the leftover strips, and it is a correction to a
     * reasoning error rather than a new idea. This used to be purely a buffer
     * calculation -- 5120 pixels of s_tx, so a full-width band is 16 rows and
     * an 8-pixel column is 640 -- with the comment arguing that a narrow column
     * should therefore go out as ONE transaction to save window-programming
     * overhead. The overhead argument was true and the conclusion was wrong,
     * because this panel does not tolerate a tall narrow window:
     *
     *   LCD-009 (already in this project's reference): a 45x356 single-transfer
     *   window tears into diagonal splits, while the same rectangle in 2-row
     *   bands is clean. "Not width, not X, not height," that record says, and it
     *   left the root cause open.
     *
     * What the leftover-strips investigation adds is the missing half: the
     * strip fault that `repaint` clears is fixed by a FULL-WIDTH push and
     * produced by the incremental one, and the difference between them is this
     * number. A full-width flush is 16 rows and works every time; a narrow one
     * was hundreds of rows and dropped bands.
     *
     * So the height is capped at what is known to work, whatever the width. The
     * cost is real and small: an 8x416 column becomes 26 transactions instead of
     * one, and the icon-column case that motivated the old reasoning -- 23 rows
     * of 8 pixels -- becomes 2 transactions instead of 1. Each extra transaction
     * reprograms the window registers twice, which at 40 MHz is noise against
     * the pixels.
     */
    band = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / w;
    if (band > BAND_ROWS)
        band = BAND_ROWS;
    if (band < 1)
        band = 1;

    for (y = y0; y < y1; y += band)
    {
        int rows = (y1 - y) > band ? band : (y1 - y);
        uint16_t *dst = s_tx;
        int r;

        /* Only the columns in this rectangle are copied out, so the transfer
         * is w wide rather than DISPLAY_W. */
        for (r = 0; r < rows; r++)
        {
            const uint16_t *src = s_fb + (size_t)(y + r) * DISPLAY_W + x0;

            for (int i = 0; i < w; i++)
                *dst++ = swap16(src[i]);
        }
        push_pixels(x0, y, w, rows);
    }
}


/* Fill the entire panel with one colour, in strips narrow enough for s_tx.
 *
 * The framebuffer is 320x416 inside a 410x502 glass, inset 45 columns and 45
 * rows to clear the chamfers, so a margin of the panel is never written by the
 * paint loop. The controller's RAM is not cleared at reset, so whatever the
 * previous firmware left there survives -- and that firmware was a Linux
 * framebuffer with a different geometry. Whether anything visible was left in
 * those margins is unproven: this wipe was added while chasing leftover pixels
 * inside the window and did NOT fix them, so the margins may well have been
 * clean all along. It stays because one pass over the panel at start-up costs
 * nothing and makes the panel's state independent of whatever ran before.
 */
static void panel_fill(uint16_t colour)
{
    const int strip = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / 16;   /* columns */

    for (int x = 0; x < PANEL_W; x += strip)
    {
        int w = PANEL_W - x > strip ? strip : PANEL_W - x;

        for (int r = 0; r < 16; r++)
            for (int i = 0; i < w; i++)
                s_tx[r * w + i] = colour;

        for (int y = 0; y < PANEL_H; y += 16)
        {
            int h = PANEL_H - y > 16 ? 16 : PANEL_H - y;
            size_t remaining = (size_t)w * h;
            uint16_t *pp = s_tx;
            bool first = true;

            spi_device_acquire_bus(s_spi, portMAX_DELAY);
            set_window_bus(x + PANEL_COL_OFFSET, y, w, h);
            gpio_set_level(LCD_CS, 0);

            while (remaining)
            {
                size_t chunk = remaining > PIX_CHUNK ? PIX_CHUNK : remaining;
                spi_transaction_ext_t t = { 0 };

                if (first)
                {
                    t.base.flags = SPI_TRANS_MODE_QIO;
                    t.base.cmd = CMD_PIXELS;
                    t.base.addr = ADDR_RAMWR;
                    first = false;
                }
                else
                {
                    t.base.flags = SPI_TRANS_MODE_QIO | SPI_TRANS_VARIABLE_CMD |
                                   SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_VARIABLE_DUMMY;
                    t.command_bits = 0;
                    t.address_bits = 0;
                    t.dummy_bits = 0;
                }
                t.base.tx_buffer = pp;
                t.base.length = chunk * 16;
                (void)spi_device_polling_transmit(s_spi, (spi_transaction_t *)&t);
                pp += chunk;
                remaining -= chunk;
            }
            gpio_set_level(LCD_CS, 1);
            spi_device_release_bus(s_spi);
        }
    }
}


/*
 * THE THREE BUTTONS BELOW THE FRAMEBUFFER.
 *
 * The glass has a strip below the desktop's 320x416 rectangle that nothing
 * draws into, and on the Linux build it carried three coloured bars -- red,
 * green, blue -- which are the board's three capacitive buttons. This paints
 * them again, as buttons rather than images now: the touch driver reads a press
 * here and sends the key the label names.
 *
 * Three bars, labelled Tab, Enter and Ctrl+Q. They were full-primary green,
 * which named the three capacitive buttons of the Linux build and nothing else;
 * they are grey now, because a lit-up frame around the desktop competes with
 * the desktop. The two black separators are kept: without them the strip is one
 * band with nothing to show where a button ends and the next begins.
 *
 * The strip has to be read as the bottom run of a frame drawn round the
 * desktop, because that is what it is: the left column runs the framebuffer's
 * full height and this runs its full width, and the end buttons of each are
 * capped rather than square so that neither one runs into the glass.
 *
 * Geometry, in the controller's coordinates (the visible glass is 22..431):
 *
 *   x  67 .. 172  Tab
 *     173 .. 174  black separator
 *     175 .. 279  Enter
 *     280 .. 281  black separator
 *     282 .. 386  Ctrl+Q
 *
 * 67 and 386 are the framebuffer's own left and right edges, so the strip
 * finishes where the desktop above it finishes. The leftmost and rightmost
 * bars round the corners at their outer end -- both the one facing the desktop
 * and the one facing the glass, which is what makes it a cap. The corners at
 * the separators round on the desk side only, exactly as the left column's do.
 * Between the caps the bottom edge is flush with the glass, like the left
 * column's left edge.
 *
 * The colours are grey rather than the Linux driver's full-primary green: a dark
 * grey face with a lighter grey border, so the margins read as controls rather
 * than as a signal. The green was the brightest thing on the glass, which was
 * the point while the buttons were images; now that they are labelled and
 * pressable, a lit-up green frame competes with the desktop it frames.
 */
#define COL_FILL_DEFAULT  0x10A2   /* RGB565(2,5,2):     dark grey, ~8% */
/* NOT A NEUTRAL GREY, and the constant says so rather than the comment. A grey
 * needs R and B equal to G; this packs to R=11, G=6, B=11, which is a violet.
 * It was meant to be 0x5ACB, G=22, and the operator saw the colour on the glass
 * and asked to keep it -- so it is recorded as what it is instead of being
 * quietly corrected. The neutral equivalent is one constant away. */
#define COL_EDGE_DEFAULT  0x58CB   /* RGB565(11,6,11): violet, ~35% */

/*
 * THE COLOURS ARE NOW VARIABLES WITH THESE AS THEIR DEFAULTS, so a preset can be
 * chosen from Settings without recompiling. The values above are unchanged and
 * remain the default, which is why a board that never sets one looks exactly as
 * it did before.
 *
 * THE LABEL COLOUR IS NOT A VARIABLE OF ITS OWN. It comes from the terminal's
 * ANSI palette through label_fg(), so a preset that wants a different label
 * colour overrides that function's answer rather than duplicating the idea of
 * "the label colour" in two places.
 */
static uint16_t s_col_fill = COL_FILL_DEFAULT;
static uint16_t s_col_edge = COL_EDGE_DEFAULT;
static bool s_label_override;
static uint16_t s_label_col;
#define BTN_BORDER 2

/* Which corners of a button are rounded.
 *
 * A button is round only where it faces something: the edge that faces the
 * desktop, and the outer end of a group. The edge that runs along the glass
 * between buttons stays square, which is what makes a column read as one
 * continuous run and the strip as one continuous run. */
typedef struct
{
    bool tl, tr, bl, br;
} corners_t;

/* Is (x, y) inside the button at x0..x1 by y0..y1, rounded as `c` says?
 *
 * The rounded corners are circles of radius r whose centres sit r in from the
 * corner, and a point in a corner's quadrant is inside when it is within r of
 * that centre. Away from the corners there is no distance test at all -- only a
 * bounds check -- which is what keeps the straight edges straight; applying the
 * distance test everywhere would eat the whole row.
 *
 * Testing the only-rounded-corners shape rather than a true rounded rectangle
 * is deliberate: the design rounds four specific corners, not all of them, and
 * a general form would have to be told the radii per corner anyway. */
static bool button_has(int x, int y, int x0, int y0, int x1, int y1, int r, corners_t c)
{
    int cx = x, cy = y;
    int dx, dy;

    if (x < x0 || x > x1 || y < y0 || y > y1)
        return false;
    if (r <= 0)
        return true;

    if (y < y0 + r)
    {
        if (c.tl && x < x0 + r)
        {
            cx = x0 + r;
            cy = y0 + r;
        }
        else if (c.tr && x > x1 - r)
        {
            cx = x1 - r;
            cy = y0 + r;
        }
        else
            return true;
    }
    else if (y > y1 - r)
    {
        if (c.bl && x < x0 + r)
        {
            cx = x0 + r;
            cy = y1 - r;
        }
        else if (c.br && x > x1 - r)
        {
            cx = x1 - r;
            cy = y1 - r;
        }
        else
            return true;
    }
    else
        return true;

    dx = x - cx;
    dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

/* The colour of one pixel of a button: the border, the fill, or black outside.
 *
 * The border is the shape minus a copy of itself inset by BTN_BORDER. That is
 * exact rather than approximate: inset every edge by t and reduce the radius by
 * t, and the result is the set of points at distance t from the original, which
 * is the offset curve for a convex shape. So the border is the same width on
 * the straight edges as around a corner, with no thickening at the arcs. */
static uint16_t button_pixel(int x, int y, int x0, int y0, int x1, int y1, corners_t c)
{
    int b = BTN_BORDER;
    int r = BTN_RADIUS - b;

    if (!button_has(x, y, x0, y0, x1, y1, BTN_RADIUS, c))
        return 0x0000;
    if (x1 - x0 + 1 <= 2 * b || y1 - y0 + 1 <= 2 * b)
        return s_col_fill;                 /* too small to border; no button is */
    if (!button_has(x, y, x0 + b, y0 + b, x1 - b, y1 - b, r < 0 ? 0 : r, c))
        return s_col_edge;
    return s_col_fill;
}

/* Stream the band just filled in s_tx, continuing the window the caller opened.
 *
 * CS is held across bands so the panel sees one window -- the first row of a
 * new window is partly swallowed, and four windows swallowed four rows. The
 * first transfer carries RAMWR and the rest are continuations with no command
 * and no address. */
static void push_band(bool *first, size_t npix)
{
    spi_transaction_ext_t t = { 0 };

    if (*first)
    {
        t.base.flags = SPI_TRANS_MODE_QIO;
        t.base.cmd = CMD_PIXELS;
        t.base.addr = ADDR_RAMWR;
        *first = false;
    }
    else
    {
        t.base.flags = SPI_TRANS_MODE_QIO | SPI_TRANS_VARIABLE_CMD |
                       SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_VARIABLE_DUMMY;
        t.command_bits = 0;
        t.address_bits = 0;
        t.dummy_bits = 0;
    }
    t.base.tx_buffer = s_tx;
    t.base.length = npix * 16;
    (void)spi_device_polling_transmit(s_spi, (spi_transaction_t *)&t);
}

/* ---- labels on the margins ---------------------------------------------
 *
 * The margins are painted with the desktop's own 8x16 font, at its own size,
 * so a button's label is the same text as everything else on the glass rather
 * than a second typeface invented for the margins. The font is the one the
 * terminal uses (font8x16.c, CELL_W by CELL_H), and the labels are centred in
 * whatever rectangle they are given, which is what keeps them inside a rounded
 * button without the caller doing arithmetic twice.
 *
 * White, so a label is the plainest thing on the button and the border is what
 * carries the colour. It was yellow while the faces were full-primary green,
 * where yellow was the only thing that read; on a dark grey face white is
 * brighter and reads at a smaller apparent size, which matters for a glyph set
 * that now includes arrows.
 */
/* The terminal's green, taken from this port's own ANSI palette rather than
 * written as an RGB565 constant. Index 2 is the green the terminal draws when a
 * program asks for green text -- {0,205,0}, RGB565 0x0660 -- so a label in this
 * colour is the same colour as terminal green output rather than an approximation
 * of it. Reading the palette instead of hardcoding the value means the labels
 * follow it if the palette is ever changed, which is the kind of drift that is
 * invisible until someone compares two screens. */
#define LABEL_ANSI 2

static inline uint16_t label_fg(void)
{
    return s_label_override ? s_label_col : s_palette[LABEL_ANSI];
}

/* A label, decoded once.
 *
 * The labels are UTF-8 because the arrow buttons are labelled with arrows --
 * U+2190 to U+2193, three bytes each -- and the font is indexed by code point
 * rather than by byte. Decoding at placement time rather than per pixel keeps
 * the per-pixel path down to a subtraction, a divide and a table lookup, which
 * matters because it runs for every face pixel of every button at boot, and it
 * also makes the width calculation count the same units the renderer draws:
 * counting bytes would have made an arrow four cells wide and pushed it out of
 * its button.
 *
 * LABEL_MAX_CELLS is the longest label plus slack. A label longer than that is
 * truncated rather than overrunning its button, because a clipped label still
 * says something and an overflowing one corrupts the border.
 */
#define LABEL_MAX_CELLS 8

/* How a label is stood on end, if at all.
 *
 * Not a bool, because there are two distinct quarter turns and they read in
 * opposite directions: CCW puts the first character at the bottom and reads
 * upward, CW puts it at the top and reads downward. They are exact 180-degree
 * rotations of each other, so one is the other read from the far edge. */
typedef enum
{
    LABEL_UPRIGHT = 0,   /* normal, left to right */
    LABEL_CCW,           /* first character at the bottom, reads upward */
    LABEL_CW,            /* first character at the top, reads downward */
} label_rot_t;

typedef struct
{
    uint16_t cp[LABEL_MAX_CELLS];
    int n;
    int x, y;        /* top-left of the label's bounding box */
    label_rot_t rot;
    /*
     * PIXEL DOUBLING, 1 for a normal glyph and 2 for the arrows.
     *
     * An arrow is one 8x16 cell, which in a 41 px face looks lost; the operator
     * asked for it twice the size. The font has one size, so this scales the
     * SAMPLING rather than the bitmap: each source pixel becomes a 2x2 block.
     * That keeps every edge on a whole pixel and every stroke the same weight -- a
     * bilinear or fractional scale of an 8x16 bitmap looks blurred, and a 2x block
     * looks like a bigger version of the same arrow, which is what was wanted.
     *
     * It is a parameter of label_place() rather than a field set afterwards, for
     * the reason the arrows themselves taught: a value written after a call that
     * already read it is a bug that compiles and ships.
     */
    int scale;
} label_pos_t;

/* Decode UTF-8 into code points, stopping at cap. A malformed sequence yields
 * '?' rather than being skipped: a visible placeholder is a bug report, while a
 * silently missing character looks exactly like a button that does nothing. */
static int utf8_cells(const char *s, uint16_t *out, int cap)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;

    while (*p && n < cap)
    {
        uint32_t cp;
        int extra;

        if (p[0] < 0x80)
        {
            cp = p[0];
            extra = 0;
        }
        else if ((p[0] & 0xE0) == 0xC0)
        {
            cp = p[0] & 0x1Fu;
            extra = 1;
        }
        else if ((p[0] & 0xF0) == 0xE0)
        {
            cp = p[0] & 0x0Fu;
            extra = 2;
        }
        else if ((p[0] & 0xF8) == 0xF0)
        {
            cp = p[0] & 0x07u;
            extra = 3;
        }
        else
        {
            cp = '?';
            extra = 0;
        }

        for (int i = 1; i <= extra; i++)
        {
            if ((p[i] & 0xC0) != 0x80)
            {
                cp = '?';
                break;
            }
            cp = (cp << 6) | (p[i] & 0x3Fu);
        }
        out[n++] = (uint16_t)cp;
        p += 1 + extra;
    }
    return n;
}

/* Centre the label in the rectangle, but never let it start before the
 * rectangle: a label wider than its button would otherwise spill into the
 * separator, and truncation on the left reads as a blank button. */
/* Centre the label in the rectangle, rotated if asked.
 *
 * A rotation swaps the bounding box's dimensions, which is the whole reason the
 * columns are labelled this way. A column face is 41 px across and the left
 * column's longest duty is Super+D at seven characters, 56 px: it cannot be laid
 * out horizontally at all, and the first thing that would have gone wrong is
 * that the text overran its border. Stood on end it needs 56 of the 61 rows a
 * slot offers and 16 of the 41 columns. */
static void label_place(const char *s, int x0, int x1, int y0, int y1, label_rot_t rot,
                        int scale, label_pos_t *out)
{
    int w, h;
    int cx, cy;

    if (scale < 1)
        scale = 1;

    out->n = utf8_cells(s, out->cp, LABEL_MAX_CELLS);
    out->rot = rot;
    out->scale = scale;

    /* The cell is CELL_W x CELL_H times `scale`, so the bounding box follows. */
    w = (rot == LABEL_UPRIGHT ? out->n * CELL_W : CELL_H) * scale;
    h = (rot == LABEL_UPRIGHT ? CELL_H : out->n * CELL_W) * scale;
    cx = x0 + (x1 - x0 + 1 - w) / 2;
    cy = y0 + (y1 - y0 + 1 - h) / 2;
    out->x = cx < x0 ? x0 : cx;
    out->y = cy < y0 ? y0 : cy;
}

/* Is this pixel part of the label? Bit 7 of each glyph row is its leftmost
 * pixel, which is the same convention paint_cell() uses for the terminal. */
/* Is this pixel part of the label?
 *
 * Upright, the glyph's row index is the pixel's y offset and its column index
 * comes from the x offset; bit 7 of each glyph row is its leftmost pixel, the
 * same convention paint_cell() uses for the terminal.
 *
 * Rotated a quarter turn, the mapping runs backwards through the same table: the
 * glyph's own rows become the pixel's columns and its columns become the pixel's
 * rows.
 *
 * Counter-clockwise puts the letter's top edge on the left, so glyph row 0 is
 * the leftmost column, and its left edge along the bottom, so the leftmost bit
 * is in the last row of the character's 8-row band; characters are laid out from
 * the bottom up, which makes the text read bottom to top.
 *
 * Clockwise is that turned through 180 degrees, which is what the left column
 * uses: the letter's top edge is on the right, so glyph row 0 is the rightmost
 * column, and its left edge is at the top, so the leftmost bit is in the first
 * row of the band; characters are laid out from the top down. The two are exact
 * opposites, so the same column reads upright from either edge of the watch
 * depending on which way it is turned.
 *
 * SCALED, EVERY SOURCE PIXEL BECOMES A SQUARE OF `scale` BY `scale`. So the
 * pixel offset is divided by the scale BEFORE the cell arithmetic, not after: a
 * label two cells wide at scale 2 is 32 px across, and `dx / (CELL_W * scale)`
 * with `(dx / scale) % CELL_W` for the bit would be the same thing written two
 * ways. Keeping a single division and using it for both is what stops the two
 * from drifting, and it is why the block below reads the way it does.
 *
 * At scale 1 this is exactly the arithmetic that was here before, term for term.
 */
static bool label_bit(const label_pos_t *p, int x, int y)
{
    const int scale = p->scale > 0 ? p->scale : 1;
    const int cw = CELL_W * scale;      /* a cell as drawn  */
    const int ch = CELL_H * scale;

    int dx = x - p->x, dy = y - p->y;
    int idx, gy, gx;
    const uint8_t *glyph;

    if (dx < 0 || dy < 0)
        return false;

    if (p->rot == LABEL_UPRIGHT)
    {
        if (dy >= ch)
            return false;
        idx = dx / cw;
        if (idx >= p->n)
            return false;
        gy = dy / scale;
        gx = (dx % cw) / scale;
    }
    else
    {
        if (dx >= ch)
            return false;
        if (dy >= p->n * cw)
            return false;

        if (p->rot == LABEL_CCW)
        {
            idx = p->n - 1 - dy / cw;           /* first character at the bottom */
            gy = dx / scale;                    /* glyph top edge -> left  */
            gx = (CELL_W - 1) - (dy % cw) / scale;  /* glyph left edge -> bottom */
        }
        else
        {
            idx = dy / cw;                      /* first character at the top */
            gy = (CELL_H - 1) - dx / scale;     /* glyph top edge -> right */
            gx = (dy % cw) / scale;             /* glyph left edge -> top  */
        }
    }

    glyph = font8x16_glyph(p->cp[idx]);
    return glyph && (glyph[gy] & (0x80 >> gx)) != 0;
}

/* The corners of bottom bar s.
 *
 * The top edge faces the desktop, so both top corners are round on every bar --
 * that is what opens the gap between neighbours. The bottom edge is the glass,
 * where only the two outer ends of the strip are capped. */
static corners_t bar_corners(int s)
{
    corners_t c;

    c.tl = true;
    c.tr = true;
    c.bl = s == 0;
    c.br = s == BTN_N - 1;
    return c;
}

static void paint_buttons(void)
{
    /* One sacrificial column: exactly one pixel is lost at the top-left of a
     * window (docs/panel-geometry.md, "The first row and column are
     * swallowed"), so the window starts one column before the first bar and
     * the dropped pixel is a black one. Column 66 is in the margin below the
     * left column, which stops at row 460, so it costs nothing. A row cannot be
     * spent the same way -- that would be the framebuffer's last row. */
    const int wx = BTN_X0 - 1;                       /* 66 */
    const int width = BTN_X1 - wx + 1;               /* 321 */
    const int band = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / width;
    label_pos_t label[BTN_N];
    int y = BTN_Y0;
    bool first = true;

    if (band < 1)
        return;

    /* One label per bar, centred inside the corner radius rather than in the
     * bar's full rectangle, so a label cannot sit in a rounded corner and be
     * clipped by the border. */
    const char *(*label_at)(int) = (s_margin_mode == DISPLAY_MARGINS_APP) ? btn_label_app
                                                                        : btn_label;

    for (int s = 0; s < BTN_N; s++)
    {
        int g0 = s == 0 ? BTN_X0 : btn_slot_x(s) + BTN_SEP;
        int g1 = btn_slot_x(s + 1) - 1;

        const char *text = s_ovr_btn_set[s] ? s_ovr_btn[s] : label_at(s);

        label_place(text, g0 + BTN_RADIUS, g1 - BTN_RADIUS,
                    BTN_Y0 + BTN_RADIUS, BTN_Y1 - BTN_RADIUS, LABEL_UPRIGHT, 1, &label[s]);
    }

    /* The window is the whole strip; every transfer below continues it, so CS
     * stays low and the panel sees one window rather than one per band. */
    spi_device_acquire_bus(s_spi, portMAX_DELAY);
    set_window_bus(wx, BTN_Y0, width, BTN_Y1 - BTN_Y0 + 1);
    gpio_set_level(LCD_CS, 0);

    while (y <= BTN_Y1)
    {
        int rows = BTN_Y1 - y + 1 > band ? band : BTN_Y1 - y + 1;

        for (int r = 0; r < rows; r++)
        {
            int yy = y + r;

            for (int i = 0; i < width; i++)
            {
                int x = wx + i;
                uint16_t c = 0x0000;

                if (x >= BTN_X0 && x <= BTN_X1)
                {
                    /* Which bar's columns this is, if any: a separator column
                     * belongs to no bar, which is what leaves the gap. Green
                     * starts two columns into every bar but the first, and ends
                     * one column before the next bar begins. */
                    for (int s = 0; s < BTN_N; s++)
                    {
                        int g0 = s == 0 ? BTN_X0 : btn_slot_x(s) + BTN_SEP;
                        int g1 = btn_slot_x(s + 1) - 1;

                        if (x < g0 || x > g1)
                            continue;

                        if (s_nochrome[2][s])
                        {
                            /* No box: the slot is the glass, and only the label
                             * is drawn on it. */
                            if (label_bit(&label[s], x, yy))
                                c = label_fg();
                            break;
                        }

                        c = button_pixel(x, yy, g0, BTN_Y0, g1, BTN_Y1,
                                         bar_corners(s));
                        /* Gated on the fill, so a glyph pixel can never eat
                         * into the border: the label is centred well inside the
                         * inset shape, but the gate is what makes that a rule
                         * rather than a coincidence of the font's size. */
                        if (c == s_col_fill && label_bit(&label[s], x, yy))
                            c = label_fg();
                        break;
                    }
                }

                s_tx[r * width + i] = swap16(c);
            }
        }

        push_band(&first, (size_t)(rows * width));

        y += rows;
    }

    gpio_set_level(LCD_CS, 1);
    spi_device_release_bus(s_spi);
}

/*
 * THE BUTTONS DOWN EACH EDGE.
 *
 * The same treatment as the strip below the framebuffer, turned through a right
 * angle: slots stacked down the margins the framebuffer does not reach,
 * with a 10 px radius on the corners that face a neighbour. Both margins get
 * it, mirrored, so the column on each side of the desktop is the same object
 * seen from a different side.
 *
 * Which corners are which follows the strip rather than being chosen again. The
 * strip sits on the bottom glass edge, so its corners at the separators are cut
 * on the top edge, facing the desktop. A column sits on a side glass edge, so
 * its corners at the separators are cut on the edge that faces the desktop --
 * the right edge of the left column, the left edge of the right one.
 *
 * The two end buttons are round on all four corners. That is what stops them
 * running into the glass: with the corner cut, the green recedes from both the
 * desk-facing edge and the glass edge at the top of the first and the bottom of
 * the last, so the column ends in a finished cap rather than a square one. The
 * three in between keep square glass-side corners, because they are a
 * continuous run down the glass and there is nothing there to turn.
 *
 * Geometry: the visible glass is controller 22..431, the framebuffer occupies
 * 67..386, so each margin is 45 columns running the framebuffer's own height,
 * rows 45..460. The buttons therefore finish exactly at the framebuffer's top
 * and bottom edges, one at each, which is where the desktop starts and stops
 * beside them. The strip below starts at 461, so a column and the strip do not
 * overlap. The margin above the framebuffer is left alone: the operator intends
 * it for status icons. Those bounds are edges.h's, along with the slot
 * arithmetic, because the touch driver needs the same numbers: a button the
 * painter and the hit test disagree about is a button that does something other
 * than what it looks like.
 */
 
/* The corners of column button s, given which side the desktop is on.
 *
 * The desk-facing edge is the right one for the left column and the left one
 * for the right column, and both of its corners are round on every button --
 * that is what opens the gap between neighbours. The glass-facing edge is a
 * continuous run, where only the two ends of the column are capped. */
static corners_t column_corners(int s, bool desk_right)
{
    corners_t c;

    if (desk_right)
    {
        c.tl = s == 0;
        c.tr = true;
        c.bl = s == COL_N - 1;
        c.br = true;
    }
    else
    {
        c.tl = true;
        c.tr = s == 0;
        c.bl = true;
        c.br = s == COL_N - 1;
    }
    return c;
}

/* One column, at controller x0..x1. desk_right says which side the desktop is
 * on, which is the only thing that differs between the two. */
/*
 * IS THIS LABEL EXACTLY ONE MULTI-BYTE CHARACTER?
 *
 * Those are the four arrows, and they are the one case where the column's
 * rotation is wrong rather than merely awkward. Every glyph is drawn through
 * label_bit(), which for a rotated column transposes the 8x16 bitmap: the
 * glyph's rows become the pixel's columns. That is exactly right for a word --
 * "Super+D" has to stand on end to fit in a 41 px face -- and exactly wrong for
 * an arrow, because rotating an arrow does not make it stand on end, it makes it
 * point somewhere else.
 *
 * MEASURED ON THE GLASS RATHER THAN REASONED ABOUT, and the result was one fault
 * with two symptoms. The label table lists left, right, up, down in slot order
 * and always has. The operator reported that BOTH the order and the glyphs were
 * wrong, and that is exactly what a rotation does:
 *
 *     glyph   transposed direction    what appeared
 *     left    cell moves down         a down arrow
 *     right   cell moves up           an up arrow
 *     up      cell moves left         a left arrow
 *     down    cell moves right        a right arrow
 *
 * So top to bottom the column read down, up, left, right. That looks like a table
 * in the wrong order and is not, so the fix belongs in the renderer: swapping the
 * table entries to compensate would make the TABLE a lie about a rendering bug,
 * and the next person to read it would be misled.
 *
 * IT TAKES THE STRING, NOT THE DECODED CODE POINTS, and that is the correction to
 * this function's first version. That version took `label[s].cp` and `label[s].n`
 * as arguments to the very label_place() call that fills those fields, so it read
 * uninitialized stack and returned false almost always -- which left the arrows
 * rotated and produced a build that changed nothing at all. The operator noticed,
 * because a comment claiming a fix is not a fix. The string is available before
 * the call, so the classification is made from the string.
 *
 * A single character above U+007F is the whole test because nothing else in any
 * column label is one: the words are ASCII and each arrow is one cell, so the
 * classification is exact rather than a heuristic.
 */
static bool label_is_glyph(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    if (!p || p[0] < 0x80)
        return false;

    const int extra = (p[0] & 0xE0) == 0xC0 ? 1
                    : (p[0] & 0xF0) == 0xE0 ? 2
                    : (p[0] & 0xF8) == 0xF0 ? 3
                    : 0;

    if (!extra)
        return false;

    for (int i = 1; i <= extra; i++)
        if (p[i] < 0x80 || p[i] > 0xBF)   /* malformed continuation */
            return false;

    return p[extra + 1] == '\0';
}

static void paint_column_range(int x0, int x1, bool desk_right, label_rot_t rot,
                               const char *(*label_at)(int),
                               const char *const *ovr, int y_last)
{
    /* One sacrificial row and column: exactly one pixel is lost at the top-left
     * of a window (docs/panel-geometry.md, "The first row and column are
     * swallowed"). The row is 44, black margin, and the column is one to the
     * left of the green -- 21 on the left column, which is off the glass, and
     * 386 on the right, which is the framebuffer's last column and is repainted
     * by the desktop's first frame a moment later. The bottom strip already
     * pays its column the same way at 66, and the operator has seen no artefact
     * at that edge, so the sacrifice is known to work rather than assumed. */
    const int wx = x0 - 1;
    const int wy = COL_Y0 - 1;
    const int width = x1 - wx + 1;                  /* 46 */

    /* How many slots this column draws. An app may draw fewer than the desktop
     * does; the buttons keep their geometry. */
    const int n_slots = (s_margin_mode == DISPLAY_MARGINS_APP) ? s_col_n : COL_N;

    /*
     * THE WINDOW STILL RUNS THE FULL COLUMN HEIGHT, even when fewer slots are
     * drawn, and that is deliberate rather than left over.
     *
     * The slots below the last one must be painted black, because the desktop
     * painted five of them at boot and leaving the window short would let its
     * labels survive underneath -- which is exactly what happened when this was
     * limited to the drawn slots: F11 and Super+D reappeared in the two spare
     * slots, half-covered by the app's black background.
     *
     * An earlier note here claimed a full-height window also clipped the app's A
     * button. That was wrong, and the order of operations is the proof: this
     * painter runs before the app draws its controls, so anything it writes is
     * painted over a moment later. The A clipping the operator saw came from the
     * push band's own right edge, not from this window.
     *
     * AND THE WINDOW IS NOT ALWAYS THE WHOLE COLUMN ANY MORE. `y_last` lets a caller
     * repaint only the slots whose words changed, which matters because the column is
     * GLASS and a drawn control can sit under it: on the Game Boy, A's right 22 px
     * live under the right column at rows 341..414, and those rows belong to slots 3
     * and 4 -- the blank ones. Repainting the full height there means covering A and
     * then having the app draw it again, which the operator could see as a clip and a
     * redraw on every Hold press. Stopping at slot 2's last row does not touch A at
     * all, so there is nothing to repair.
     */
    int y_end = (y_last < COL_Y1) ? y_last : COL_Y1;

    if (y_end < wy)
        return;

    const int height = y_end - wy + 1;
    const int band = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / width;
    label_pos_t label[COL_N];
    int y = wy;
    bool first = true;

    if (band < 1)
        return;

    /* Labels are centred horizontally in the face inset by the BORDER, not by
     * the radius. A column is only 45 px wide, so a 10 px inset on each side
     * would leave 25 px and the word "Right" is 40 -- the tightest fit on the
     * glass had to be measured rather than picked. The radius is not needed
     * horizontally because a label is centred in an 83-row slot and the rounded
     * corners only reach ten rows in from each end, so no glyph can land in one
     * however wide it is; button_pixel() would clip it if it ever could. */
    for (int s = 0; s < n_slots; s++)
    {
        int g0 = s == 0 ? COL_Y0 : col_slot_y(s) + BTN_SEP;
        int g1 = col_slot_y(s + 1) - 1;

        /* An override wins over the table for that one slot. */
        const char *text = (ovr && ovr[s]) ? ovr[s] : label_at(s);

        /*
         * A GLYPH IS DRAWN UPRIGHT AND AT DOUBLE SIZE, WHATEVER THE COLUMN DOES
         * WITH ITS WORDS.
         *
         * Upright because rotating an arrow changes which way it points, which is
         * the fault this function's comment above records. Double size because a
         * single 8x16 cell in a 41 px face reads as a smudge from arm's length,
         * and the operator asked for it twice the size.
         *
         * THE DOUBLED BOX STILL FITS THE FACE with room to spare: 16 px wide
         * against 41, and 32 tall against a face of about 61 between the corner
         * radii. It is centred by label_place() like anything else, so the arrow
         * stays on the axis of the button it belongs to rather than growing off
         * one edge -- which is the failure this would have had if the drawing were
         * grown from its top-left instead.
         *
         * The nudge below still applies afterwards, and a glyph never has one.
         */
        label_place(text, x0 + BTN_BORDER, x1 - BTN_BORDER,
                    g0 + BTN_RADIUS, g1 - BTN_RADIUS,
                    label_is_glyph(text) ? LABEL_UPRIGHT : rot,
                    label_is_glyph(text) ? 2 : 1,
                    &label[s]);

        /* Then the slot's nudge, clamped inside the face: label_place() already
         * guarantees the word fits, so a nudge large enough to push it out is a
         * caller error and the clamp keeps it on the button rather than
         * spilling into the separator. */
        const int dy = s_lab_dy[desk_right ? 0 : 1][s];

        if (dy)
        {
            const int top = g0 + BTN_RADIUS;
            const int y = label[s].y + dy;

            label[s].y = y < top ? top : y;
        }
    }

    /* The window is the whole column; every transfer below continues it. */
    spi_device_acquire_bus(s_spi, portMAX_DELAY);
    set_window_bus(wx, wy, width, height);
    gpio_set_level(LCD_CS, 0);

    while (y < wy + height)
    {
        int rows = wy + height - y > band ? band : wy + height - y;

        for (int r = 0; r < rows; r++)
        {
            int yy = y + r;

            for (int i = 0; i < width; i++)
            {
                int x = wx + i;
                uint16_t c = 0x0000;

                if (x >= x0 && x <= x1)
                {
                    /* Which button's rows this is, if any: a separator row
                     * belongs to no button, which is what leaves the gap. The
                     * fill starts two rows into every slot but the first, and
                     * ends one row before the next slot begins. */
                    for (int s = 0; s < n_slots; s++)
                    {
                        int g0 = s == 0 ? COL_Y0 : col_slot_y(s) + BTN_SEP;
                        int g1 = col_slot_y(s + 1) - 1;

                        if (yy < g0 || yy > g1)
                            continue;

                        if (s_nochrome[desk_right ? 0 : 1][s])
                        {
                            /* No box; the label alone, on the glass. */
                            if (label_bit(&label[s], x, yy))
                                c = label_fg();
                            break;
                        }

                        c = button_pixel(x, yy, x0, g0, x1, g1,
                                         column_corners(s, desk_right));
                        /* Gated on the fill, so a glyph can never eat into the
                         * border, and an empty label -- the reserved slot on the
                         * right, the whole of the left column for now -- is a
                         * no-op rather than a special case. */
                        if (c == s_col_fill && label_bit(&label[s], x, yy))
                            c = label_fg();
                        break;
                    }
                }

                s_tx[r * width + i] = swap16(c);
            }
        }

        push_band(&first, (size_t)(rows * width));

        y += rows;
    }

    gpio_set_level(LCD_CS, 1);
    spi_device_release_bus(s_spi);
}

/*
 * A COLUMN, FULL HEIGHT. The common case, and the one that must clear the desktop's
 * own words out of the slots an app does not use.
 *
 * ANY CALLER OF THIS THAT RUNS WHILE AN APP OWNS THE GLASS MUST REPAINT THE APP'S
 * DRAWN CONTROLS AFTERWARDS. The window spans the full column height, which can sit
 * over a control the app painted: on the Game Boy, A's right 22 px are under the right
 * column at rows 341..414. `paint_column_range()` exists so a repaint that only
 * changes words need not pay that, and this wrapper is kept for the cases that
 * genuinely need the whole column -- start-up, mode changes, and a single-slot
 * relabel.
 */
static void paint_column(int x0, int x1, bool desk_right, label_rot_t rot,
                         const char *(*label_at)(int),
                         const char *const *ovr)
{
    paint_column_range(x0, x1, desk_right, rot, label_at, ovr, COL_Y1);
}

/* All three margin groups, painted in the current mode.
 *
 * The one place that decides what the margins say, so display_init() and
 * display_margins_set() cannot disagree about the order or the arguments --
 * which is the same reason the geometry lives in one header. */
/* The override pointers for one column, or NULL when no slot is overridden.
 *
 * THE OBVIOUS VERSION OF THIS WAS WRONG AND CRASHED THE BOARD. It cast
 * `s_ovr[col]` -- a char[COL_N][OVR_MAX] -- to `const char **` and returned it.
 * A pointer array and a 2-D char array are not the same layout: the compiler
 * reads element i of a `const char *const *` at offset i * sizeof(pointer),
 * while the rows of the char array are OVR_MAX apart. So ovr[1] read eight bytes
 * out of the middle of row 0, painted a button from that garbage pointer, and
 * the watch reset. On the glass it presented as `tama do speed` rebooting the
 * board.
 *
 * So the pointers are built into a real array first. It is static because
 * paint_column() reads it only for the duration of the call it is an argument
 * to, and because two columns are never painted concurrently -- one writer of
 * the glass, which is the rule everything in this file already depends on.
 */
static const char *s_ovr_ptr[2][COL_N];

static const char *const *overrides_for(int col)
{
    bool any = false;

    for (int i = 0; i < COL_N; i++)
    {
        s_ovr_ptr[col][i] = s_ovr_set[col][i] ? s_ovr[col][i] : NULL;

        if (s_ovr_set[col][i])
            any = true;
    }

    return any ? s_ovr_ptr[col] : NULL;
}

static void paint_margins(void)
{
    bool app = (s_margin_mode == DISPLAY_MARGINS_APP);

    paint_buttons();
    paint_column(LEFT_X0, LEFT_X1, true, LABEL_CW,
                 app ? left_label_app : left_label, overrides_for(0));
    /* CCW, not upright: the right column stands on end the same way the left
     * one does, and the two read as a mirror pair -- the left reads downward
     * from the top (CW), the right reads upward from the bottom (CCW). Both are
     * then legible to someone looking at the watch held the same way, which
     * upright text was not: it read correctly only when the watch was turned 90
     * degrees, which is not how it is held. */
    paint_column(RIGHT_X0, RIGHT_X1, false, LABEL_CCW,
                 app ? right_label_app : right_label, overrides_for(1));
}

/*
 * Say what the margins mean: the desktop's keys, or an app's inert glass.
 *
 * THE CALLER MUST BE THE ONLY WRITER OF THE GLASS when this runs -- either
 * display_init(), before the paint task exists, or an app that has already
 * called display_pixels_claim(true). That is not a stylistic preference: this
 * paints the margins synchronously, the margin painters use s_tx and the SPI
 * bus, and paint_task uses the same two for the framebuffer. Under ownership
 * the painter takes its notification and returns without touching either
 * (DSP-005's rule), so a claimed caller has the bus to itself; anything else
 * would be the second-writer race that scrambled the taskbar once already.
 *
 * It is deliberately NOT routed through paint_task as a flag like
 * display_repaint_all(). It cannot be: the interesting transition -- an app
 * taking the screen -- happens while the painter is suppressed, so a request
 * left for the painter would be dropped exactly when it is wanted. Ownership is
 * what makes the synchronous version safe, so ownership is what it requires.
 */
/* Whether the bottom strip's touch target is doubled. Read by touch.c, written by
 * an app at start. See display_margin_strip_tall(). */
static volatile bool s_strip_tall;

void display_margin_strip_tall(bool tall)
{
    s_strip_tall = tall;
}

bool display_margin_strip_is_tall(void)
{
    return s_strip_tall;
}

void display_margins_set(display_margins_t mode)
{
    /* Returning the glass to the desktop also returns the strip to its drawn
     * height, so an app cannot leave the desktop more eager than it found it. */
    if (mode == DISPLAY_MARGINS_DESKTOP)
        s_strip_tall = false;

    if (!s_fb || mode == s_margin_mode)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_margin_mode = mode;
    paint_margins();
    xSemaphoreGive(s_lock);
}

display_margins_t display_margins_get(void)
{
    return s_margin_mode;
}

/*
 * Relabel one column button, and repaint that column.
 *
 * For the three toggles whose meaning changes while an app runs: Pause becomes
 * Resume, Speed shows the rate it will select next, Sound shows whether it is
 * on. Same sole-writer rule as display_margins_set() -- the caller must have
 * claimed the pixels -- and the same reason it repaints synchronously rather
 * than asking the paint task, which is suppressed while an app owns the glass.
 *
 * `col` is 0 for the left column and 1 for the right. An empty label clears the
 * override and the edges.h table applies again.
 */
void display_margin_label(int col, int index, const char *text)
{
    if (!s_fb || col < 0 || col > 1 || index < 0 || index >= COL_N)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (text && *text)
    {
        strncpy(s_ovr[col][index], text, OVR_MAX - 1);
        s_ovr[col][index][OVR_MAX - 1] = '\0';
        s_ovr_set[col][index] = true;
    }
    else
    {
        s_ovr[col][index][0] = '\0';
        s_ovr_set[col][index] = false;
    }

    /* Only the app's own column has overrides, and only in APP mode; repainting
     * a desktop column here would fight the painter's record of it. */
    if (s_margin_mode != DISPLAY_MARGINS_APP)
    {
        xSemaphoreGive(s_lock);
        return;
    }

    if (col == 0)
        paint_column(LEFT_X0, LEFT_X1, true, LABEL_CW, left_label_app, overrides_for(0));
    else
        paint_column(RIGHT_X0, RIGHT_X1, false, LABEL_CCW, right_label_app, overrides_for(1));

    xSemaphoreGive(s_lock);
}

/*
 * A WHOLE COLUMN'S LABELS, PAINTED ONCE.
 *
 * The same override channel as display_margin_label(), with the repaint hoisted out
 * of the loop. See the header for why the distinction is not cosmetic: six calls to
 * the single-slot setter would push the column six times and show the change as a
 * cascade, which is the wrong way for a button whose entire purpose is that five
 * words change at the same instant.
 */
void display_margin_labels(int col, const char *const *texts, int last_slot)
{
    if (!s_fb || col < 0 || col > 1 || !texts)
        return;

    if (last_slot < 0)
        last_slot = 0;
    if (last_slot > COL_N - 1)
        last_slot = COL_N - 1;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    for (int i = 0; i < COL_N; i++)
    {
        const char *text = texts[i];

        if (text && *text)
        {
            strncpy(s_ovr[col][i], text, OVR_MAX - 1);
            s_ovr[col][i][OVR_MAX - 1] = '\0';
            s_ovr_set[col][i] = true;
        }
        else
        {
            s_ovr[col][i][0] = '\0';
            s_ovr_set[col][i] = false;
        }
    }

    /* Only an app's own column is overridable, and only in APP mode -- the same
     * rule, and the same early exit, as the single-slot setter. */
    if (s_margin_mode != DISPLAY_MARGINS_APP)
    {
        xSemaphoreGive(s_lock);
        return;
    }

    /* Down to the last row of the last slot asked for. `col_slot_y(last_slot + 1)`
     * is the first row of the NEXT slot, so subtracting one stops at this slot's
     * bottom edge; for the last slot there is no next, and COL_Y1 is the stop. */
    const int y_last = (last_slot + 1 < COL_N) ? col_slot_y(last_slot + 1) - 1
                                               : COL_Y1;

    if (col == 0)
        paint_column_range(LEFT_X0, LEFT_X1, true, LABEL_CW, left_label_app,
                           overrides_for(0), y_last);
    else
        paint_column_range(RIGHT_X0, RIGHT_X1, false, LABEL_CCW, right_label_app,
                           overrides_for(1), y_last);

    xSemaphoreGive(s_lock);
}

/*
 * Push a caller's pixels to an arbitrary panel rectangle, WITH NO OWNERSHIP
 * REQUIREMENT.
 *
 * This exists for the status strip in rows 1..43, which is above the framebuffer
 * and inside no app's territory, so `display_panel_rows()`'s refusal -- correct
 * for anything that might be drawing over a picture -- is backwards for it. The
 * strip must stay visible while an emulator owns the framebuffer, which is the
 * whole reason it lives there rather than in the taskbar.
 *
 * THREE THINGS MAKE IT SAFE WITHOUT A LOCK, and each is a property already in this
 * file rather than a new promise:
 *
 *   - `push_pixels_raw_buf()` acquires the SPI bus and programs the window inside
 *     that acquisition, so each band is atomic against another writer. That is the
 *     same guarantee the app blit and the margin painter already rely on.
 *   - The pixels belong to the CALLER. `display_panel_rows()` writes into
 *     `s_tx_app`, which `gamepad_paint()` also uses; borrowing it here would race
 *     an app drawing its controls. A caller's own buffer cannot race anybody.
 *   - It touches no framebuffer, no `s_vt` and no `s_shown` cell record. There is
 *     no state for a second writer to corrupt, so ownership is irrelevant to it by
 *     construction rather than by permission.
 *
 * Coordinates are CONTROLLER coordinates, the same space `edges.h` and
 * `display_panel_rows()` use: x from PANEL_COL_OFFSET, y from 0. Pixels must
 * already be in the panel's byte order.
 */
bool display_panel_push(int cx, int cy, int w, int h, const uint16_t *pixels)
{
    if (!s_spi || !pixels || w <= 0 || h <= 0)
        return false;

    /* Refuse a rectangle that would be clipped rather than sending part of it. A
     * silently truncated bar is worse than one that does not appear, and the
     * strip's placement is arithmetic that can be checked here. */
    if (cx < 0 || cy < 0 ||
        cx + w > PANEL_COL_OFFSET + DISPLAY_PANEL_W ||
        cy + h > DISPLAY_PANEL_H)
        return false;

    /* AND THE BAND'S OWN RESULT, which used to be discarded. A caller that is
     * drawing a one-line label needs to know a band was dropped, because the
     * alternative is recording the label as painted when it is not on the glass. */
    return push_pixels_raw_buf(cx, cy, w, h, (uint16_t *)pixels);
}

/*
 * Push a picture in PANEL coordinates, past the framebuffer's bottom edge.
 *
 * display_picture_rows() works in framebuffer coordinates and clips to the
 * 320x416 rectangle, which is correct for a picture and wrong for furniture. The
 * glass is 502 rows tall and the framebuffer stops at row 460, so the 41 rows
 * below it are visible, are addressable, and already carry the bottom margin
 * buttons -- but an app drawing through the framebuffer path cannot reach them.
 * This is that path with the clip removed.
 *
 * Coordinates are the panel's own, the same space edges.h works in: x from
 * PANEL_COL_OFFSET (22) and y from 0, both inclusive. A caller converting from
 * framebuffer coordinates adds FB_X + PANEL_COL_OFFSET to x and FB_Y to y.
 *
 * The row callback gets `row` counted from the region's top, which is what makes
 * it usable for a shape defined in framebuffer terms: the offset is applied here,
 * once, rather than by every callback.
 *
 * Refuses unless the pixels are claimed, on the same reasoning as
 * display_picture_rows(): the painter must not be racing this for the bus.
 */
bool display_panel_rows(int cx, int cy, int w, int h, display_row_fn fn)
{
    if (!s_fb || !fn || w <= 0 || h <= 0)
        return false;
    if (!s_pixel_owner)
        return false;

    /* Clipped to the panel rather than to the framebuffer. Anything off the glass
     * is dropped, so a layout mistake shows as a missing edge instead of as
     * writes into the controller's hidden RAM columns. */
    int x0 = cx < 0 ? 0 : cx;
    int y0 = cy < 0 ? 0 : cy;
    int x1 = cx + w;
    int y1 = cy + h;

    /* THE HORIZONTAL BOUND IS OFFSET, and getting it wrong here would have cut
     * 22 columns off the right of the visible glass. The controller's RAM is 432
     * columns wide but the glass starts at column PANEL_COL_OFFSET, so the last
     * visible column is PANEL_COL_OFFSET + DISPLAY_PANEL_W - 1 = 431. Clipping at
     * DISPLAY_PANEL_W alone would treat the glass's right edge as 410 and leave
     * the strip from 411 to 431 unwritten -- invisible on a black picture and
     * obvious the moment a background spans the full width. edges.h has the same
     * expression as RIGHT_X1; this is deliberately the same arithmetic rather
     * than a shared macro because edges.h includes display.h, not the reverse. */
    if (x1 > PANEL_COL_OFFSET + DISPLAY_PANEL_W)
        x1 = PANEL_COL_OFFSET + DISPLAY_PANEL_W;
    if (y1 > DISPLAY_PANEL_H)
        y1 = DISPLAY_PANEL_H;
    if (x0 >= x1 || y0 >= y1)
        return false;

    const int dw = x1 - x0;
    const int col = x0 - cx;

    int band = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / dw;
    if (band > BAND_ROWS)
        band = BAND_ROWS;
    if (band < 1)
        band = 1;

    for (int yy = y0; yy < y1; yy += band)
    {
        int rows = (y1 - yy) > band ? band : (y1 - yy);

        for (int r = 0; r < rows; r++)
            fn(NULL, (yy + r) - cy, col, s_tx_app + (size_t)r * dw, dw);

        push_pixels_raw_buf(x0, yy, dw, rows, s_tx_app);
    }

    return true;
}

/*
 * The margin buttons' own colours, so an app drawing on the framebuffer can
 * match them instead of writing the same three numbers again.
 *
 * A COPY OF THE SAME CONSTANTS, not a parallel palette: these are the values
 * paint_buttons() and paint_column() use, so a change to the buttons moves the
 * app's furniture with them. Writing 0x58CB into pm.c would have worked today
 * and silently diverged the first time the border was tuned -- the same drift
 * edges.h exists to prevent for geometry.
 */
void display_margin_colours(uint16_t *fill, uint16_t *edge, uint16_t *label)
{
    if (fill)  *fill  = s_col_fill;
    if (edge)  *edge  = s_col_edge;
    if (label) *label = label_fg();
}

/*
 * Set the colours the margin buttons are painted with, and repaint them.
 *
 * THE REPAINT IS THE POINT. These are pixels outside the framebuffer, so the
 * desktop's own invalidate-and-compose does not touch them: without this the new
 * colours would not appear until something else happened to redraw a margin,
 * which on a still screen is never. The columns and the strip are repainted
 * whole rather than diffed, because there are three of them and a partial repaint
 * that got a corner wrong would be a fault nobody could see later.
 *
 * `label` of 0 means "keep the terminal's own label colour" rather than black --
 * a preset that wants the existing green passes 0 and gets it, since green is
 * index 2 of the palette and 0 would be a real colour choice that happens to
 * pack to the same word as "unset".
 */
void display_margin_colours_set(uint16_t fill, uint16_t edge, uint16_t label)
{
    s_col_fill = fill;
    s_col_edge = edge;
    s_label_override = label != 0;
    s_label_col = label;

    /* paint_margins() DIRECTLY, not display_margins_set(): that one returns
     * early when the mode is unchanged, which it always is here, so going
     * through it would set the colours and repaint nothing. The lock is taken
     * because the painter runs from other tasks. */
    if (s_fb)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        paint_margins();
        xSemaphoreGive(s_lock);
    }
}

/*
 * Define what the theme's reserved palette slot renders as, in RGB565, and
 * repaint. `rgb565 == 0` clears the reservation and restores the standard colour.
 *
 * THE FULL REPAINT IS REQUIRED, not an invalidate: the desktop caches cells and
 * redraws only what differs from its own record, so changing the palette alone
 * would leave every already-painted cell in the old colour until something
 * happened to change it. Changing what an index MEANS is the one case where the
 * whole grid has to be drawn again.
 *
 * It is safe at boot -- td_full_redraw() on a desktop that has not composed yet
 * just leaves the mark set -- and that matters, because this is first called from
 * board_apps_register() before the first frame.
 */
void display_theme_colour_set(uint16_t rgb565)
{
    s_pal_reserved_set = rgb565 != 0;
    s_pal_reserved = rgb565;

    td_full_redraw();
}

/*
 * The single answer to "is this slot a button?", asked by the painter and by the
 * touch driver.
 *
 * Three ways a slot is not live, and they are all the same statement: it is past
 * the app's drawn count, its graphic has been removed, or the index is outside the
 * slot's own range. The bottom strip has BTN_N slots for a whole row of three, so
 * it keeps its own bound rather than sharing COL_N.
 *
 * NOT BULLETPROOF AGAINST A SECOND WRITER, and that is acceptable: s_col_n and
 * s_nochrome are written only from the app's own task at start and stop, and the
 * touch driver reads them. A read that races a write can be a slot stale for one
 * poll, which is a press accepted or refused once -- not a stuck state.
 */
bool display_margin_slot_live(int col, int index)
{
    if (index < 0)
        return false;

    if (col == 2)
        return index < BTN_N && !s_nochrome[2][index];

    if (col != 0 && col != 1)
        return false;

    return index < s_col_n && !s_nochrome[col][index];
}

/*
 * Set how many column slots an app draws. Defaults to COL_N; pass COL_N to
 * restore. Repaints both columns, because the visible change is immediate and
 * routing it through the paint task would drop it exactly when it is wanted.
 */
void display_margin_column_slots(int n)
{
    if (!s_fb || n < 0 || n > COL_N || n == s_col_n)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_col_n = n;

    if (s_margin_mode == DISPLAY_MARGINS_APP)
    {
        paint_column(LEFT_X0, LEFT_X1, true, LABEL_CW, left_label_app, overrides_for(0));
        paint_column(RIGHT_X0, RIGHT_X1, false, LABEL_CCW, right_label_app, overrides_for(1));
    }

    xSemaphoreGive(s_lock);
}

/*
 * Remove or restore a slot's button graphic.
 *
 * `col` is 0 for the left column, 1 for the right, 2 for the bottom strip. With
 * the graphic off the slot paints black and only its label appears, which is for
 * an app that supplies its own control on the framebuffer and does not want two
 * drawn buttons for one duty.
 *
 * Repaints the affected edge, because a chrome change is visible immediately and
 * asking the paint task would drop it -- the same reason display_margin_label()
 * repaints synchronously.
 */
void display_margin_chrome(int col, int index, bool on)
{
    if (!s_fb || col < 0 || col > 2 || index < 0 || index >= COL_N)
        return;
    if (col == 2 && index >= BTN_N)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    s_nochrome[col][index] = !on;

    if (s_margin_mode == DISPLAY_MARGINS_APP)
    {
        if (col == 2)
            paint_buttons();
        else if (col == 0)
            paint_column(LEFT_X0, LEFT_X1, true, LABEL_CW, left_label_app, overrides_for(0));
        else
            paint_column(RIGHT_X0, RIGHT_X1, false, LABEL_CCW, right_label_app, overrides_for(1));
    }

    xSemaphoreGive(s_lock);
}

/*
 * Nudge one column slot's label vertically, and repaint that column.
 *
 * `dy` is in pixels and positive is down the glass. 0 restores the centred
 * position, which is the default for every slot.
 *
 * Repaints synchronously for the same reason the other margin setters do: a
 * label moved by a pixel is visible immediately, and asking the paint task to do
 * it would drop the request while the app owns the screen. Same rule as
 * display_margin_label(): call only as the sole writer of the glass.
 */
void display_margin_label_dy(int col, int index, int dy)
{
    if (!s_fb || (col != 0 && col != 1) || index < 0 || index >= COL_N)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    s_lab_dy[col][index] = dy;

    if (s_margin_mode == DISPLAY_MARGINS_APP)
    {
        if (col == 0)
            paint_column(LEFT_X0, LEFT_X1, true, LABEL_CW, left_label_app, overrides_for(0));
        else
            paint_column(RIGHT_X0, RIGHT_X1, false, LABEL_CCW, right_label_app, overrides_for(1));
    }

    xSemaphoreGive(s_lock);
}

/*
 * Relabel one bottom-strip bar, and repaint the strip.
 *
 * The strip is repainted whole rather than per bar: it is one window, one bus
 * acquisition and one transfer, so painting one bar in isolation would cost the
 * same as painting three and would break the single-window rule the painter
 * relies on.
 *
 * Same rules as display_margin_label(): the caller must already own the pixels,
 * `index` is 0..BTN_N-1, and an empty string restores the edges.h default.
 */
void display_margin_btn_label(int index, const char *text)
{
    if (!s_fb || index < 0 || index >= BTN_N)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (text && *text)
    {
        strncpy(s_ovr_btn[index], text, OVR_MAX - 1);
        s_ovr_btn[index][OVR_MAX - 1] = '\0';
        s_ovr_btn_set[index] = true;
    }
    else
    {
        s_ovr_btn[index][0] = '\0';
        s_ovr_btn_set[index] = false;
    }

    /* Only meaningful in APP mode; a desktop strip belongs to the painter. */
    if (s_margin_mode == DISPLAY_MARGINS_APP)
        paint_buttons();

    xSemaphoreGive(s_lock);
}

static void paint_task(void *arg)
{
    (void)arg;

    for (;;)
    {
        /* The rows that changed, flushed as contiguous runs.
         *
         * The previous version kept one span from the topmost changed row to
         * the bottommost and pushed that. It repaints far more than it needs
         * to when two changes are far apart -- one cell at the top of the
         * screen and one at the bottom made the span the whole panel, which is
         * what the once-a-second terminal-size query did: it parks the cursor
         * in the bottom-right corner to measure the terminal, so the cursor
         * cell near the top and the cell it touched at the bottom stretched
         * the span over all 400 rows. A run per contiguous block of rows means
         * a screen that changed in two places costs two bands, not a frame.
         *
         * The column extent of each run is tracked too. Rows alone are not
         * enough: this desktop repaints a whole column of icons on a single
         * pointer move, which is one contiguous run of 23 rows but only 8
         * pixels wide -- pushed as a full-width band that is 96 per cent of
         * the framebuffer for a change that touches one column. */
        int run_lo = -1, run_hi = -1;   /* pixel rows of the open run */
        int run_x0 = 0, run_x1 = 0;     /* pixel columns of the open run */
        /* Where the cursor was drawn last frame; the cell it leaves has to be
         * painted back, and this is what makes that happen exactly once. */
        int old_cur_col = s_cur_col, old_cur_row = s_cur_row;

        s_cur_col = s_cur_row = -1;

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        xSemaphoreTake(s_lock, portMAX_DELAY);

        /* Someone else owns the pixels. Take the notification and drop it --
         * not painting is the whole point, and the cursor bookkeeping has to
         * stay consistent for when ownership comes back. */
        if (s_pixel_owner)
        {
            s_paint_suppressed++;
            s_cur_col = s_cur_row = -1;
            s_vt->dirty = false;
            xSemaphoreGive(s_lock);
            continue;
        }

        s_paint_frames++;

        /* A whole-screen repaint was requested. Invalidate the record of what
         * is on the glass so the comparison below finds every cell changed --
         * which reuses the one code path that already knows how to paint and
         * flush, rather than adding a second one beside it. */
        if (s_force_full)
        {
            s_force_full = false;
            memset(s_shown, 0xFF, TD_VT_MAX_ROWS * TD_VT_MAX_COLS * sizeof(*s_shown));
            s_cur_col = s_cur_row = -1;
        }

        for (int r = 0; r < s_rows; r++)
        {
            int row_x0 = DISPLAY_W, row_x1 = 0;

            for (int c = 0; c < s_cols; c++)
            {
                td_vcell_t want;
                td_vcell_t *have = &s_shown[r * TD_VT_MAX_COLS + c];
                bool cur = s_cursor_draw && s_vt->cursor_visible &&
                           s_vt->cx == c && s_vt->cy == r;

                want = s_vt->cells[r * TD_VT_MAX_COLS + c];
                if (want.ch == have->ch && want.fg == have->fg &&
                    want.bg == have->bg && !cur &&
                    !(old_cur_col == c && old_cur_row == r))
                    continue;               /* and nothing to un-invert */
                paint_cell(c, r, want, cur);
                *have = want;
                if (cur)
                {
                    s_cur_col = c;
                    s_cur_row = r;
                }
                if (c * CELL_W < row_x0)
                    row_x0 = c * CELL_W;
                if ((c + 1) * CELL_W > row_x1)
                    row_x1 = (c + 1) * CELL_W;
            }

            if (row_x1 > row_x0)
            {
                if (run_lo >= 0 && r * CELL_H == run_hi)
                {
                    /* Its first row follows the open run: extend. */
                    if (row_x0 < run_x0)
                        run_x0 = row_x0;
                    if (row_x1 > run_x1)
                        run_x1 = row_x1;
                    run_hi = (r + 1) * CELL_H;
                }
                else
                {
                    if (run_lo >= 0)
                        flush_rect(run_x0, run_lo, run_x1, run_hi);
                    run_lo = r * CELL_H;
                    run_hi = (r + 1) * CELL_H;
                    run_x0 = row_x0;
                    run_x1 = row_x1;
                }
            }
            else if (run_lo >= 0)
            {
                flush_rect(run_x0, run_lo, run_x1, run_hi);
                run_lo = -1;
            }
        }
        if (run_lo >= 0)
            flush_rect(run_x0, run_lo, run_x1, run_hi);
        s_vt->dirty = false;
        xSemaphoreGive(s_lock);
    }
}

/* ---- td_vterm plumbing ------------------------------------------------- */

static void vt_reply(void *user, const char *data, int len)
{
    (void)user;
    if (s_reply)
        s_reply(data, len);
}

int display_cols(void) { return s_cols; }
int display_rows(void) { return s_rows; }

void display_set_bell(void (*fn)(void *user), void *user)
{
    s_bell = fn;
    s_bell_user = user;
    if (s_vt)
    {
        s_vt->bell = fn;
        s_vt->bell_user = user;
    }
}

void display_boot_pattern(bool on)
{
    s_boot_pattern = on;
}

bool display_init(display_reply_fn reply)
{
    spi_bus_config_t bus = {
        .mosi_io_num = LCD_D0,
        .miso_io_num = LCD_D1,
        .sclk_io_num = LCD_SCK,
        .quadwp_io_num = LCD_D2,
        .quadhd_io_num = LCD_D3,
        .max_transfer_sz = 0x40000 + 8,
        /* GPIO_PINS routes the quad lines through the GPIO matrix rather
         * than IO_MUX, which is what LilyGo's init asks for. */
        .flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_GPIO_PINS,
    };
    /* As LilyGo: command_bits and address_bits are fixed on the DEVICE, chip
     * select is -1 because it is driven by hand, and the device is
     * half-duplex so the command/address phases are output-only. */
    spi_device_interface_config_t dev = {
        .command_bits = 8,
        .address_bits = 24,
        .mode = 0,
        .clock_speed_hz = LCD_SPI_HZ,
        .spics_io_num = -1,
        .flags = SPI_DEVICE_HALFDUPLEX,
        .queue_size = 8,
    };

    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK)
    {
        ESP_LOGE(TAG, "SPI2 bus did not start");
        return false;
    }
    if (spi_bus_add_device(SPI2_HOST, &dev, &s_spi) != ESP_OK)
    {
        ESP_LOGE(TAG, "the panel device did not register");
        return false;
    }

    s_lock = xSemaphoreCreateMutex();
    s_reply = reply;
    palette_init();
    if (!panel_init())
        return false;

    s_vt = heap_caps_calloc(1, sizeof(*s_vt),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_shown = heap_caps_calloc(TD_VT_MAX_ROWS * TD_VT_MAX_COLS,
                               sizeof(*s_shown),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_fb = heap_caps_malloc((size_t)DISPLAY_W * DISPLAY_H * 2,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_vt || !s_shown || !s_fb)
    {
        ESP_LOGE(TAG, "no PSRAM for the terminal (%u B vt, %u B fb)",
                 (unsigned)sizeof(*s_vt),
                 (unsigned)(DISPLAY_W * DISPLAY_H * 2));
        return false;
    }

    /*
     * THE FRAMEBUFFER IS ZEROED FIRST WHETHER OR NOT THE BANDS ARE DRAWN. It is
     * fresh PSRAM, so without this a later partial flush could put whatever was
     * in that memory onto the glass; a black framebuffer means a partial flush
     * shows black.
     */
    memset(s_fb, 0, (size_t)DISPLAY_W * DISPLAY_H * 2);

    /*
     * A test pattern before anything else. This is the only way to tell a
     * dark panel apart from a panel that is lit but showing a desktop which
     * never painted: three bands of solid colour that survive until the
     * first real paint. If these do not appear, the problem is power or the
     * QSPI framing, and the desktop is irrelevant.
     *
     * OPTIONAL, because they are visible. display_init() pushes them and
     * `panel_fill(0)` blacks the panel a moment later, so they show for about a
     * hundred milliseconds at every boot -- a diagnostic flash on a device that
     * has nothing left to diagnose about its panel. Slot B turns them off; see
     * display_boot_pattern() in display.h.
     */
    if (s_boot_pattern)
    {
        for (int y = 0; y < DISPLAY_H; y++)
        {
            uint16_t c = (y < DISPLAY_H / 3) ? 0xF800        /* red   */
                       : (y < 2 * DISPLAY_H / 3) ? 0x07E0    /* green */
                       : 0x001F;                             /* blue  */
            for (int x = 0; x < DISPLAY_W; x++)
                s_fb[(size_t)y * DISPLAY_W + x] = c;
        }
        flush_rect(0, 0, DISPLAY_W, DISPLAY_H);
        ESP_LOGI(TAG, "test pattern written: %dx%d", DISPLAY_W, DISPLAY_H);
    }

    /* Then wipe the margins this port never writes, which still hold whatever
     * the previous firmware left in the controller's RAM. */
    panel_fill(0);

    /* The margins: three bars below the framebuffer, five down each side. One
     * call, because the labels they carry depend on the mode and there is one
     * place that decides it. */
    paint_margins();

    s_cols = DISPLAY_MAX_COLS;
    s_rows = DISPLAY_MAX_ROWS;
    td_vterm_init(s_vt, s_cols, s_rows);
    /* The reply hook is a field set after init, not an init argument: the
     * terminal answers ESC [ 6 n and friends through it, and those answers
     * have to reach the desktop as input. */
    s_vt->reply = vt_reply;
    s_vt->reply_user = NULL;
    s_vt->bell = s_bell;
    s_vt->bell_user = s_bell_user;
    s_vt->cell_w = CELL_W;
    s_vt->cell_h = CELL_H;

    /* A cell that has never been drawn must not match anything, so the shown
     * grid starts as a value no real cell can hold. */
    memset(s_shown, 0xFF, TD_VT_MAX_ROWS * TD_VT_MAX_COLS * sizeof(*s_shown));

    if (xTaskCreatePinnedToCore(paint_task, "tdpaint", PAINT_STACK, NULL, 4,
                                &s_paint_task, 1) != pdPASS)
    {
        ESP_LOGE(TAG, "the painter did not start");
        return false;
    }
    return true;
}

void display_write(const uint8_t *buf, int len)
{
    if (!s_vt)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    td_vterm_write(s_vt, buf, len);
    xSemaphoreGive(s_lock);

    xTaskNotifyGive(s_paint_task);
}

/* ---- pictures ---------------------------------------------------------- */

/*
 * RGB565 BITMAPS ARE SUPPORTED; the other two formats are not.
 *
 * This port said "no picture support" and stubbed all three, which is why
 * td_picture_set_rgb_sink() is handed NULL in link_twatch.c. It is the natural
 * sink for anything that has a frame rather than a terminal: a bitmap viewer, and
 * the Tamagotchi emulator, whose output is a 300x308 RGB565 buffer.
 *
 * The work is genuinely small because the pieces already exist: s_fb is the
 * framebuffer the painter draws into, and flush_rect() copies a rectangle out of
 * it, byte-swaps it and pushes it. So this copies the bitmap in and flushes the
 * rectangle.
 *
 * TWO THINGS IT DOES NOT DO. It does not touch s_shown -- the painter's record of
 * which terminal cells it has drawn -- so the next repaint will overwrite these
 * pixels. That is correct for an app that owns the screen and wrong for one that
 * shares it, and the caller decides which by calling this only in the first case.
 * And it does not clear the pixels to the right of a short row, so a bitmap that
 * replaces a wider one leaves the old right-hand columns behind; the caller
 * should paint its full width.
 *
 * The pixels are the caller's and may be in PSRAM; the copy is row by row into
 * the framebuffer, which is also where the painter wants them.
 */
bool display_picture_rgb(void *user, int x, int y, const uint16_t *pixels, int w, int h)
{
    (void)user;

    if (!s_fb || !pixels || w <= 0 || h <= 0)
        return false;

    /* Clip rather than refuse: a frame partly off the panel is a layout mistake
     * worth showing as much of as possible, and refusing would make it a blank
     * screen with no clue why. */
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;

    if (x1 > DISPLAY_W)
        x1 = DISPLAY_W;
    if (y1 > DISPLAY_H)
        y1 = DISPLAY_H;
    if (x0 >= x1 || y0 >= y1)
        return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int r = y0; r < y1; r++)
    {
        const uint16_t *src = pixels + (size_t)(r - y) * w + (x0 - x);
        memcpy(s_fb + (size_t)r * DISPLAY_W + x0, src,
               (size_t)(x1 - x0) * sizeof(uint16_t));
    }
    xSemaphoreGive(s_lock);

    flush_rect(x0, y0, x1, y1);
    return true;
}

/*
 * Push a picture row by row, without ever materialising a converted frame.
 *
 * WHAT THIS SAVES, measured rather than argued. display_picture_rgb() above
 * copies the caller's bitmap into s_fb and then flush_rect() copies the same
 * pixels straight back out of s_fb into s_tx. Neither copy is free: s_fb is
 * 320x416x2 = 260 KB of PSRAM, far larger than the cache, so writing it is a
 * stream of cache misses and reading it back is another. On the NES this round
 * trip measured 705,665 us of CPU inside the blit over one second at 19 fps on
 * 2026-11-12 -- 37,140 us of a 52,980 us frame, 70 percent of the budget to
 * move 61,440 pixels. The picture was being converted into PSRAM, copied across
 * PSRAM, and copied out of PSRAM before anything reached the panel.
 *
 * This path goes from the caller's own representation to s_tx in ONE pass, and
 * s_tx is internal SRAM. The only PSRAM read left is whatever the caller's
 * source costs.
 *
 * WHY OWNERSHIP IS A PRECONDITION AND NOT A COMMENT. The tempting shortcut is
 * to let this quietly fall back, but a fallback would hide a real fault: the
 * cell painter READS s_fb and decides what to repaint by comparing it against
 * its own record, so a picture pushed through here without ownership would be
 * painted over on the next notification, and repaint/dcheck -- the two commands
 * whose entire job is to say whether the glass matches the framebuffer -- would
 * both start reporting on a framebuffer nobody is drawing into. Refusing makes
 * the mistake loud at the call site instead of visible only on the glass.
 */
bool display_picture_rows(void *ctx, int x, int y, int w, int h, display_row_fn fn)
{
    int x0, y0, x1, y1, dw, col, band;

    if (!s_fb || !fn || w <= 0 || h <= 0)
        return false;
    if (!s_pixel_owner)
        return false;

    /* Clipped the same way display_picture_rgb() clips, and for the same
     * reason: a picture partly off the panel shows as much of itself as fits, so
     * a layout mistake stays visible instead of becoming a blank screen. */
    x0 = x < 0 ? 0 : x;
    y0 = y < 0 ? 0 : y;
    x1 = x + w;
    y1 = y + h;

    if (x1 > DISPLAY_W)
        x1 = DISPLAY_W;
    if (y1 > DISPLAY_H)
        y1 = DISPLAY_H;
    if (x0 >= x1 || y0 >= y1)
        return false;

    dw = x1 - x0;
    col = x0 - x;

    /* Same band arithmetic and the same BAND_ROWS cap as flush_rect(), because
     * the cap is a property of this panel and not of the copy: a tall narrow
     * window tears (LCD-009), so the height is bounded whatever the width. */
    band = (int)(sizeof(s_tx) / sizeof(s_tx[0])) / dw;
    if (band > BAND_ROWS)
        band = BAND_ROWS;
    if (band < 1)
        band = 1;

    /*
     * ONE FRAME BOUNDARY BEFORE THE FIRST BAND -- see te_wait().
     *
     * Every other push in this file is a small rectangle whose cost is a fraction of a
     * refresh, so tearing there is invisible. This function is the whole-picture path,
     * the one an emulator uses, and the one whose band run straddles a refresh boundary
     * for long enough to be seen (LCD-015). Waiting once here costs at most TE_WAIT_MS
     * and puts the entire run inside one scanout window.
     *
     * IT IS DELIBERATELY NOT IN push_pixels_buf(). That is per band, so a gate there
     * would wait up to a full refresh eighteen times a frame.
     */
    te_wait();

    for (int yy = y0; yy < y1; yy += band)
    {
        int rows = (y1 - yy) > band ? band : (y1 - yy);

        /* WHAT THE CALLBACK COSTS, MEASURED WHERE IT RUNS.
         *
         * `per-frame: convert=` in nes status was derived as blit minus push, and
         * that subtraction is only valid if nothing else happens between the two
         * -- which is exactly the kind of assumption that was already wrong once
         * this cycle. Two timer reads per band is fifteen pairs a frame, which is
         * noise, so the conversion can just be timed directly instead of
         * inferred. */
        const int64_t c0 = esp_timer_get_time();

        for (int r = 0; r < rows; r++)
            fn(ctx, (yy + r) - y, col, s_tx_app + (size_t)r * dw, dw);

        s_us_convert += esp_timer_get_time() - c0;

        push_pixels_buf(x0, yy, dw, rows, s_tx_app);
    }

    return true;
}

/*
 * Paint the whole framebuffer one colour, in one go.
 *
 * This exists for the difference between an app that draws a PICTURE and one
 * that owns the SCREEN. A blit only writes the rectangle it is given, so
 * everything the desktop painter left in the framebuffer around that rectangle
 * stays there -- and the moment ownership is claimed, the painter stops, so
 * nothing will ever overwrite it. On the glass that reads as an app floating on
 * top of the console it was launched from: the pet is drawn correctly and the
 * shell's text is still legible around it. Clearing the framebuffer is the
 * missing half of taking the screen.
 *
 * WHAT IT DOES NOT TOUCH, deliberately: the glass outside the framebuffer. The
 * three button bars and the two key columns live in the panel's margins, in
 * controller coordinates, and are painted once by paint_buttons() and
 * paint_column() at init rather than by the cell painter. So they cost nothing
 * here and survive a full-screen app -- which is the intended behaviour: the
 * margins are the watch's controls, not the desktop's, and an app that covers
 * the desktop should not also disable them.
 *
 * Same locking as display_picture_rgb(): the lock covers the framebuffer write
 * and is released before flush_rect(), which uses s_tx and the SPI bus. Safe
 * only for a caller that has already claimed the pixels, because with
 * ownership set the painter takes its notification and returns without touching
 * s_tx (DSP-001, DSP-005).
 */
bool display_fill(uint16_t colour)
{
    if (!s_fb)
        return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < (size_t)DISPLAY_W * DISPLAY_H; i++)
        s_fb[i] = colour;
    xSemaphoreGive(s_lock);

    flush_rect(0, 0, DISPLAY_W, DISPLAY_H);
    return true;
}

/*
 * Test patterns, so the blit can be checked on its own.
 *
 * A bitmap that arrives wrong is indistinguishable from a bitmap that was wrong
 * to begin with, and the emulator is a lot of code to blame. These are generated
 * here, from arithmetic nobody can get wrong, and each targets a specific way a
 * copy goes bad:
 *
 *   0  colour bars        a stride fault shears the bars; a byte-order fault
 *                         swaps them (red and blue trade places)
 *   1  one-pixel grid     an off-by-one in the row copy leaves a doubled or
 *                         missing line, which is obvious on a uniform grid
 *   2  edge frame         one pixel of border all round: if it is not visible
 *                         on all four sides, the copy is clipping
 */
bool display_test_pattern(int what)
{
    /*
     * HEAP, IN PSRAM, AND NOT A STATIC ARRAY. This was `static uint16_t
     * img[DISPLAY_W * DISPLAY_H]` -- 256 KB of .bss -- and it did not fit:
     * "region dram0_0_seg overflowed by 88896 bytes". Everything static in this
     * component lands in internal DRAM by construction (extram.lf maps only
     * libtinydesk, libtdsh and libmicropython to PSRAM), and internal DRAM is
     * the board's scarcest resource at about 47 KB free.
     *
     * It is a test buffer, so nothing reads it but a memcpy; PSRAM is fine, and
     * so is failing: a pattern that cannot allocate says so instead of
     * corrupting something else. This is also the first hard number for the port
     * -- a full-panel RGB565 buffer cannot live in internal RAM, which decides
     * where the emulator's own frame goes.
     */
    uint16_t *img = (uint16_t *)malloc((size_t)DISPLAY_W * DISPLAY_H * sizeof(uint16_t));

    if (!s_fb || !img)
        return false;

    switch (what)
    {
    case 0:
    {
        static const uint16_t bars[] = {
            0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000, 0xFFE0, 0x07FF, 0xF81F,
        };
        for (int y = 0; y < DISPLAY_H; y++)
            for (int x = 0; x < DISPLAY_W; x++)
                img[(size_t)y * DISPLAY_W + x] = bars[(x * 8) / DISPLAY_W];
        break;
    }
    case 1:
        for (int y = 0; y < DISPLAY_H; y++)
            for (int x = 0; x < DISPLAY_W; x++)
                img[(size_t)y * DISPLAY_W + x] =
                    (x % 16 == 0 || y % 16 == 0) ? 0xFFFF : 0x0000;
        break;
    case 2:
    default:
        for (int y = 0; y < DISPLAY_H; y++)
            for (int x = 0; x < DISPLAY_W; x++)
                img[(size_t)y * DISPLAY_W + x] =
                    (x == 0 || y == 0 || x == DISPLAY_W - 1 || y == DISPLAY_H - 1)
                        ? 0xFFFF : 0x0841;
        break;
    }

    bool ok = display_picture_rgb(NULL, 0, 0, img, DISPLAY_W, DISPLAY_H);

    free(img);
    return ok;
}

/*
 * Claim or release the framebuffer for an app that draws pixels.
 *
 * While claimed, the paint task stops painting entirely, so a blit survives the
 * next cursor blink or taskbar tick. On release the painter's record of what it
 * has drawn (s_shown) is invalidated so the following frame repaints every cell:
 * the screen holds a picture by then, and a cell-by-cell comparison against
 * s_shown would find nothing to do and leave the picture up under the desktop.
 *
 * Idempotent in both directions, so a caller that claims twice and releases
 * twice does not corrupt the state. Releasing when nothing was claimed is a
 * no-op rather than a forced full repaint.
 */
void display_pixels_claim(bool on)
{
    if (!s_vt || !s_shown)
        return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (on == s_pixel_owner)
    {
        xSemaphoreGive(s_lock);
        return;
    }

    s_pixel_owner = on;

    if (!on)
    {
        /* Nothing on the glass matches what the painter believes, so make it
         * believe nothing: 0xFF is a cell value the grid cannot hold (the same
         * trick display_init() uses). */
        memset(s_shown, 0xFF, TD_VT_MAX_ROWS * TD_VT_MAX_COLS * sizeof(*s_shown));
        s_cur_col = s_cur_row = -1;
    }

    xSemaphoreGive(s_lock);

    /* Wake the painter either way: on claim it has to notice and stop (a
     * repaint already in flight would otherwise finish over the picture), and
     * on release it has a full frame to draw. */
    xTaskNotifyGive(s_paint_task);
}

/*
 * Force the whole framebuffer onto the glass, in one band per call.
 *
 * THIS IS THE DISCRIMINATOR FOR THE STRIPED-LEFTOVER FAULT.
 *
 * dcheck() compares the framebuffer with the cell grid, so it cannot see a fault
 * between the framebuffer and the panel -- and the panel is write-only, so
 * nothing here can read it back either. Run this on the broken screen:
 *
 *   strips gone   -> the framebuffer was right and the rectangles that should
 *                    have pushed it were dropped or truncated by the painter's
 *                    dirty-run logic. A bug in display.c's flush decisions.
 *   strips remain -> the pixels are being sent and arriving wrong, so the fault
 *                    is in the transfer path: window registers, chunking, or
 *                    the panel's own memory wrap.
 *
 * Both are plausible and they have nothing in common, which is why guessing
 * between them is expensive.
 *
 * It also repaints into s_fb from the grid first, so it corrects any cell whose
 * pixels were wrong for whatever reason -- the point is to get to a known-good
 * screen with one command.
 */
bool display_repaint_all(void)
{
    if (!s_vt || !s_paint_task)
        return false;

    /*
     * ASK THE PAINTER; DO NOT DO IT HERE.
     *
     * The first version of this painted the cells and called flush_rect() from
     * the shell's task. flush_rect() writes s_tx and takes the SPI bus, and
     * paint_task does both as well -- there is no lock between them for those,
     * because until now nothing else had ever called it. The result on the glass
     * was a scrambled taskbar and a shell that never returned, which is a second
     * writer winning a race it should not have been in.
     *
     * This is the same lesson as display_pixels_claim(): there is one framebuffer
     * and one painter, and everything that wants the screen changed must go
     * through the painter rather than beside it. So this sets a request and
     * wakes the task, and the repaint happens on the task that owns s_tx.
     */
    s_force_full = true;
    xTaskNotifyGive(s_paint_task);
    return true;
}

/*
 * Compare the glass against the model, in two independent ways.
 *
 * "Leftover pixels" has two very different causes and they belong to different
 * code. Either the framebuffer does not hold what the cell grid says it should
 * -- a painting or flushing fault, in this file -- or the cell grid itself does
 * not know the screen is clean -- a window-manager fault, in wm.c, because the
 * cells that should have been restored were never written back.
 *
 * Guessing between them is expensive, so this counts both:
 *
 *   fb_bad     cells whose 8x16 pixels in s_fb differ from what paint_cell()
 *              would draw for the same cell. Non-zero means this file failed to
 *              put the right pixels on the glass.
 *   shown_bad  cells where s_shown disagrees with s_vt->cells. Non-zero means
 *              the painter believes it has drawn something it has not, and the
 *              next comparison will skip a cell that needs repainting.
 *
 * Both are counted against the live grid, so the caller should run it after
 * whatever reproduces the fault and before anything else changes the screen.
 */
void display_check_cells(int *fb_bad, int *shown_bad, int *first_col, int *first_row)
{
    int fbb = 0, shb = 0, fc = -1, fr = -1;

    if (!s_fb || !s_vt || !s_shown)
    {
        if (fb_bad)
            *fb_bad = -1;
        if (shown_bad)
            *shown_bad = -1;
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    for (int r = 0; r < s_rows; r++)
        for (int c = 0; c < s_cols; c++)
        {
            td_vcell_t want = s_vt->cells[r * TD_VT_MAX_COLS + c];
            td_vcell_t *have = &s_shown[r * TD_VT_MAX_COLS + c];

            if (want.ch != have->ch || want.fg != have->fg || want.bg != have->bg)
            {
                if (shb == 0)
                {
                    fc = c;
                    fr = r;
                }
                shb++;
            }

            /* What the cell SHOULD look like, byte for byte. The cursor is
             * excluded: it blinks, so its inversion is legitimately not what
             * the grid says at any given instant. */
            if (s_cursor_draw && s_vt->cursor_visible && s_vt->cx == c && s_vt->cy == r)
                continue;

            const uint8_t *glyph = font8x16_glyph(want.ch);
            uint16_t fg = palette_at(want.fg);
            uint16_t bg = palette_at(want.bg);
            bool bad = false;

            for (int y = 0; y < CELL_H && !bad; y++)
            {
                uint8_t bits = (fg == bg || !glyph) ? 0 : glyph[y];
                const uint16_t *dst = s_fb + (size_t)(r * CELL_H + y) * DISPLAY_W + c * CELL_W;

                for (int bit = 0; bit < CELL_W; bit++)
                    if (dst[bit] != ((bits & (0x80 >> bit)) ? fg : bg))
                    {
                        bad = true;
                        break;
                    }
            }

            if (bad)
            {
                if (fbb == 0 && fc < 0)
                {
                    fc = c;
                    fr = r;
                }
                fbb++;
            }
        }

    xSemaphoreGive(s_lock);

    if (fb_bad)
        *fb_bad = fbb;
    if (shown_bad)
        *shown_bad = shb;
    if (first_col)
        *first_col = fc;
    if (first_row)
        *first_row = fr;
}

bool display_pixels_claimed(void)
{
    return s_pixel_owner;
}

void display_paint_stats(uint32_t *painted, uint32_t *suppressed, bool *owned)
{
    if (painted)
        *painted = s_paint_frames;
    if (suppressed)
        *suppressed = s_paint_suppressed;
    if (owned)
        *owned = s_pixel_owner;
}

/* Unsupported: 8-bit and run-length pictures. Kept as stubs rather than deleted
 * so the sink contract stays complete, and so a caller that asks for one gets a
 * clean false instead of a link error. */
bool display_picture(void *user, int x, int y, const uint8_t *pixels, int w, int h)
{
    (void)user; (void)x; (void)y; (void)pixels; (void)w; (void)h;
    return false;
}
bool display_picture_runs(void *user, int x, int y, const uint16_t *runs, size_t words, int w, int h)
{
    (void)user; (void)x; (void)y; (void)runs; (void)words; (void)w; (void)h;
    return false;
}
void display_scanout_snapshot(uint32_t out[12]) { memset(out, 0, 12 * sizeof(uint32_t)); }
void display_scanout_info(uint32_t out[8]) { memset(out, 0, 8 * sizeof(uint32_t)); }
