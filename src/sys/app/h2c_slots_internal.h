/**
 * @file h2c_slots_internal.h
 * @brief Cleartext HTTP/2 (h2c) handoff slots shared by the app dispatcher
 * and the HTTP/2 server loop (not public API).
 *
 * Each h2c prior-knowledge connection is served on a thread of its own, and
 * at most a fixed number run at once. When a new connection finds every slot
 * taken, it is refused and an eviction is requested: an h2c connection that
 * is idle (no open stream, no progress for a while) claims the request, sends
 * GOAWAY and closes, so idle sockets cannot keep every other client out until
 * their idle timeout (#1584).
 */
#ifndef CWIST_H2C_SLOTS_INTERNAL_H
#define CWIST_H2C_SLOTS_INTERNAL_H

#include <stdbool.h>

/** Record that an h2c connection was refused because every slot was taken. */
void cwist_h2c_slots_note_refused(void);

/**
 * @brief Claim one pending eviction request.
 * Requests expire a short while after the refusal that made them, so an
 * old refusal does not close a connection that became idle much later.
 * @return true when the caller, an idle h2c connection, should close.
 */
bool cwist_h2c_slots_claim_eviction(void);

#endif
