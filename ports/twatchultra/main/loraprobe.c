/*
 * loraprobe.c - is there a LoRa radio on this board, and which one?
 *
 * WHY THIS EXISTS. `core-reference.md` BRD-007 records the LoRa radio's wiring
 * from LilyGo's pin table and records two things as UNKNOWN: whether the
 * AXP2101's ALDO3 -- the radio's rail -- powers it, and whether the module is
 * an SX1262 or an SX1280. Nothing in this port has ever written the ALDO3
 * enable bit, so from the firmware's side the radio has never been powered at
 * all, and an unpowered part answers exactly like a misconfigured one: silence.
 * The speaker on BLDO2 already taught this project that lesson, and ALDO4 the
 * same one again when the IMU turned out to be absent from the bus only because
 * its rail was down.
 *
 * So this command does the two things in the order that makes the answer
 * unambiguous: raise the rail and READ IT BACK from the PMU, then talk to the
 * chip and see whether it says anything. If the rail reads back at 3.3 V and
 * the part is still silent, the fault is downstream of power. If the rail
 * refuses, nothing about the radio has been tested.
 *
 * THE PART-ID REGISTERS. The SX126x and SX128x families have different command
 * sets, so the first question is which family answers.
 *
 *   SX126x  GetStatus      0xC0  -> one byte; bits 6:4 are the chip mode
 *           GetVersion     0x42  -> 16 bytes; byte 2 is 0x12 for SX1261/1262
 *   SX128x  GetStatus      0xC0  -> one byte, same shape
 *           GetFirmwareVer 0x59  -> 4 bytes
 *
 * Sending both opcodes is harmless to a part from either family: an unknown
 * opcode is discarded rather than acted on. The SX126x version byte is the
 * discriminator when one is present.
 *
 * THE BUS IS SHARED and this obeys the rules NFC and the SD card already
 * established (BRD-004, NFC-003): every other chip select is parked high, and
 * the radio's own CS is a PLAIN GPIO driven by hand rather than handed to the
 * SPI driver, because a pin given to the peripheral as `spics_io_num` is routed
 * through the GPIO matrix and `gpio_set_level()` stops reaching it.
 */
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "power.h"
#include "tdsh.h"
#include "tdsh_board.h"

__attribute__((unused)) static const char *TAG = "loraprobe";

/* AXP2101, from power.c's decode (PMU-005 / BRD-003). */
#define PMU_LDO_EN      0x90
#define PMU_ALDO3_VOLT  0x94
#define PMU_ALDO3_BIT   2
#define PMU_3300MV      28   /* (3300 - 500) / 100 */

/* The radio, from LilyGo's pin table via BRD-007. */
#define LORA_CS    36
#define LORA_RST   47
#define LORA_BUSY  48
#define LORA_INT   14

#define CS_SD      21
#define CS_NFC      4

static spi_device_handle_t s_dev;    /* the radio: SPI mode 0 */
static spi_device_handle_t s_ctrl;   /* the NFC reader, used as a control: mode 1 */

/* One command: CS low, write the opcode, clock `n` reply bytes, CS high.
 * Returns false when the SPI driver refuses the transaction, which is a bus
 * fault rather than a radio one and is worth telling apart. */
/*
 * One transaction on the shared bus. Buffers are copied into DMA-capable memory
 * rather than handed to the driver from the stack: the bus is initialised with
 * SPI_DMA_CH_AUTO by whoever got there first (the SD card), and a transaction
 * whose buffers are not DMA-capable is the kind of fault that reads back as
 * plausible-looking rubbish rather than as an error.
 */
