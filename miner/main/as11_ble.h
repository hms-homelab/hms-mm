/**
 * @file as11_ble.h
 * @brief An AirSense 11 read over its own Bluetooth.
 *
 * The machine advertises as "ResMed <last 6 of its serial>" with service
 * 0xFD56 whenever it is awake (touched, or running therapy), takes one
 * connection, and speaks JSON-RPC in FIG frames (as11_fig.h) over one write
 * and one notify characteristic. Pairing is SRP-6a with the code on its
 * screen (as11_srp.h); it keeps ONE pairing, so ours replaces the myAir app's.
 *
 * Each job acquires the shared NimBLE stack (ble_stack.h) for its length and
 * releases it after, so a ring link held meanwhile is not touched. It runs in
 * the machine task (as11_task.c), which pauses the ring's search around a
 * scan: NimBLE runs one scan or connect at a time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What as11_ble_pull reads. */
#define AS11_PULL_SUMMARY        0   /* the Summary spool from `from` */
#define AS11_PULL_IDENTIFICATION 1   /* Get IdentificationProfiles: its result object, as sent */
#define AS11_PULL_SETTINGS       2   /* the SettingProfilesCollection spool from `from` */

typedef enum {
    AS11_OK = 0,
    AS11_ERR_DISABLED   = 1,   /* NVS miner/as11_on is 0 */
    AS11_ERR_NO_STACK   = 2,   /* NimBLE would not come up */
    AS11_ERR_NOT_FOUND  = 3,   /* no AirSense advertising within the scan (asleep, out of range) */
    AS11_ERR_CONNECT    = 4,   /* connect or GATT discovery failed */
    AS11_ERR_NOT_PAIRED = 5,   /* no credentials in NVS: pair first */
    AS11_ERR_VERIFY     = 6,   /* the machine refused the code or the credentials */
    AS11_ERR_PROTOCOL   = 7,   /* a reply timed out or did not parse */
    AS11_ERR_SPOOL      = 8,   /* a fragment went missing or the spool stalled */
    AS11_ERR_ABORTED    = 9,   /* the consumer stopped the stream */
    AS11_WAIT_CODE      = 10,  /* the key exchange is open: the machine shows the code NOW */
} as11_result_t;

const char *as11_result_str(as11_result_t r);

/* What pairing yields and every session needs. */
typedef struct {
    char    client_id[33];
    uint8_t key[32];       /* masterPairKey */
    bool    valid;
} as11_creds_t;

/* NVS "miner": as11_cid (string), as11_key (32-byte blob), as11_on (u8). */
bool as11_creds_load(as11_creds_t *c);
bool as11_creds_save(const as11_creds_t *c);
void as11_creds_clear(void);
bool as11_enabled_load(void);
void as11_enabled_save(bool on);

/* hms-cpap#108: the machine the pairing belongs to (as11_pick.h). NVS
 * "miner": as11_addr (7-byte blob: type, 6 address bytes), as11_name (its
 * advert name), as11_sn (its serial, after its first stream). Saved after a
 * pairing, or by the first session that opens with keys and none saved;
 * as11_creds_clear (and the miner's reset, which erases the namespace)
 * clears it with the keys. as11_machine_load gives its name and its address
 * as text; false when none is saved. */
bool as11_machine_load(char *name, size_t name_cap, char *addr, size_t addr_cap);
/* The as11_forget command (as11_req op "forget"): the saved machine's NVS
 * (as11_addr, as11_name, as11_sn) is erased, a lost pairing's cool-down ends,
 * and the machine is held off until the next pairing or a reboot, so kept keys
 * cannot make it the saved one again and a pairing takes another machine
 * first. `keys` also erases as11_cid / as11_key. The machine task only (it
 * changes what the scan filter reads). */
void as11_ble_forget_machine(bool keys);
/* The saved machine refused the keys: the pairing is lost (pair it again).
 * Until a session opens with it again, a pairing, or a reboot. */
bool as11_ble_pairing_lost(void);
/* A lost pairing cooling down: the ms until the machine is asked again, 0
 * when it may be asked now (or nothing is lost). The stream waits this out. */
int64_t as11_ble_lost_wait_ms(void);
/* Other ResMed machines seen (or refusing) this boot, passed over. */
uint8_t as11_ble_others_seen(void);

