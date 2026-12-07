/*
 * reti.h - a Reticulum node on the watch, over WiFi.
 *
 * The minimal node: an identity, transport, and a UDP interface so the watch
 * appears on a real Reticulum network. No LXMF, no messaging, no radio -- those
 * are separate cycles. See reti.cpp for why each piece is shaped the way it is.
 *
 * WHY A NODE HERE AT ALL. Wireless LoRa needs a radio driver that does not
 * exist yet (BRD-007 has the part alive and its TCXO requirement measured), and
 * the Reticulum stack is what both paths share. Getting the stack onto the
 * network over WiFi proves the identity, the filesystem, the transport and the
 * interface with none of the radio's unknowns in the way.
 *
 * C API: the shell command and the desktop are C.
 */
#ifndef TWATCH_RETI_H
#define TWATCH_RETI_H

#include <stdbool.h>
#include <stddef.h>

/* The implementation is C++ (it has to be: microReticulum is), and its callers
 * are C -- link_twatch.c and the shell bridge. Without this the definitions are
 * mangled and the C side's references are not. */
#ifdef __cplusplus
extern "C" {
#endif

/* Start the node. Idempotent; returns false only if a task could not be
 * created. The work happens in its own task because Reticulum has to be driven
 * by a loop() call and must not be starved by a window drag. */
bool reti_start(void);

/* Append the internal-pool figures to /fs/rns.log, for a caller in the boot path
 * that has no business knowing how that log works. */
void reti_note_boot_pool(const char *where);

/* True once the node is started and its interface is up. */
bool reti_up(void);

/* One short line of state, for a status row: "off", "waiting for network",
 * "starting", "online" or "failed: <why>". */
const char *reti_state(void);

/* The node's DESTINATION hash as hex, or "" before it exists. This is the string
 * a peer's path table holds and the one to look for in `rnpath -t`; it is
 * derived from the identity hash plus the app name and aspects, so the two are
 * different values and only this one is an address. */
const char *reti_hash_hex(void);

/* The identity hash, for comparing two nodes' key pairs. Not an address. */
const char *reti_identity_hex(void);

/* Ask for an announce on the next loop pass. False when not up. */
bool reti_announce(void);

/* Stop the node: interface down, Reticulum stopped, task exits. */
void reti_stop(void);

/* Distinct peers heard since boot, and announces accepted. Zero peers on a live
 * network is the difference between "nothing is talking" and "we are not
 * listening", so both are reported. Counted in the announce handler, so a non-zero
 * figure means an announce VALIDATED rather than merely arrived. */
int reti_peer_count(void);
unsigned reti_announces_accepted(void);

/* Free bytes left on the node task's stack, from the high-water mark. The
 * stack was sized by arithmetic; this is what makes the number evidence. */
unsigned reti_stack_free(void);

/* Register the `rns` shell command (status, announce, up, down). */
bool reti_register_command(void);

#ifdef __cplusplus
}
#endif

#endif
