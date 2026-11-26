#ifndef SYNCN_FANOUT_H
#define SYNCN_FANOUT_H
#include "syncn/frame.h"
#include "syncn/peers.h"
#include <stdbool.h>
#include <sys/types.h>
#define SYNCN_FANOUT_MAX 16
/* connect starts a nonblocking connection; send/recv use errno=EAGAIN while
 * pending. All operations, including the clock, are injectable. */
typedef struct {
    int (*connect)(void *, const char *, int);
    ssize_t (*send)(void *, int, const void *, size_t);
    ssize_t (*recv)(void *, int, void *, size_t);
    void (*close)(void *, int);
    uint64_t (*now)(void *);
} syncn_fanout_ops_t;
typedef struct syncn_fanout syncn_fanout;
typedef bool (*syncn_fanout_door_fn)(void *, syncn_channel, const void *, size_t);
syncn_fanout *syncn_fanout_create(const syncn_fanout_ops_t *, void *, syncn_fanout_door_fn, void *);
void syncn_fanout_destroy(syncn_fanout *);
void syncn_fanout_begin(syncn_fanout *, const syncn_peer_t *, int, int);
void syncn_fanout_frame(syncn_fanout *, syncn_channel, const void *, size_t);
void syncn_fanout_tick(syncn_fanout *);
void syncn_fanout_end(syncn_fanout *);
bool syncn_fanout_local_answer(syncn_fanout *);
int syncn_fanout_winner(const syncn_fanout *); /* -1 ringing, 0 local, 1+ follower */
bool syncn_fanout_active(const syncn_fanout *);
/* Adopt a known follower for exclusive preview; false means busy. */
bool syncn_fanout_preview(syncn_fanout *, int);
const syncn_fanout_ops_t *syncn_fanout_net_ops(void);
#endif
