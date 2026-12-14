/**
 * @file hms_link.h
 * @brief The AirSense 11 stream to your own hms-cpap.
 *
 * In AirSense 11 mode the miner streams the machine's night over the UART,
 * one second at a time. This module takes those seconds, merges them into
 * blocks of up to 10 s (as11_block.h) and sends them to the hms-cpap set by
 * two NVS settings, hms_url (an IP address or hostname) and hms_port (8894
 * when never set), over the protocol hms-cpap publishes in its
 * docs/MULE_LOCAL_STREAM.md:
 *
 *   ws://<hms_url>:<hms_port>/mule/v1/device, header X-Device-Serial
 *   up:   hello, state, result (text); binary kind 1 (a stream block) and
 *         kind 6 (an as11_download's bytes)
 *   down: ack, block_ack, error, cmd
 *
 * A block stays in RAM until hms-cpap acks it, and every block not acked is
 * sent again on the next connection; when the hold is full the oldest goes.
 * hms-mm streams only to hms-cpap: with hms_url empty nothing is sent.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Install the UART route for the miner's as11_* frames and start the task.
 * Call once, after the UART and WiFi are up. */
void hms_link_start(void);

/* The target changed (from /api/config): reconnect to it. */
void hms_link_target_changed(void);

/* For /api/status. */
typedef struct {
    bool     as11_mode;      /* the miner says it is in AirSense 11 mode */
    bool     streaming;      /* the machine streams now */
    bool     connected;      /* hms-cpap acked our hello on this connection */
    uint32_t blocks_sent;
    uint32_t blocks_acked;
    uint32_t blocks_held;
    uint32_t seconds_dropped;
} hms_link_status_t;
void hms_link_status(hms_link_status_t *out);