static bool xfer_on(spi_device_handle_t dev, int cs, const uint8_t *tx, uint8_t *rx, int n)
{
    if (!dev || n <= 0)
        return false;

    uint8_t *tbuf = heap_caps_malloc((size_t)n, MALLOC_CAP_DMA);
    uint8_t *rbuf = rx ? heap_caps_malloc((size_t)n, MALLOC_CAP_DMA) : NULL;

    if (!tbuf || (rx && !rbuf))
    {
        heap_caps_free(tbuf);
        heap_caps_free(rbuf);
        printf("spi    no dma buffer for %d bytes\n", n);
        return false;
    }

    memcpy(tbuf, tx, (size_t)n);
    if (rbuf)
        memset(rbuf, 0, (size_t)n);

    spi_transaction_t t = {0};
    t.length = (size_t)n * 8;
    t.tx_buffer = tbuf;
    t.rx_buffer = rbuf;

    gpio_set_level((gpio_num_t)cs, 0);
    const esp_err_t err = spi_device_polling_transmit(dev, &t);
    gpio_set_level((gpio_num_t)cs, 1);

    if (err == ESP_OK && rx)
        memcpy(rx, rbuf, (size_t)n);
    else if (err != ESP_OK)
        printf("spi    transaction failed: %s\n", esp_err_to_name(err));

    heap_caps_free(tbuf);
    heap_caps_free(rbuf);
    return err == ESP_OK;
}

static bool xfer(const uint8_t *tx, uint8_t *rx, int n)
{
    return xfer_on(s_dev, LORA_CS, tx, rx, n);
}

/* Re-add the radio device at a different clock. The driver fixes the speed per
 * device, so a slower clock needs a new one; cheap, and it is the difference
 * between "the part cannot answer" and "it cannot answer at this speed". */
static int s_bus_host = -1;

static void radio_set_clock(int hz)
{
    if (s_dev)
        spi_bus_remove_device(s_dev);
    s_dev = NULL;

    spi_device_interface_config_t dev = {
        .clock_speed_hz = hz,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };

    if (spi_bus_add_device((spi_host_device_t)s_bus_host, &dev, &s_dev) != ESP_OK)
        s_dev = NULL;
}

/* The status byte, raw. Bits 6:4 are the chip mode. */
static uint8_t status_mode(void)
{
    const uint8_t tx[2] = {0xC0, 0x00};
    uint8_t rx[2] = {0, 0};

    if (!xfer(tx, rx, 2))
        return 0;
    return rx[1];
}

/* One GetStatus, reporting every byte the part sent back. rx[0] is driven
 * during the opcode itself, so it carries a status too -- and if the line is
 * not driven at all it instead shows whatever the clock couples into it. */
static void status_try(const char *tag)
{
    const uint8_t tx[2] = {0xC0, 0x00};
    uint8_t rx[2] = {0, 0};

    if (!xfer(tx, rx, 2))
        { printf("%s  spi refused\n", tag); return; }

    printf("%s  b0=0x%02X b1=0x%02X mode=%u\n", tag, rx[0], rx[1],
           (unsigned)((rx[1] >> 4) & 0x07));
}

/* The busy line, sampled a few times: a part that is held busy for ever is
 * either not powered or not the part this wiring expects. */
static int busy_now(void) { return gpio_get_level(LORA_BUSY); }

static bool pmu_rail_up(void)
{
    uint8_t v = 0, en = 0;

    if (!board_pmu_read(PMU_ALDO3_VOLT, &v) || !board_pmu_read(PMU_LDO_EN, &en))
    {
        printf("pmu    did not answer\n");
        return false;
    }

    printf("pmu    before: 0x90=0x%02X (aldo3 %s) 0x94=0x%02X (%u mV)\n",
           en, (en & (1u << PMU_ALDO3_BIT)) ? "on" : "OFF", v,
           (unsigned)500 + (unsigned)(v & 0x1F) * 100);

    if ((v & 0x1F) != PMU_3300MV &&
        !board_pmu_write(PMU_ALDO3_VOLT, (uint8_t)((v & 0xE0) | PMU_3300MV)))
    {
        printf("pmu    could not set ALDO3 voltage\n");
        return false;
    }
    if (!(en & (1u << PMU_ALDO3_BIT)) &&
        !board_pmu_write(PMU_LDO_EN, (uint8_t)(en | (1u << PMU_ALDO3_BIT))))
    {
        printf("pmu    could not enable ALDO3\n");
        return false;
    }

    /* Settle: a rail that was just switched needs its output capacitor filled
     * before anything on it is expected to answer. */
    vTaskDelay(pdMS_TO_TICKS(50));

    if (!board_pmu_read(PMU_ALDO3_VOLT, &v) || !board_pmu_read(PMU_LDO_EN, &en))
    {
        printf("pmu    read-back did not answer\n");
        return false;
    }
    printf("pmu    after:  0x90=0x%02X (aldo3 %s) 0x94=0x%02X (%u mV)\n",
           en, (en & (1u << PMU_ALDO3_BIT)) ? "on" : "OFF", v,
           (unsigned)500 + (unsigned)(v & 0x1F) * 100);

    return (en & (1u << PMU_ALDO3_BIT)) != 0 && (v & 0x1F) == PMU_3300MV;
}

