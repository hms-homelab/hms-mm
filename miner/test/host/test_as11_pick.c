/*
 * hms-cpap#108 on the miner: host test for which AirSense 11 the
 * miner connects to.
 *
 *   cc -Wall -Wextra -I miner/main miner/test/host/test_as11_pick.c miner/main/as11_pick.c -o /tmp/t && /tmp/t
 *
 * Two machines in range, ours ("ResMed 535441") and a neighbour's ("ResMed
 * 112233"), as hms-cpap's two-machine fake has them. Each case is one night
 * situation from the issue: the neighbour must never be connected to once a
 * machine is saved, a neighbour refusing is passed over for the boot, and only
 * the saved machine refusing is a lost pairing, cooled down, never a 30 s loop.
 */

#include <stdio.h>
#include <string.h>

#include "as11_pick.h"

static int failures = 0;

#define CHECK(what, cond)                                   \
    do {                                                    \
        if (!(cond)) {                                      \
            printf("FAIL %s (line %d)\n", what, __LINE__);  \
            failures++;                                     \
        }                                                   \
    } while (0)

static const as11_addr_t OURS  = { 0, { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 } };
static const as11_addr_t NEIGH = { 0, { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16 } };
static const as11_addr_t THIRD = { 0, { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26 } };
#define OURS_NAME  "ResMed 535441"
#define NEIGH_NAME "ResMed 112233"

static void test_saved_machine_only(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    bool first = false;
    CHECK("the saved machine is connected to",
          as11_pick_advert(&p, &OURS, OURS_NAME, false, &first) == AS11_PICK_CONNECT && !first);
    CHECK("the neighbour is passed over, said once",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, &first) == AS11_PICK_OTHER && first);
    CHECK("the neighbour again: passed over, not said again",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, &first) == AS11_PICK_OTHER && !first);
    CHECK("an unnamed advert from elsewhere is passed over, not counted",
          as11_pick_advert(&p, &THIRD, "", false, &first) == AS11_PICK_OTHER && !first);
    CHECK("one other machine seen", as11_pick_others(&p) == 1);
}

static void test_saved_by_name_when_address_changes(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    CHECK("our name at a new address is still ours",
          as11_pick_advert(&p, &THIRD, OURS_NAME, false, NULL) == AS11_PICK_CONNECT);
    CHECK("is_saved by name", as11_pick_is_saved(&p, &THIRD, OURS_NAME));
    CHECK("not saved: another name at another address", !as11_pick_is_saved(&p, &NEIGH, NEIGH_NAME));
    CHECK("not saved: unnamed at another address", !as11_pick_is_saved(&p, &THIRD, ""));
}

static void test_legacy_unit_neighbour_refuses_first(void)
{
    /* Keys, no saved machine. The neighbour answers
     * first and refuses; then ours opens a session and is saved. */
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, NULL, NULL);
    CHECK("no saved machine: the neighbour is tried",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_CONNECT);
    CHECK("its refusal is not a lost pairing",
          as11_pick_refused(&p, &NEIGH, NEIGH_NAME, 1000) == AS11_REFUSAL_OTHER);
    CHECK("nothing lost", !as11_pick_lost_wait(&p, 1000, NULL) && !p.lost);
    CHECK("the neighbour is passed over for the boot",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_REFUSED);
    CHECK("ours is still tried", as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_CONNECT);
    CHECK("ours opens a session: saved, caller persists", as11_pick_adopt(&p, &OURS, OURS_NAME));
    CHECK("saved address", p.have_saved && memcmp(p.saved.val, OURS.val, 6) == 0);
    CHECK("saved name", strcmp(p.saved_name, OURS_NAME) == 0);
    CHECK("a second session changes nothing", !as11_pick_adopt(&p, &OURS, OURS_NAME));
    CHECK("from now on the neighbour is another machine",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_OTHER);
}

