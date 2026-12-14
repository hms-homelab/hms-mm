/**
 * @file as11_pick.h
 * @brief Which AirSense 11 the miner talks to (hms-cpap#108).
 *
 * A miner that connects to the first advert carrying 0xFD56 or a "ResMed "
 * name, and never keeps which machine it paired with, connects to a
 * neighbour's machine in range every 30 s all night, each time refused, and
 * never reaches the owner's own machine (hms-cpap#108).
 *
 * The rules, as hms-cpap 7.1.1 has them:
 *  - After a pairing, that machine is the saved one (NVS miner/as11_addr and
 *    as11_name). With keys and no saved machine, the first machine whose
 *    session opens with the keys becomes the saved one.
 *  - With a saved machine, only it is connected to. Another ResMed machine is
 *    logged once per boot and passed over.
 *  - With no saved machine, one that refuses the keys is passed over for the
 *    rest of the boot.
 *  - The saved machine itself refusing is a lost pairing: reported up, and
 *    the machine is not asked again for AS11_PICK_LOST_COOLDOWN_MS (or until a
 *    pairing).
 *  - A pairing scan prefers the saved machine and falls back to another one
 *    only when the saved one is not advertising (a replaced machine can still
 *    be paired); refusals from earlier sessions do not hide a machine from it.
 *
 *  - "Forget the saved machine" (the as11_forget command) clears it and
 *    ends any cool-down, so a replaced machine can be paired while the old one
 *    is still on in range: until the next pairing (or a reboot) the forgotten
 *    machine is held off. A normal scan passes it over, so kept keys cannot
 *    make it the saved one again, and a pairing scan takes it only when no
 *    other machine advertises.
 *
 * "The saved machine" is a positive match only: its address, or the advert
 * name it had when saved ("ResMed <serial tail>"), so an address that changes
 * does not lose it, and a neighbour (another serial) never matches.
 *
 * Pure C, no ESP-IDF: host-tested in test/host/test_as11_pick.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AS11_PICK_NAME_MAX   20   /* "ResMed 535441" and NUL, with room */
#define AS11_PICK_MAX_SEEN    8   /* other machines remembered per boot */
/* The saved machine said it no longer knows the pairing: asked again only
 * after this long (or at once after a new pairing). Never a 30 s loop. */
#define AS11_PICK_LOST_COOLDOWN_MS (6LL * 60 * 60 * 1000)

typedef struct {
    uint8_t type;      /* BLE address type as NimBLE gives it */
    uint8_t val[6];    /* little-endian, as NimBLE gives it */
} as11_addr_t;

typedef struct {
    as11_addr_t addr;
    bool        refused;   /* it refused the keys: passed over this boot */
} as11_pick_seen_t;

typedef struct {
    bool             have_saved;
    as11_addr_t      saved;
    char             saved_name[AS11_PICK_NAME_MAX];
    as11_pick_seen_t seen[AS11_PICK_MAX_SEEN];
    uint8_t          n_seen;
    uint8_t          next_slot;     /* round robin once seen[] is full */
    bool             lost;          /* the saved machine refused the keys */
    int64_t          lost_at_ms;
    /* The machine "forget" let go of: held off until a pairing (RAM only). */
    bool             have_avoid;
    as11_addr_t      avoid;
    char             avoid_name[AS11_PICK_NAME_MAX];
} as11_pick_t;

typedef enum {
    AS11_PICK_CONNECT  = 0,   /* this is the machine: connect */
    AS11_PICK_FALLBACK = 1,   /* pairing scan only: connect if the saved one never shows */
    AS11_PICK_OTHER    = 2,   /* another machine: passed over */
    AS11_PICK_REFUSED  = 3,   /* refused the keys earlier this boot: passed over */
} as11_pick_verdict_t;

typedef enum {
    AS11_REFUSAL_LOST  = 0,   /* the saved machine: the pairing is lost */
    AS11_REFUSAL_OTHER = 1,   /* not (positively) the saved machine: passed over this boot */
} as11_refusal_t;

void as11_pick_init(as11_pick_t *p);

/* The machine from NVS at boot (addr NULL: none saved). */
void as11_pick_set_saved(as11_pick_t *p, const as11_addr_t *addr, const char *name);

/* Positively the saved machine: its address, or its saved advert name. */
bool as11_pick_is_saved(const as11_pick_t *p, const as11_addr_t *addr, const char *name);

/* An advert for an AirSense / AirCurve 11. `first_sight` (may be NULL) is set
 * true the first time this boot a named OTHER machine is seen, for the
 * once-per-boot log line. */
as11_pick_verdict_t as11_pick_advert(as11_pick_t *p, const as11_addr_t *addr, const char *name,
                                     bool pairing_scan, bool *first_sight);

/* The machine connected to refused the keys (the session's VERIFY). */
as11_refusal_t as11_pick_refused(as11_pick_t *p, const as11_addr_t *addr, const char *name,
                                 int64_t now_ms);

/* A session opened with the keys on this machine. Clears a lost pairing.
 * True when the saved machine changed (none was saved, or its name was not
 * known yet) and the caller must persist it. */
bool as11_pick_adopt(as11_pick_t *p, const as11_addr_t *addr, const char *name);

/* A pairing succeeded with this machine: it is the saved one from now on,
 * refusals are forgotten (new keys) and a lost pairing is over. */
void as11_pick_paired(as11_pick_t *p, const as11_addr_t *addr, const char *name);

/* The pairing is gone (NVS cleared): nothing saved, nothing refused. */
void as11_pick_forget(as11_pick_t *p);

/* The as11_forget command: the saved machine is let go of and held off until
 * the next pairing; a lost pairing's cool-down ends; refusals are forgotten.
 * True when a machine was saved (and is now held off). */
bool as11_pick_forget_machine(as11_pick_t *p);

/* A lost pairing still cooling down: the radio is not used. *left_ms (may be
 * NULL) is the time until the machine is asked again. */
bool as11_pick_lost_wait(const as11_pick_t *p, int64_t now_ms, int64_t *left_ms);

/* Other machines seen this boot (refused or not). */
uint8_t as11_pick_others(const as11_pick_t *p);

/* "aa:bb:cc:dd:ee:ff", most significant byte first; cap >= 18. */
void as11_addr_str(const as11_addr_t *a, char *out, size_t cap);
