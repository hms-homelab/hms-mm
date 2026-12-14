/* How the AirSense 11's spools are pulled, the pure half.
 *
 * No radio, no RTOS and no cJSON, so the host test drives every case:
 *   - the PullSpoolFragments call that follows a StartSpool;
 *   - the pacing of a spool in windows of fragments;
 *   - the two scans of a reply a pull needs (its error code, its spoolId);
 *   - how a pull ended, for the log and the state.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AS11_REQ_METHOD_PULL   "PullSpoolFragments"

/* The page and fragment sizes asked for, as the reference client asks. */
#define AS11_REQ_MAX_SPOOL     65535
#define AS11_REQ_FRAG_SIZE     2808

/* The PullSpoolFragments call that follows a StartSpool answered spoolId:
 * at most max_notifications fragments in answer (0: the whole page). Returns
 * its length, 0 when it does not fit cap. */
size_t as11_req_compose_pull(int id, int spool_id, int max_notifications, char *out, size_t cap);

/* A spool is pulled in windows of this many fragments, each asked by its own
 * PullSpoolFragments once the window before it is in. Unpaced, a 6.25 Hz page
 * came back to back (19 fragments of ~800 B framed in 0.9 s) and lost a
 * notification in 3 of 3 bench pulls: the host's buffers (MSYS_1 12 x 256 B,
 * 24 ACL buffers, ~6 KB) overflow while the host task hands each fragment on.
 * 4 fragments (~3.2 KB) fit inside them with room. */
#define AS11_SPOOL_WINDOW 4

typedef struct {
    int n;            /* fragments per window, 0: unpaced */
    int window_end;   /* the seq that starts the next window */
} as11_pace_t;

void as11_pace_begin(as11_pace_t *p, int n);
/* Fragment next_seq - 1 arrived (next_seq fragments in all) and was or was
 * not terminal: true when the next PullSpoolFragments is due now. */
bool as11_pace_due(as11_pace_t *p, int next_seq, bool terminal);

/* A reply's top-level "error":{"code":n}: true and *code set when the reply
 * is an error, false for a result. A reply that is neither is an error with
 * code 0 (it did not answer the call). */
bool as11_req_reply_error(const char *reply, int32_t *code);

/* A StartSpool reply's result.spoolId, -1 when there is none. */
int as11_req_reply_spool_id(const char *reply);

/* How a pull ended. */
typedef enum {
    AS11_REQ_END_DONE            = 0,
    AS11_REQ_END_RPC_ERROR       = 1,
    AS11_REQ_END_SEQ_GAP         = 2,
    AS11_REQ_END_DISCONNECTED    = 3,
    AS11_REQ_END_NOT_ADVERTISING = 4,
    AS11_REQ_END_CONNECT_FAILED  = 5,
    AS11_REQ_END_UNDECODABLE     = 6,
    AS11_REQ_END_NO_REPLY        = 7,
    AS11_REQ_END_SPOOL_SILENT    = 8,
} as11_req_end_t;
