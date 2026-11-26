/*
 * Remote microphone frames on their way to the door.
 *
 * One producer (the control-socket thread, one 160-byte A-law frame per
 * message) and one consumer (the audio thread, once every 20 ms). Lock-free:
 * the audio thread is realtime and must never wait.
 *
 * The consumer owns the tail, so only it may discard old frames. When more
 * than SYNCN_TALK_KEEP frames are waiting it skips the oldest, which bounds
 * the delay to KEEP x 20 ms after a stall. The producer drops the newest frame
 * only when the ring is completely full.
 */
#ifndef SYNCN_TALKBUF_H
#define SYNCN_TALKBUF_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define SYNCN_TALK_FRAME 160   /* 20 ms of G.711 A-law at 8 kHz */
#define SYNCN_TALK_CAP   16    /* power of two */
#define SYNCN_TALK_KEEP  8     /* 160 ms */

typedef struct {
    uint8_t         frames[SYNCN_TALK_CAP][SYNCN_TALK_FRAME];
    _Atomic uint32_t head;      /* written by the producer */
    _Atomic uint32_t tail;      /* written by the consumer */
    atomic_bool     clear_req;  /* producer asks the consumer to forget */
    _Atomic uint64_t pushed, popped, silence, overflow, stale;
} syncn_talkbuf;

void syncn_talkbuf_init(syncn_talkbuf *b);

/* Producer. False (and counted) when the ring is full. */
bool syncn_talkbuf_push(syncn_talkbuf *b, const uint8_t frame[SYNCN_TALK_FRAME]);

/* Consumer. False (and counted as silence) when nothing is waiting. */
bool syncn_talkbuf_pop(syncn_talkbuf *b, uint8_t out[SYNCN_TALK_FRAME]);

/* Any thread: the consumer drops what is waiting at its next pop. */
void syncn_talkbuf_request_clear(syncn_talkbuf *b);

#endif