static bool bus_up(void)
{
    const int host = tdsh_board_int("sd.spi_host", tdsh_board_int("eth.spi_host", 1));
    const int sclk = tdsh_board_int("sd.sclk", 35);
    const int mosi = tdsh_board_int("sd.mosi", 34);
    const int miso = tdsh_board_int("sd.miso", 33);

    if (host < 0 || sclk < 0 || mosi < 0 || miso < 0)
    {
        printf("bus    pins not configured (sd.sclk/mosi/miso)\n");
        return false;
    }

    printf("bus    host %d sclk %d mosi %d miso %d\n", host, sclk, mosi, miso);

    spi_bus_config_t cfg = {
        .mosi_io_num = mosi,
        .miso_io_num = miso,
        .sclk_io_num = sclk,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };

    /* ESP_ERR_INVALID_STATE means the SD card already brought it up, which is
     * the normal case with sd.automount = 1 and is not a fault. */
    const esp_err_t err = spi_bus_initialize((spi_host_device_t)host, &cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        printf("bus    did not start: %s\n", esp_err_to_name(err));
        return false;
    }

    /* Every other select high before anything is clocked: MISO is shared, so a
     * floating select leaves that device driving the line (BRD-004). */
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << CS_SD) | (1ULL << CS_NFC) | (1ULL << LORA_CS) |
                        (1ULL << LORA_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);
    gpio_set_level(CS_SD, 1);
    gpio_set_level(CS_NFC, 1);
    gpio_set_level(LORA_CS, 1);
    gpio_set_level(LORA_RST, 1);

    gpio_config_t in = {
        .pin_bit_mask = (1ULL << LORA_BUSY) | (1ULL << LORA_INT),
        .mode = GPIO_MODE_INPUT,
    };
    gpio_config(&in);

    spi_device_interface_config_t dev = {
        .clock_speed_hz = 2 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1,     /* driven by hand, see the header comment */
        .queue_size = 1,
    };

    const esp_err_t aerr = spi_bus_add_device((spi_host_device_t)host, &dev, &s_dev);
    if (aerr != ESP_OK)
    {
        printf("bus    could not add the radio device: %s\n", esp_err_to_name(aerr));
        s_dev = NULL;
        return false;
    }

    /* THE CONTROL DEVICE. The ST25R3916 on CS 4 is known to answer -- `nfc`
     * reports id 2a from it on this boot -- and it is on this same bus behind
     * this same hand-driven chip-select arrangement. Reading it through the
     * identical code path is what separates "the radio is not answering" from
     * "this probe's transfers are wrong", and without that control the two are
     * indistinguishable. Its SPI mode is 1, not the radio's 0. */
    spi_device_interface_config_t ctrl = {
        .clock_speed_hz = 5 * 1000 * 1000,
        .mode = 1,
        .spics_io_num = -1,
        .queue_size = 1,
    };

    if (spi_bus_add_device((spi_host_device_t)host, &ctrl, &s_ctrl) != ESP_OK)
        s_ctrl = NULL;

    s_bus_host = host;
    return true;
}

/* The control read: the ST25R3916's identity register, 0x3F, read as the NFC
 * driver reads it -- command byte with bit 6 set, one dummy byte, data in the
 * second. Expects 0x2A on this unit (NFC-001). */
static uint8_t nfc_identity(void)
{
    const uint8_t tx[2] = {(uint8_t)((0x3F & 0x3F) | 0x40), 0x00};
    uint8_t rx[2] = {0, 0};

    if (!xfer_on(s_ctrl, CS_NFC, tx, rx, 2))
        return 0;

    return rx[1];
}

