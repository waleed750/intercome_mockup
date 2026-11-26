#include "syncn/talkbuf.h"

#include <string.h>

void syncn_talkbuf_init(syncn_talkbuf *b)
{
    memset(b, 0, sizeof *b);
}

bool syncn_talkbuf_push(syncn_talkbuf *b, const uint8_t frame[SYNCN_TALK_FRAME])
{
    const uint32_t h = atomic_load_explicit(&b->head, memory_order_relaxed);
    const uint32_t t = atomic_load_explicit(&b->tail, memory_order_acquire);
    if (h - t >= SYNCN_TALK_CAP) {
        atomic_fetch_add_explicit(&b->overflow, 1, memory_order_relaxed);
        return false;
    }
    memcpy(b->frames[h % SYNCN_TALK_CAP], frame, SYNCN_TALK_FRAME);
    atomic_store_explicit(&b->head, h + 1, memory_order_release);
    atomic_fetch_add_explicit(&b->pushed, 1, memory_order_relaxed);
    return true;
}

bool syncn_talkbuf_pop(syncn_talkbuf *b, uint8_t out[SYNCN_TALK_FRAME])
{
    if (atomic_exchange_explicit(&b->clear_req, false, memory_order_acq_rel))
        atomic_store_explicit(&b->tail, atomic_load_explicit(&b->head, memory_order_acquire),
                              memory_order_release);

    uint32_t t = atomic_load_explicit(&b->tail, memory_order_relaxed);
    const uint32_t h = atomic_load_explicit(&b->head, memory_order_acquire);
    uint32_t n = h - t;
    if (n == 0) {
        atomic_fetch_add_explicit(&b->silence, 1, memory_order_relaxed);
        return false;
    }
    if (n > SYNCN_TALK_KEEP) {
        atomic_fetch_add_explicit(&b->stale, n - SYNCN_TALK_KEEP, memory_order_relaxed);
        t = h - SYNCN_TALK_KEEP;
    }
    memcpy(out, b->frames[t % SYNCN_TALK_CAP], SYNCN_TALK_FRAME);
    atomic_store_explicit(&b->tail, t + 1, memory_order_release);
    atomic_fetch_add_explicit(&b->popped, 1, memory_order_relaxed);
    return true;
}

void syncn_talkbuf_request_clear(syncn_talkbuf *b)
{
    atomic_store_explicit(&b->clear_req, true, memory_order_release);
}
