#ifndef SYNCN_PEERS_H
#define SYNCN_PEERS_H
#include "syncn/config.h"
#include <stddef.h>

typedef struct { char serial[32]; char ip[16]; int role; bool has_door; long master_since; long last_seen; } syncn_peer_t;
int  syncn_peers_start(const syncn_config_t *cfg);
void syncn_peers_stop(void);
int  syncn_peers_role(void);
int  syncn_peers_followers(syncn_peer_t *out, int max);
const char *syncn_peers_master_ip(void);
void syncn_peers_set_role_callback(void (*cb)(int new_role, void *u), void *u);

/* Pure helpers: election returns self's role; expired entries are excluded by
 * the caller using its injected monotonic clock. Duplicate serials are ignored. */
int syncn_elect(const syncn_peer_t *self, const syncn_peer_t *peers, int n);
int syncn_peers_expire(syncn_peer_t *peers, int n, long now);
bool syncn_peers_decode(const void *data, size_t len, const char *home,
                        const char *own_serial, long now, syncn_peer_t *out);
size_t syncn_peers_encode(const syncn_peer_t *self, const char *home,
                          const char *vip, char *out, size_t cap);
int syncn_peers_state_write(const char *path, const syncn_peer_t *self,
                            const syncn_peer_t *peers, int n, const char *vip,
                            long updated);
#endif