/* SX126x NRESET is active low. The rail may have come up long before this ran,
 * so the part is given a clean start rather than assumed to be in one. */
static void radio_reset(void)
{
    gpio_set_level(LORA_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(LORA_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
}

/*
 * IS ANYTHING ON THE LINE AT ALL?
 *
 * A pin nothing drives reads whatever its pull says. So each line is configured
 * with a pull-up, read, then with a pull-down and read again: a line that
 * follows the pull has nothing connected to it, and one that holds its level
 * against the pull has a driver on the far side. This is the test the NFC
 * bring-up used on the same bus when its identity read came back as zero, and
 * it answers a question the SPI reads cannot.
 */
static void line_pull_test(const char *name, int pin)
{
    gpio_config_t up = {.pin_bit_mask = (1ULL << pin), .mode = GPIO_MODE_INPUT,
                        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE};
    gpio_config_t dn = {.pin_bit_mask = (1ULL << pin), .mode = GPIO_MODE_INPUT,
                        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_ENABLE};

    gpio_config(&up);
    vTaskDelay(pdMS_TO_TICKS(2));
    const int hi = gpio_get_level((gpio_num_t)pin);

    gpio_config(&dn);
    vTaskDelay(pdMS_TO_TICKS(2));
    const int lo = gpio_get_level((gpio_num_t)pin);

    printf("pull   %-8s %d: up->%d down->%d %s\n", name, pin, hi, lo,
           (hi != lo) ? "NOTHING DRIVES IT" : "held (a driver is present)");

    gpio_config_t fl = {.pin_bit_mask = (1ULL << pin), .mode = GPIO_MODE_INPUT};
    gpio_config(&fl);
}

/*
 * THE LIVENESS TEST THAT DOES NOT NEED MISO.
 *
 * An SX126x pulls BUSY high while it starts up after a reset and drops it when
 * it is ready -- microseconds to milliseconds later. Sampling the line fast
 * after releasing reset therefore catches a transition on a chip that is
 * alive, and catches nothing on a line nothing drives. It matters because
 * every SPI read on this bus returned the same byte repeated, which is what an
 * undriven MISO looks like, and a BUSY that never moves means the same thing.
 */
static void busy_watch(void)
{
    char line[64];
    int n = 0;

    for (int i = 0; i < 25 && n < (int)sizeof(line) - 2; i++)
    {
        line[n++] = (char)('0' + gpio_get_level(LORA_BUSY));
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    line[n] = 0;
    printf("busy   25 ms after reset: %s\n", line);
}

static int cmd_loraprobe(tdsh_session_t *session, int argc, char **argv)
{
    (void)session;
    (void)argc;
    (void)argv;

    /* The GPIO driver logs every pin it configures at INFO, and a 26-row
     * terminal loses the answer to this command behind it. */
    esp_log_level_set("gpio", ESP_LOG_WARN);
    esp_log_level_set("spi", ESP_LOG_WARN);

    printf("loraprobe: control, rail, reset, then the chip\n");

    /*
     * THE SWITCH BEFORE THE SUPPLY. P05 on the XL9555 gates the module and comes
     * up as an input on a cold boot (BRD-006), so the PMU rail being up says
     * nothing about whether the part is powered. This is the step whose absence
     * made the first run of this probe read 0xAA from an unpowered chip.
     */
    const bool sw = board_lora_power_on();

    board_dump_expander();
    printf("xpan   P05 (radio switch) %s\n", sw ? "raised" : "FAILED");

    const bool rail = pmu_rail_up();

    if (!sw)
    {
        printf("result NO SWITCH -- the radio is still unpowered\n");
        return 1;
    }
    if (!rail)
    {
        printf("result NO RAIL -- the radio has not been tested\n");
        return 1;
    }
    if (!bus_up())
    {
        printf("result NO BUS -- the radio has not been tested\n");
        return 1;
    }

    /* CONTROL FIRST: a known-good device on the same bus, through the same
     * code. If this does not read 0x2A then nothing below means anything. */
    {
        const uint8_t id = nfc_identity();

        printf("ctrl   nfc 0x3F -> 0x%02X %s\n", id,
               id == 0x2A ? "(bus and code sound)" : "(BUS OR CODE FAULT)");
    }

    radio_reset();
    printf("rst    pulsed low 5 ms\n");
    busy_watch();

    printf("busy   %d %d %d (line %d)\n", busy_now(), busy_now(), busy_now(), LORA_BUSY);

    line_pull_test("BUSY", LORA_BUSY);
    line_pull_test("MISO", tdsh_board_int("sd.miso", 33));
    line_pull_test("IRQ", LORA_INT);

    /*
     * THE SWEEP. Three things are unknown and each is independent: whether the
     * module's switch wants P05 high or low, whether the part can answer at
     * 2 MHz, and whether it answers at all. Driving the switch both ways and
     * the clock at two speeds covers six combinations in one run, and a part
     * that answers under ANY of them is alive.
     *
     * The expected answer is b1 with the top mode bits set -- 0x2x for
     * STBY_RC, per the SX1261/2 datasheet's status table. A repeated 0xAA is
     * not a status: it is what a high-impedance MISO returns when the clock
     * couples into it, which is the signature of a part that is not selected
     * or not powered.
     */
    for (int sw = 0; sw < 2; sw++)
    {
        board_lora_switch(sw != 0);         /* P05 is on the XL9555 */
        vTaskDelay(pdMS_TO_TICKS(30));

        for (int k = 0; k < 2; k++)
        {
            const int hz = k ? 2000000 : 100000;
            char tag[40];

            radio_set_clock(hz);
            snprintf(tag, sizeof(tag), "p05=%d clk=%dk", sw, hz / 1000);
            status_try(tag);
        }
    }
    board_lora_switch(true);

    /* Back to a sane clock for the reads below. */
    radio_set_clock(2000000);

    /*
     * THE LIVENESS TEST THAT DOES NOT BELIEVE MISO.
     *
     * The datasheet is explicit: every WRITE command makes the part assert BUSY
     * after at most 600 ns, and drop it when the internal state machine is done.
     * A read command does not (it is handled directly, BUSY stays low). So
     * issuing SetStandby -- 0x80, one parameter byte, STDBY_RC -- and sampling
     * BUSY with no delay at all catches either a pulse or nothing, and nothing
     * is a statement about the part rather than about the data lines.
     *
     * This is the test the SPI reads cannot make: 0xAA repeated is ambiguous,
     * whereas a BUSY edge is not.
     */
    {
        const uint8_t tx[2] = {0x80, 0x00};   /* SetStandby(STDBY_RC) */
        uint8_t rx[2] = {0, 0};
        char trace[64];
        int n = 0;

        printf("pre    busy %d\n", busy_now());
        xfer(tx, rx, 2);

        for (int i = 0; i < 40 && n < (int)sizeof(trace) - 1; i++)
            trace[n++] = (char)('0' + gpio_get_level(LORA_BUSY));
        trace[n] = 0;
        printf("busy   after SetStandby: %s\n", trace);
    }

    /*
     * THE ROUND TRIP, AND IT DOES NOT DEPEND ON UNDERSTANDING THE DATA LINES.
     *
     * The status byte carries the chip mode in bits 6:4 (datasheet Table
     * 13-76): 0x2 STBY_RC, 0x3 STBY_XOSC, 0x4 FS, 0x5 RX, 0x6 TX. So write it
     * into a different standby mode and read the mode back. If the mode
     * follows the command, then a write reached the part, the part executed it,
     * and a read returned its state -- the whole interface, proven without
     * interpreting a single version byte.
     */
    {
        const struct { const char *name; uint8_t param; unsigned expect; } seq[] = {
            {"STDBY_XOSC", 0x01, 3},
            {"STDBY_RC",   0x00, 2},
        };

        printf("mode   before: %u\n", (unsigned)((status_mode() >> 4) & 0x07));

        for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
        {
            const uint8_t tx[2] = {0x80, seq[i].param};
            uint8_t rx[2] = {0, 0};

            xfer(tx, rx, 2);
            /* The state machine needs a moment; BUSY is the signal, and this
             * test is short enough that waiting on it is not worth the code. */
            vTaskDelay(pdMS_TO_TICKS(10));

            const unsigned got = (unsigned)((status_mode() >> 4) & 0x07);
            printf("mode   set %-10s -> %u %s\n", seq[i].name, got,
                   got == seq[i].expect ? "(follows)" : "(DID NOT FOLLOW)");
        }
    }

    /*
     * THE TCXO, WHICH IS WHY XOSC WOULD NOT START.
     *
     * SetStandby(STDBY_XOSC) was refused above, and that is the expected
     * signature of a module whose 32 MHz reference is a TCXO that nothing is
     * powering. SetDIO3AsTCXOCtrl (0x97, datasheet 13.3.6) makes the chip drive
     * DIO3 as the TCXO's supply and gate the clock for a settling delay; only
     * then will STDBY_XOSC, FS, TX and RX start the oscillator at all.
     *
     * The voltage byte is not known for this module, so several are tried in
     * turn and the one that lets STDBY_XOSC take is reported -- a module that
     * wants 1.8 V and is given 3.3 V simply fails again, which would otherwise
     * be indistinguishable from having no TCXO.
     *
     * delay(23:0) counts 15.625 us steps; 640 is 10 ms, which is a common
     * settling time.
     */
    {
        const uint8_t volts[] = {0x07, 0x02, 0x06, 0x05};

        for (unsigned v = 0; v < sizeof(volts); v++)
        {
            const uint8_t tx[5] = {0x97, volts[v], 0x00, 0x02, 0x80};
            uint8_t rx[5] = {0, 0, 0, 0, 0};

            xfer(tx, rx, 5);

            /* ClearDeviceErrors (0x07) so a stale XOSC_START_ERR does not
             * colour the next read, then ask for the crystal mode. */
            {
                const uint8_t clr[2] = {0x07, 0x00};
                uint8_t crx[2] = {0, 0};
                xfer(clr, crx, 2);
            }
            {
                const uint8_t sb[2] = {0x80, 0x01};   /* STDBY_XOSC */
                uint8_t srx[2] = {0, 0};
                xfer(sb, srx, 2);
            }
            vTaskDelay(pdMS_TO_TICKS(15));

            const unsigned got = (unsigned)((status_mode() >> 4) & 0x07);
            printf("tcxo   0x%02X -> mode %u %s\n", volts[v], got,
                   got == 3 ? "(XOSC STARTED)" : "(no)");

            if (got == 3)
                break;
        }

        /* Leave it in standby. */
        {
            const uint8_t sb[2] = {0x80, 0x00};
            uint8_t srx[2] = {0, 0};
            xfer(sb, srx, 2);
        }
    }

    /* GetPacketType, 0x11: a documented two-byte answer whose value is known
     * in advance -- 0x00 LoRa, 0x01 GFSK. */
    {
        const uint8_t tx[3] = {0x11, 0x00, 0x00};
        uint8_t rx[3] = {0, 0, 0};

        if (xfer(tx, rx, 3))
        {
            printf("type   0x%02X %s\n", rx[2],
                   rx[2] == 0x00 ? "(LoRa)" : rx[2] == 0x01 ? "(GFSK)" : "(unexpected)");
        }
    }

    /* SX126x GetVersion: the datasheet for this part does not document this
     * command, but the SX126x reference manual does (opcode 0x42, 16 bytes),
     * and a live part answers it with a version block rather than a constant. */
    {
        uint8_t tx[17];
        uint8_t rx[17];

        memset(tx, 0, sizeof(tx));
        memset(rx, 0, sizeof(rx));
        tx[0] = 0x42;

        if (xfer(tx, rx, 17))
        {
            printf("ver(%d) ", (int)rx[0]);
            for (int i = 0; i < 17; i++)
                printf("%02X ", rx[i]);
            printf("\n");
        }
    }

    printf("result DONE -- read the version bytes above\n");

    return 0;
}

static const tdsh_command_t s_loraprobe_cmd = {
    "loraprobe",
    "loraprobe",
    "Raise the LoRa radio's rail and read its part id (BRD-007, RNS-004)",
    cmd_loraprobe,
    TDSH_CMD_ROOT_ONLY,
};

bool loraprobe_register_command(void)
{
    return tdsh_register_command(&s_loraprobe_cmd) == 0;
}
