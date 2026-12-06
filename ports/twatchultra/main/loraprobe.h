/*
 * loraprobe.h - the LoRa radio's part probe (see loraprobe.c).
 *
 * One command, `loraprobe`, that raises the AXP2101's ALDO3, reads the rail
 * back, and then asks the chip on the shared SPI bus which family it belongs
 * to. It exists to settle two unknowns that core-reference.md BRD-007 records
 * as unknown, and it answers nothing until the rail comes up.
 */
#ifndef TWATCH_LORAPROBE_H
#define TWATCH_LORAPROBE_H

#include <stdbool.h>

/* Register the `loraprobe` shell command. */
bool loraprobe_register_command(void);

#endif
