#include "as11_pick.h"

#include <stdio.h>
#include <string.h>

/* An address is its six bytes: the type NimBLE reports is not compared, so a
 * machine seen once as public and once as random static is still itself. */
static bool addr_eq(const as11_addr_t *a, const as11_addr_t *b)
{
    return a && b && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

static bool named(const char *name)
{
    return name && name[0];
}

static void copy_name(char *dst, const char *src)
{
    dst[0] = '\0';
    if (!named(src)) return;
    strncpy(dst, src, AS11_PICK_NAME_MAX - 1);
    dst[AS11_PICK_NAME_MAX - 1] = '\0';
}

static as11_pick_seen_t *seen_find(as11_pick_t *p, const as11_addr_t *a)
{
    for (uint8_t i = 0; i < p->n_seen; i++)
        if (addr_eq(&p->seen[i].addr, a)) return &p->seen[i];
    return NULL;
}

static as11_pick_seen_t *seen_add(as11_pick_t *p, const as11_addr_t *a)
{
    as11_pick_seen_t *s;
    if (p->n_seen < AS11_PICK_MAX_SEEN) {
        s = &p->seen[p->n_seen++];
    } else {
        s = &p->seen[p->next_slot];
        p->next_slot = (uint8_t)((p->next_slot + 1) % AS11_PICK_MAX_SEEN);
    }
    memset(s, 0, sizeof(*s));
    s->addr = *a;
    return s;
}

static void seen_drop(as11_pick_t *p, const as11_addr_t *a)
{
    for (uint8_t i = 0; i < p->n_seen; i++) {
        if (!addr_eq(&p->seen[i].addr, a)) continue;
        memmove(&p->seen[i], &p->seen[i + 1], (size_t)(p->n_seen - i - 1) * sizeof(p->seen[0]));
        p->n_seen--;
        if (p->next_slot >= p->n_seen) p->next_slot = 0;
        return;
    }
}

void as11_pick_init(as11_pick_t *p)
{
    memset(p, 0, sizeof(*p));
}

void as11_pick_set_saved(as11_pick_t *p, const as11_addr_t *addr, const char *name)
{
    p->have_saved = addr != NULL;
    if (addr) p->saved = *addr;
    else memset(&p->saved, 0, sizeof(p->saved));
    copy_name(p->saved_name, addr ? name : NULL);
}

bool as11_pick_is_saved(const as11_pick_t *p, const as11_addr_t *addr, const char *name)
{
    if (!p->have_saved) return false;
    if (addr_eq(&p->saved, addr)) return true;
    return named(p->saved_name) && named(name) && strcmp(p->saved_name, name) == 0;
}

/* The machine the as11_forget command let go of, by the same positive match. */
static bool is_avoided(const as11_pick_t *p, const as11_addr_t *addr, const char *name)
{
    if (!p->have_avoid) return false;
    if (addr_eq(&p->avoid, addr)) return true;
    return named(p->avoid_name) && named(name) && strcmp(p->avoid_name, name) == 0;
}

as11_pick_verdict_t as11_pick_advert(as11_pick_t *p, const as11_addr_t *addr, const char *name,
                                     bool pairing_scan, bool *first_sight)
{
    if (first_sight) *first_sight = false;
    if (p->have_saved) {
        if (as11_pick_is_saved(p, addr, name)) return AS11_PICK_CONNECT;
        /* An unnamed advert may be the saved machine's first half (its name
         * comes in the scan response): not counted as another machine. */
        if (named(name) && !seen_find(p, addr)) {
            seen_add(p, addr);
            if (first_sight) *first_sight = true;
        }
        return pairing_scan ? AS11_PICK_FALLBACK : AS11_PICK_OTHER;
    }
    /* Forgotten by the as11_forget command: never taken back by a session,
     * and paired only when no other machine shows. */
    if (is_avoided(p, addr, name)) return pairing_scan ? AS11_PICK_FALLBACK : AS11_PICK_OTHER;
    if (!pairing_scan) {
        const as11_pick_seen_t *s = seen_find(p, addr);
        if (s && s->refused) return AS11_PICK_REFUSED;
    }
    return AS11_PICK_CONNECT;
}

as11_refusal_t as11_pick_refused(as11_pick_t *p, const as11_addr_t *addr, const char *name,
                                 int64_t now_ms)
{
    if (as11_pick_is_saved(p, addr, name)) {
        p->lost = true;
        p->lost_at_ms = now_ms;
        return AS11_REFUSAL_LOST;
    }
    as11_pick_seen_t *s = seen_find(p, addr);
    if (!s) s = seen_add(p, addr);
    s->refused = true;
    return AS11_REFUSAL_OTHER;
}

bool as11_pick_adopt(as11_pick_t *p, const as11_addr_t *addr, const char *name)
{
    if (!p->have_saved && is_avoided(p, addr, name)) return false;   /* never reached: it is not connected to */
    p->lost = false;
    seen_drop(p, addr);   /* it knows the keys: not an "other" */
    if (!p->have_saved) {
        as11_pick_set_saved(p, addr, name);
        return true;
    }
    if (!as11_pick_is_saved(p, addr, name)) return false;   /* cannot happen: only the saved one is connected to */
    if (!named(p->saved_name) && named(name)) {
        copy_name(p->saved_name, name);
        return true;
    }
    return false;
}

void as11_pick_paired(as11_pick_t *p, const as11_addr_t *addr, const char *name)
{
    as11_pick_set_saved(p, addr, name);
    p->lost = false;
    p->lost_at_ms = 0;
    for (uint8_t i = 0; i < p->n_seen; i++) p->seen[i].refused = false;
    seen_drop(p, addr);
    p->have_avoid = false;   /* a pairing is the person's word on which machine */
}

void as11_pick_forget(as11_pick_t *p)
{
    as11_pick_init(p);
}

bool as11_pick_forget_machine(as11_pick_t *p)
{
    const bool had = p->have_saved;
    if (had) {
        p->have_avoid = true;
        p->avoid = p->saved;
        copy_name(p->avoid_name, p->saved_name);
    }
    as11_pick_set_saved(p, NULL, NULL);
    p->lost = false;
    p->lost_at_ms = 0;
    for (uint8_t i = 0; i < p->n_seen; i++) p->seen[i].refused = false;
    return had;
}

bool as11_pick_lost_wait(const as11_pick_t *p, int64_t now_ms, int64_t *left_ms)
{
    if (left_ms) *left_ms = 0;
    if (!p->lost) return false;
    const int64_t left = p->lost_at_ms + AS11_PICK_LOST_COOLDOWN_MS - now_ms;
    if (left <= 0) return false;
    if (left_ms) *left_ms = left;
    return true;
}

uint8_t as11_pick_others(const as11_pick_t *p)
{
    return p->n_seen;
}

void as11_addr_str(const as11_addr_t *a, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", a->val[5], a->val[4], a->val[3], a->val[2],
             a->val[1], a->val[0]);
}
