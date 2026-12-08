/*
 * DiagStages.h - where the Reticulum loop is, when it stops coming back.
 *
 * Added by the T-Watch Ultra port (core-log entry 47). A wedged board keeps
 * answering its shell task while the Reticulum task stops dead, and a hung
 * task writes no log line, so there is nothing to read after the fact. These
 * are plain counters in RAM: the shell prints them through `rns` while the
 * node task is frozen, which turns "it stopped" into "it stopped HERE".
 *
 * Read-only from the port; written by the library at a handful of landmarks.
 * Cheap enough to keep, and they cost no flash writes.
 */
#ifndef TWATCH_DIAG_STAGES_H
#define TWATCH_DIAG_STAGES_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* Reticulum::loop() landmarks: 1 jobs, 2 interfaces, 3 filesystem,
 * 4 Transport::loop, 5 done. */
extern volatile uint32_t g_rns_stage;

/* Transport::loop() receipts handling: 1 entering, 2 culling above the cap,
 * 3 sweeping timeouts, 4 removing culled, 5 done. */
extern volatile uint32_t g_rns_receipts_stage;

/* How many times the receipts culling loop has run its body. A wedged board
 * with a huge count is looping there; a bounded count is not. */
extern volatile uint32_t g_rns_cull_iterations;

/* _receipts.size() as the receipts block began, for the same reason. */
extern volatile uint32_t g_rns_receipts_size;

/* Channel::_timed_out landmarks: 1 entry, 2 before the delivered check,
 * 3 after delivering, 4 before resend, 5 resend failed, 6 resent,
 * 7 before timeout retune, 8 after, 9 done. */
extern volatile uint32_t g_ch_stage;
extern volatile uint32_t g_ch_delivered;
extern volatile uint32_t g_ch_resends;
extern volatile uint32_t g_ch_teardowns;

/* Packet::resend landmarks: 1 entry, 2 after pack(), 3 after outbound. */
extern volatile uint32_t g_pkt_stage;

/* Envelope lifetime. A created count that keeps outrunning destroyed means
 * envelopes are retained -- by the tx ring, or by a reference cycle through
 * the receipt callbacks that capture the Channel's shared Object. */
extern volatile unsigned g_env_created;
extern volatile unsigned g_env_destroyed;

/* Channel and Link object lifetimes. A created count outrunning destroyed
 * means the object graph is retained across sessions. */
extern volatile unsigned g_chanobj_created;
extern volatile unsigned g_chanobj_destroyed;
extern volatile unsigned g_linkdata_created;
extern volatile unsigned g_linkdata_destroyed;
extern volatile unsigned g_linkobj_created;
extern volatile unsigned g_linkobj_destroyed;

/* Transport::outbound landmarks: 1 entry, 2 past the jobs wait, 3 before
 * transmit, 4 after transmit, 5 before receipt creation, 6 done. */
extern volatile uint32_t g_out_stage;
extern volatile uint32_t g_out_jobs_wait;

#ifdef __cplusplus
}
#endif

#endif