/**
 * Pairing is two steps, because the machine shows its code only AFTER the
 * key exchange starts (bench AirSense 11, 2026-10-17: the pairing screen
 * shows the serial until StartKeyExchange, then a 4-digit code; SomnoTrace
 * documents the same). The person cannot type a code that does not exist yet.
 *
 * as11_ble_pair_start: scans up to scan_ms, connects, sends StartKeyExchange
 * and KEEPS the connection and the stack up. Returns AS11_WAIT_CODE when the
 * machine answered, which is the moment its screen shows the code; any error
 * tears the stack down. The caller holds the radio until confirm or cancel
 * and must cancel within AS11_PAIR_HOLD_MS, after which the machine is not
 * expected to still be waiting.
 *
 * as11_ble_pair_confirm: with the code, finishes SRP-6a, verifies the
 * machine's proof and SAVES the credentials to NVS. Blocking; the stack is
 * down again on return, whatever happened.
 *
 * as11_ble_pair: both at once, for a machine whose screen shows the code
 * before the exchange starts (older firmware). The stack is down on return.
 */
#define AS11_PAIR_HOLD_MS 120000
as11_result_t as11_ble_pair_start(uint32_t scan_ms);
as11_result_t as11_ble_pair_confirm(const char *code, as11_creds_t *out);
void          as11_ble_pair_cancel(void);
bool          as11_ble_pair_pending(void);
as11_result_t as11_ble_pair(const char *code, uint32_t scan_ms, as11_creds_t *out);

/* Fired once the session is open and the spool was accepted, before the
 * first fragment: the consumer announces "data is coming". */
typedef void (*as11_open_cb_t)(void *ctx);
/* One decoded fragment, in order. Return false to abort the stream. Runs on
 * the NimBLE host task, like the ring's chunk callback. */
typedef bool (*as11_chunk_cb_t)(const uint8_t *data, size_t len, void *ctx);

/**
 * Pull one of the machine's records with the saved credentials (`kind` is
 * AS11_PULL_*): the Summary spool from `from` ("YYYY-MM-DD"), the settings
 * history spool from `from`, or the IdentificationProfiles Get (`from`
 * unused), whose result object is handed to chunk_cb as the machine sent it.
 * Blocking; the stack is down again on return.
 * out_len is the bytes handed to chunk_cb. AS11_ERR_VERIFY means the machine
 * no longer accepts the credentials (somebody paired another app): pair again.
 */
as11_result_t as11_ble_pull(uint8_t kind, const char *from, uint32_t scan_ms,
                            as11_open_cb_t open_cb, as11_chunk_cb_t chunk_cb,
                            void *ctx, size_t *out_len);

/**
 * The machine's live stream. With the saved credentials:
 * scans up to scan_ms, connects, opens the session, subscribes FGState and
 * starts the stream (PatientFlow and MaskPressure at 25 Hz, the PLD-class
 * channels, the ring's SpO2 and heart rate when the machine has one). Every
 * second of it is handed to `second_cb` as a CDS1 block (as11_stream.h), on
 * the NimBLE host task, so the callback must only copy and return.
 *
 * Blocks until the machine goes to Standby (the mask came off), the
 * connection drops, or `*stop` is set, then stops the stream and takes the
 * stack down. Returns AS11_OK for a stream that ended on Standby or on
 * `stop`, otherwise why it could not run or why it ended. `out_seconds` is
 * how many seconds were handed over.
 */
typedef void (*as11_second_cb_t)(const uint8_t *block, size_t len, void *ctx);
/* `tick` is called on the CALLING task about once a
 * second for as long as the machine is connected, with whether it is in
 * therapy; the ring is read there. It must return within a few seconds: the
 * machine's disconnect and `stop` are only looked at between ticks. */
typedef void (*as11_tick_cb_t)(bool therapy, void *ctx);
as11_result_t as11_ble_stream(uint32_t scan_ms, as11_second_cb_t second_cb, as11_tick_cb_t tick,
                              void *ctx, volatile bool *stop, uint32_t *out_seconds);

/* A short text of the last failure, for the status line ("" when none). */
const char *as11_ble_last_error(void);

/* The machine link's signal as last read while streaming, dBm; 0 = none yet. */
int8_t as11_ble_link_rssi(void);

/* The machine's serial, from its last session ("" before the first). */
const char *as11_ble_machine_serial(void);

/* The machine is streaming to us right now. It drops the moment the machine
 * leaves therapy (its FGState event), after the last second is queued: the
 * edge the machine task turns into the state that tells the mule the
 * stream ended. */
bool as11_ble_is_streaming(void);

/* The machine's own respiratory events, as it reports
 * them live (EventNotification dataId "TherapyEvents-RespiratoryEvents").
 * One event per take, as compact JSON text {"event":...,"reportTime":...,
 * "durationSeconds":...}, for the machine task to send up as an as11_event.
 * False when none is waiting. A full queue drops the newest and counts it. */
bool as11_ble_resp_event_take(char *out, size_t cap, size_t *len);
