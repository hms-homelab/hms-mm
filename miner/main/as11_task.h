/**
 * @file as11_task.h
 * @brief The miner's AirSense 11 task.
 *
 * In AirSense 11 mode (NVS miner/as11_on) this task owns the machine: it
 * holds the stream for as long as the machine is in therapy, and it pairs,
 * pulls a spool and forgets the machine when the mule asks. A stream blocks
 * for hours, so it cannot run in the scanner task, which keeps serving the
 * UART; the scanner hands each as11_req over here and this task answers it.
 *
 * What goes up the UART from here, one JSON line each:
 *   as11_second {d}                         one CDS1 one-second block, base64
 *   as11_event  {event}                     one machine-scored event, as sent
 *   as11_state  {enabled, paired, ...}      on a change, and when asked
 *   as11_resp   {req_id, op, ok, rc, result, error}
 *   as11_data   {req_id, seq, c, d, last}   a pull's bytes, in order
 *
 * The ring rides the stream: while the machine is in therapy and the ring is
 * connected, its reading goes into each second (channels 12 and 13).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Start the task. Only in AirSense 11 mode; a card miner never starts it. */
void as11_task_start(void);

/* The mule's as11_req, handed over from the scanner task. `op` is one of
 * state, pair_start, pair_confirm (code), pair_cancel, download (kind, from),
 * forget (keys). Never blocks; the answer goes up as an as11_resp (and, for
 * state, an as11_state). False when the task is not running or busy with
 * another request of the same kind. */
bool as11_task_request(int req_id, const char *op, const char *code,
                       int kind, const char *from, bool keys);

/* Send the as11_state now (also when the task is not running: enabled false). */
void as11_task_send_state(void);

/* The machine is in therapy and streaming to us right now. */
bool as11_task_streaming(void);
