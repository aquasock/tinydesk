/*
 * rnshd.h - an rnsh-compatible remote shell over Reticulum Channel.
 *
 * WHY A SECOND DESTINATION. The watch's node announces `tinydesk.watch`. rnsh
 * derives the destination it dials from the app name `rnsh` with no aspects, so
 * that is a different destination on the same identity. Rather than rename the
 * existing one -- which would strand the address already in peers' path tables
 * -- this adds a second destination beside it on the same key pair.
 *
 * PROTOCOL. rnsh's wire format is reproduced from the MIT Python reference and
 * from reading rnsh as a specification; no rnsh source is copied, because the
 * RNS rnsh module is under the Reticulum License and its field-of-use clauses
 * are not GPL compatible. See THIRD-PARTY.md.
 *
 * SCOPE. Command execution only, which is what `rnsh <dest> "command"` does.
 * There is no PTY and no interactive line editor: rnsh's argv list is joined
 * back into one line for TinyDesk Shell, which owns its own session state. That
 * is a real limitation and not a hidden one.
 */
#ifndef TWATCH_RNSHD_H
#define TWATCH_RNSHD_H

#ifdef __cplusplus

namespace RNS {
	class Identity;
}

/* Create the rnsh destination on the given identity and register the callbacks.
 * Call once, after the identity exists and the interface is up. */
void rnshd_init(const RNS::Identity& identity);

/* Announce the rnsh destination. Safe to call any time after init. */
void rnshd_announce(void);

/* Run any command that a peer asked for. Call from the node task each tick:
 * execution is deferred out of the receive callback so that sending Channel
 * data never happens inside Channel's own receive path. */
void rnshd_poll(void);

/*
 * Perform channel retries that timed out. Called from the node loop, not from
 * a Reticulum callback -- see the vendored Channel::service_retries() for why
 * the two cannot be the same place.
 */
void rnshd_service(void);

/* Links the rnsh destination is still holding. Should return to zero after a
 * session ends; a count that grows with connections is a leak. */
#include <stddef.h>
size_t rnshd_dest_links(void);

/* The rnsh destination hash as hex, or "" before init. */
const char* rnshd_hash_hex(void);

#endif /* __cplusplus */

#endif /* TWATCH_RNSHD_H */
