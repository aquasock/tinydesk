/*
 * music_duration.h - how long a track is, read from the track's own header.
 *
 * THIS EXISTS BECAUSE THE PROGRESS BAR NEEDED A TOTAL AND THE DECODER WOULD NOT
 * GIVE ONE. The module's state block carries the rate, channel count, bit depth
 * and bytes consumed, and nothing about the length of the stream; adding a field
 * would be an ABI change that reaches the blob, the module and the tests. But the
 * PLAYER has the file, and every one of the four formats this port plays states
 * its own length somewhere in its first bytes or its last page -- so the total
 * can be read here, on the app side, with no change to the module at all.
 *
 * Pure C over a FILE and a caller-provided buffer, with no ESP-IDF in it, for the
 * reason wav.h gives: a header parser is where wrong-looking-right bugs live, and
 * pure functions over bytes can be swept on a host.
 */
#ifndef TWATCH_MUSIC_DURATION_H
#define TWATCH_MUSIC_DURATION_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * The whole number of seconds the file plays for, or 0 when it does not say.
 *
 * `scratch` is working space, not a returned buffer: the caller already owns a
 * read buffer (the player passes the one it reads the file through), so this
 * allocates nothing. `scratch_len` should be at least a few kilobytes -- 16 KB
 * is what the player gives it and is more than enough for any of the headers.
 *
 * THE FILE POSITION IS NOT PRESERVED. The probe seeks and reads freely and leaves
 * the stream somewhere arbitrary; a caller that wants to read the file afterwards
 * must rewind it. That is deliberate rather than sloppy: preserving the position
 * would mean the probe had to be called at a point where the position mattered,
 * and the one caller calls it before reading a byte.
 *
 * ZERO IS "UNKNOWN", NOT "EMPTY". A FLAC stream is allowed to declare zero total
 * samples, a truncated MP3 declares nothing usable, and an Ogg file whose last
 * page cannot be read gives no granule. All three are the same answer to the
 * caller -- draw no bar rather than draw a wrong one.
 */
uint32_t music_duration_seconds(FILE *f, uint8_t *scratch, size_t scratch_len);

#endif
