/* audit_ring.c — fixed-capacity security event ring.
 * The ring detects accidental/recent events only; Ring0 code can zero it.
 */
#include "sec_core.h"

#define AUDIT_CAPACITY 64u

static sec_audit_event g_events[AUDIT_CAPACITY];
static uint32_t g_next;
static uint64_t g_sequence;
static uint64_t (*g_now_ms)(void);

void sec_audit_init(uint64_t (*now_ms)(void)) {
    g_now_ms = now_ms;
    g_next = 0;
    g_sequence = 0;
    sec_bzero(g_events, sizeof(g_events));
}

int sec_audit_push(const sec_audit_event *event) {
    if (!event || event->magic != SEC_AUDIT_MAGIC) return SEC_E01_ARG;
    sec_audit_event copy = *event;
    copy.magic = SEC_AUDIT_MAGIC;
    copy.sequence = ++g_sequence;
    copy.timestamp_ms = g_now_ms ? g_now_ms() : 0;
    if (copy.severity > 2) copy.severity = 2;
    g_events[g_next] = copy;
    g_next = (g_next + 1u) % AUDIT_CAPACITY;
    return SEC_OK;
}

uint32_t sec_audit_count(void) {
    return g_sequence < AUDIT_CAPACITY ? (uint32_t)g_sequence : AUDIT_CAPACITY;
}

uint64_t sec_audit_sequence(void) { return g_sequence; }

int sec_audit_recent(sec_audit_event *out, uint32_t max_events, uint32_t *count_out) {
    if (!out || !count_out || max_events == 0 || max_events > AUDIT_CAPACITY)
        return SEC_E01_ARG;
    uint32_t available = sec_audit_count();
    uint32_t n = available < max_events ? available : max_events;
    uint32_t start = (g_next + AUDIT_CAPACITY - n) % AUDIT_CAPACITY;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = g_events[(start + i) % AUDIT_CAPACITY];
        out[i].magic = SEC_AUDIT_MAGIC;
    }
    *count_out = n;
    return SEC_OK;
}