static void test_legacy_unit_first_session_saves(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    CHECK("unnamed first session saves the address", as11_pick_adopt(&p, &OURS, ""));
    CHECK("the name follows on a later session", as11_pick_adopt(&p, &OURS, OURS_NAME));
    CHECK("then nothing more", !as11_pick_adopt(&p, &OURS, OURS_NAME));
}

static void test_saved_machine_refuses_is_lost_and_cools_down(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    const int64_t t0 = 10LL * 1000;
    CHECK("the saved machine refusing is a lost pairing",
          as11_pick_refused(&p, &OURS, OURS_NAME, t0) == AS11_REFUSAL_LOST);
    int64_t left = 0;
    CHECK("cooling down 30 s later", as11_pick_lost_wait(&p, t0 + 30 * 1000, &left));
    CHECK("not asked again for hours", left > 5LL * 60 * 60 * 1000);
    CHECK("still cooling an hour later", as11_pick_lost_wait(&p, t0 + 60LL * 60 * 1000, NULL));
    CHECK("asked again after the cool-down",
          !as11_pick_lost_wait(&p, t0 + AS11_PICK_LOST_COOLDOWN_MS, NULL));
    CHECK("still reported lost until a session opens", p.lost);
    as11_pick_adopt(&p, &OURS, OURS_NAME);
    CHECK("a session clears it", !p.lost);
}

static void test_saved_by_name_refusal_is_lost(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    CHECK("our name, new address, refusing: lost",
          as11_pick_refused(&p, &THIRD, OURS_NAME, 0) == AS11_REFUSAL_LOST);
}

static void test_pairing_prefers_saved_falls_back(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    as11_pick_refused(&p, &OURS, OURS_NAME, 0);   /* lost: the person pairs again */
    CHECK("pairing scan: the saved machine is connected to",
          as11_pick_advert(&p, &OURS, OURS_NAME, true, NULL) == AS11_PICK_CONNECT);
    CHECK("pairing scan: another machine is only a fallback",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, true, NULL) == AS11_PICK_FALLBACK);
    /* The person replaced the machine: the new one paired. */
    as11_pick_paired(&p, &NEIGH, NEIGH_NAME);
    CHECK("the new machine is the saved one",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_CONNECT);
    CHECK("the old one is another machine now",
          as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_OTHER);
    CHECK("a pairing ends a lost pairing", !p.lost && !as11_pick_lost_wait(&p, 1, NULL));
}

static void test_pairing_scan_ignores_refusals(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_refused(&p, &OURS, OURS_NAME, 0);   /* no saved machine: an "other" refusal */
    CHECK("a normal scan passes it over",
          as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_REFUSED);
    CHECK("a pairing scan does not",
          as11_pick_advert(&p, &OURS, OURS_NAME, true, NULL) == AS11_PICK_CONNECT);
    as11_pick_paired(&p, &OURS, OURS_NAME);
    CHECK("paired: saved", p.have_saved && as11_pick_is_saved(&p, &OURS, OURS_NAME));
    CHECK("paired: no longer listed as another machine", as11_pick_others(&p) == 0);
}

static void test_forget(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL);
    as11_pick_refused(&p, &OURS, OURS_NAME, 0);
    as11_pick_forget(&p);
    CHECK("forget: nothing saved", !p.have_saved && !p.saved_name[0]);
    CHECK("forget: nothing lost", !p.lost);
    CHECK("forget: any machine may be tried",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_CONNECT);
}

/* The as11_forget command: the owner replaced the machine and the old one is
 * still on, in range. OURS is the old machine, NEIGH the
 * new one. */
