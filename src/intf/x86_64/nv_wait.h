#pragma once
#include <stdint.h>
#include <stdbool.h>

// How long to wait for a channel's jobs, by progress instead of total time: a queue of slow batches is
// not a dead card, so the limit starts again whenever the channel's semaphore moves. Times are in ns from
// a clock that runs with interrupts off (clock_monotonic_ns; the uptime counter stands still then).
typedef struct {
    uint64_t since;             // the last time the semaphore moved
    uint64_t limit;             // no progress for this long: given up
    uint32_t seen;              // the semaphore's value then
} nv_wait_t;

static inline void nv_wait_start(nv_wait_t* w, uint64_t now, uint32_t semaphore, uint32_t limit_ms) {
    w->since = now;
    w->limit = (uint64_t)limit_ms * 1000000ull;
    w->seen = semaphore;
}

// Has the job with this payload finished? (Payloads count up, jobs finish in order, the counter wraps.)
static inline bool nv_wait_reached(uint32_t semaphore, uint32_t payload) {
    return (int32_t)(semaphore - payload) >= 0;
}

// Still worth waiting?
static inline bool nv_wait_more(nv_wait_t* w, uint64_t now, uint32_t semaphore) {
    if (semaphore != w->seen) {
        w->seen = semaphore;
        w->since = now;
        return true;
    }
    return now < w->since || now - w->since < w->limit;
}