static void test_forget_machine_old_one_still_on(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL);   /* the new one seen as "another" */
    as11_pick_refused(&p, &OURS, OURS_NAME, 5000);           /* even mid cool-down */
    CHECK("cooling down before the forget", as11_pick_lost_wait(&p, 6000, NULL));

    CHECK("forget: a machine was saved", as11_pick_forget_machine(&p));
    CHECK("forget: nothing saved", !p.have_saved && !p.saved_name[0]);
    CHECK("forget: the cool-down is over", !p.lost && !as11_pick_lost_wait(&p, 6000, NULL));

    /* Keys kept: the stream's scans must not take the old machine back. */
    CHECK("normal scan: the old machine is held off",
          as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_OTHER);
    CHECK("normal scan: held off by name at a new address too",
          as11_pick_advert(&p, &THIRD, OURS_NAME, false, NULL) == AS11_PICK_OTHER);
    CHECK("a session cannot make it the saved one again", !as11_pick_adopt(&p, &OURS, OURS_NAME) && !p.have_saved);

    /* The pairing scan: the new machine first, the old one only as a fallback. */
    CHECK("pairing scan: the new machine is connected to",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, true, NULL) == AS11_PICK_CONNECT);
    CHECK("pairing scan: the old machine only as a fallback",
          as11_pick_advert(&p, &OURS, OURS_NAME, true, NULL) == AS11_PICK_FALLBACK);

    as11_pick_paired(&p, &NEIGH, NEIGH_NAME);
    CHECK("paired: the new machine is saved", as11_pick_is_saved(&p, &NEIGH, NEIGH_NAME));
    CHECK("paired: the old one is just another machine now",
          as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_OTHER);
    CHECK("paired: nothing held off any more", !p.have_avoid);
}

static void test_forget_machine_then_pair_the_same_one(void)
{
    /* Forget, and the person pairs the same machine after all (it was the only
     * one advertising): the fallback takes it, and it is saved again. */
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    as11_pick_forget_machine(&p);
    CHECK("pairing scan with only the old machine: fallback",
          as11_pick_advert(&p, &OURS, OURS_NAME, true, NULL) == AS11_PICK_FALLBACK);
    as11_pick_paired(&p, &OURS, OURS_NAME);
    CHECK("it is saved again", as11_pick_is_saved(&p, &OURS, OURS_NAME) && !p.have_avoid);
    CHECK("and connected to", as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_CONNECT);
}

static void test_forget_machine_with_none_saved(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_refused(&p, &NEIGH, NEIGH_NAME, 0);
    CHECK("forget with none saved: nothing was saved", !as11_pick_forget_machine(&p));
    CHECK("nothing held off", !p.have_avoid);
    CHECK("refusals forgotten: the machine may be tried again",
          as11_pick_advert(&p, &NEIGH, NEIGH_NAME, false, NULL) == AS11_PICK_CONNECT);
}

static void test_many_neighbours(void)
{
    as11_pick_t p;
    as11_pick_init(&p);
    as11_pick_set_saved(&p, &OURS, OURS_NAME);
    for (int i = 0; i < 20; i++) {
        as11_addr_t a = { 0, { (uint8_t)(0x40 + i), 0, 0, 0, 0, 0x99 } };
        CHECK("every neighbour passed over",
              as11_pick_advert(&p, &a, "ResMed 000000", false, NULL) == AS11_PICK_OTHER);
    }
    CHECK("bounded list", as11_pick_others(&p) == AS11_PICK_MAX_SEEN);
    CHECK("ours still connected", as11_pick_advert(&p, &OURS, OURS_NAME, false, NULL) == AS11_PICK_CONNECT);
}

static void test_addr_str(void)
{
    char s[18];
    as11_addr_str(&OURS, s, sizeof(s));
    CHECK("address text, most significant byte first", strcmp(s, "06:05:04:03:02:01") == 0);
}

int main(void)
{
    test_saved_machine_only();
    test_saved_by_name_when_address_changes();
    test_legacy_unit_neighbour_refuses_first();
    test_legacy_unit_first_session_saves();
    test_saved_machine_refuses_is_lost_and_cools_down();
    test_saved_by_name_refusal_is_lost();
    test_pairing_prefers_saved_falls_back();
    test_pairing_scan_ignores_refusals();
    test_forget();
    test_forget_machine_old_one_still_on();
    test_forget_machine_then_pair_the_same_one();
    test_forget_machine_with_none_saved();
    test_many_neighbours();
    test_addr_str();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("as11_pick: all passed\n");
    return 0;
}
