#define _DEFAULT_SOURCE
#include "syncn/peers.h"
#include "syncn/util.h"
#include <cjson/cJSON.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>

#define MAX_PEERS 64
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static bool running, started;
static int fd = -1, count;
static syncn_peer_t self, table[MAX_PEERS];
static syncn_config_t config;
static void (*callback)(int, void *);
static void *callback_user;
static char master_ip[16];
static struct sockaddr_in broadcast;
static long mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }
static const char *role_name(int role) { return role == 1 ? "master" : role == 2 ? "follower" : "alone"; }
static bool before(const syncn_peer_t *a, const syncn_peer_t *b)
{
    return a->master_since < b->master_since ||
        (a->master_since == b->master_since && strcmp(a->serial, b->serial) < 0);
}
static const syncn_peer_t *winner(const syncn_peer_t *s, const syncn_peer_t *p, int n)
{
    const syncn_peer_t *w = (s->has_door || s->role == 1) ? s : NULL;
    for (int i = 0; i < n; i++) {
        if (!strcmp(p[i].serial, s->serial)) continue;
        if ((p[i].has_door || p[i].role == 1) && (!w || before(&p[i], w))) w = &p[i];
    }
    /* Once a master disappears, every discovered panel can take over. */
    if (!w && n) {
        w = s;
        for (int i = 0; i < n; i++) if (strcmp(p[i].serial, w->serial) < 0) w = &p[i];
    }
    return w;
}
int syncn_elect(const syncn_peer_t *s, const syncn_peer_t *p, int n)
{
    const syncn_peer_t *w = winner(s, p, n);
    if (!w) return 0;
    return w == s ? 1 : 2;
}
int syncn_peers_expire(syncn_peer_t *p, int n, long now)
{
    int out = 0;
    for (int i = 0; i < n; i++) if (now >= p[i].last_seen && now - p[i].last_seen < 10) p[out++] = p[i];
    return out;
}
static bool string_field(cJSON *o, const char *key, char *dst, size_t cap, bool empty)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsString(v) || (!empty && !v->valuestring[0]) || strlen(v->valuestring) >= cap) return false;
    strcpy(dst, v->valuestring);
    return true;
}
bool syncn_peers_decode(const void *data, size_t len, const char *home,
                        const char *own, long now, syncn_peer_t *out)
{
    if (!data || !out || !home || !own || !len || len > 512 || memchr(data, 0, len)) return false;
    char buf[513]; memcpy(buf, data, len); buf[len] = 0;
    cJSON *o = cJSON_ParseWithOpts(buf, NULL, true);
    if (!cJSON_IsObject(o)) { cJSON_Delete(o); return false; }
    bool ok = true;
    /* Reject duplicate keys instead of accepting a parser-dependent identity. */
    for (cJSON *a = o->child; a; a = a->next)
        for (cJSON *b = a->next; b; b = b->next)
            if (!strcmp(a->string, b->string)) ok = false;
    syncn_peer_t p = {0}; char h[SYNCN_STR_MAX], role[16], vip[16];
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "v");
    cJSON *door = cJSON_GetObjectItemCaseSensitive(o, "has_door");
    cJSON *since = cJSON_GetObjectItemCaseSensitive(o, "master_since");
    ok = ok && cJSON_IsNumber(v) && v->valuedouble == 1 && cJSON_IsBool(door) &&
        cJSON_IsNumber(since) && isfinite(since->valuedouble) && since->valuedouble >= 0 &&
        since->valuedouble < (double)LONG_MAX && floor(since->valuedouble) == since->valuedouble &&
        string_field(o, "serial", p.serial, sizeof p.serial, false) &&
        string_field(o, "ip", p.ip, sizeof p.ip, false) &&
        string_field(o, "role", role, sizeof role, false) &&
        string_field(o, "home", h, sizeof h, true) &&
        string_field(o, "door_vip", vip, sizeof vip, true);
    struct in_addr addr;
    if (ok) ok = !strcmp(h, home) && strcmp(p.serial, own) && inet_pton(AF_INET, p.ip, &addr) == 1 &&
        (!vip[0] || inet_pton(AF_INET, vip, &addr) == 1) &&
        (!strcmp(role, "master") || !strcmp(role, "follower") || !strcmp(role, "alone"));
    if (ok) {
        p.role = !strcmp(role, "master") ? 1 : !strcmp(role, "follower") ? 2 : 0;
        p.has_door = cJSON_IsTrue(door); p.master_since = (long)since->valuedouble;
        p.last_seen = now; *out = p;
    }
    cJSON_Delete(o); return ok;
}
size_t syncn_peers_encode(const syncn_peer_t *s, const char *home, const char *vip, char *out, size_t cap)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return 0;
    cJSON_AddNumberToObject(o, "v", 1); cJSON_AddStringToObject(o, "serial", s->serial);
    cJSON_AddStringToObject(o, "ip", s->ip); cJSON_AddStringToObject(o, "role", role_name(s->role));
    cJSON_AddBoolToObject(o, "has_door", s->has_door); cJSON_AddNumberToObject(o, "master_since", s->master_since);
    cJSON_AddStringToObject(o, "home", home); cJSON_AddStringToObject(o, "door_vip", vip);
    char *json = cJSON_PrintUnformatted(o); size_t n = json ? strlen(json) : 0;
    if (!n || n > 512 || n >= cap) n = 0;
    if (n) memcpy(out, json, n + 1);
    cJSON_free(json); cJSON_Delete(o); return n;
}
static void *worker(void *unused)
{
    (void)unused; long sent = -3;
    for (;;) {
        pthread_mutex_lock(&lock);
        if (!running) { pthread_mutex_unlock(&lock); break; }
        long now = mono(); int old = self.role;
        count = syncn_peers_expire(table, count, now);
        self.role = syncn_elect(&self, table, count);
        if (!strcmp(config.panels_role, "master")) self.role = 1;
        if (!strcmp(config.panels_role, "follower")) self.role = 2;
        if (self.role == 1 && old != 1) self.master_since = time(NULL);
        const syncn_peer_t *w = winner(&self, table, count);
        master_ip[0] = 0;
        if (self.role == 2 && w && w != &self) strcpy(master_ip, w->ip);
        syncn_peer_t snapshot[MAX_PEERS]; memcpy(snapshot, table, sizeof table);
        /* Public state uses epoch; expiry uses monotonic time. */
        long epoch = time(NULL);
        for (int i = 0; i < count; i++) snapshot[i].last_seen = epoch - (now - table[i].last_seen);
        syncn_peers_state_write("/userdata/syncn-panel/state/intercom/panels.json", &self, snapshot, count, config.panels_door_vip, epoch);
        if (now - sent >= 3 || old != self.role) {
            char msg[513]; size_t n = syncn_peers_encode(&self, config.panels_home, config.panels_door_vip, msg, sizeof msg);
            if (n) sendto(fd, msg, n, 0, (struct sockaddr *)&broadcast, sizeof broadcast);
            sent = now;
        }
        void (*cb)(int, void *) = callback; void *u = callback_user; int role = self.role;
        pthread_mutex_unlock(&lock);
        if (old != role && cb) cb(role, u);
        struct pollfd pollfd = { .fd = fd, .events = POLLIN };
        if (poll(&pollfd, 1, 250) <= 0) continue;
        char data[513]; struct sockaddr_in source; socklen_t sl = sizeof source;
        ssize_t n = recvfrom(fd, data, sizeof data, 0, (struct sockaddr *)&source, &sl);
        syncn_peer_t p;
        if (n <= 0 || !syncn_peers_decode(data, (size_t)n, config.panels_home, self.serial, mono(), &p)) continue;
        /* Do not allow a claimed address to redirect the door to another host. */
        struct in_addr claimed; inet_pton(AF_INET, p.ip, &claimed);
        if (claimed.s_addr != source.sin_addr.s_addr) continue;
        pthread_mutex_lock(&lock);
        int i; for (i = 0; i < count; i++) if (!strcmp(table[i].serial, p.serial)) break;
        /* A duplicate identity at a different address cannot hijack a live peer. */
        if (i < count && strcmp(table[i].ip, p.ip)) { pthread_mutex_unlock(&lock); continue; }
        if (i < MAX_PEERS) { table[i] = p; if (i == count) count++; }
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}
int syncn_peers_start(const syncn_config_t *cfg)
{
    if (!cfg) return -1;
    pthread_mutex_lock(&lock);
    if (started) { pthread_mutex_unlock(&lock); return -1; }
    if (!cfg->panels_enabled) { pthread_mutex_unlock(&lock); return 0; }
    if (cfg->panels_port < 1 || cfg->panels_port > 65535 ||
        (strcmp(cfg->panels_role, "auto") && strcmp(cfg->panels_role, "master") && strcmp(cfg->panels_role, "follower"))) goto fail;
    config = *cfg; memset(&self, 0, sizeof self); count = 0; master_ip[0] = 0;
    if (strlen(cfg->serial) >= sizeof self.serial) goto fail;
    strcpy(self.serial, cfg->serial);
    if (!self.serial[0] && !syncn_local_mac_hex(self.serial, sizeof self.serial)) goto fail;
    self.has_door = cfg->door_address[0] != 0; self.master_since = time(NULL);
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces)) goto fail;
    broadcast = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(cfg->panels_port) };
    broadcast.sin_addr.s_addr = INADDR_BROADCAST;
    for (struct ifaddrs *a = interfaces; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_UP)) continue;
        if (cfg->panels_iface[0] ? strcmp(a->ifa_name, cfg->panels_iface) != 0 : (a->ifa_flags & IFF_LOOPBACK) != 0) continue;
        inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, self.ip, sizeof self.ip);
        if ((a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr)
            broadcast.sin_addr = ((struct sockaddr_in *)a->ifa_broadaddr)->sin_addr;
        break;
    }
    freeifaddrs(interfaces);
    if (!self.ip[0]) goto fail;
    fd = socket(AF_INET, SOCK_DGRAM, 0); if (fd < 0) goto fail;
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) ||
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes)) goto fail;
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons(cfg->panels_port), .sin_addr = { .s_addr = INADDR_ANY } };
    if (bind(fd, (struct sockaddr *)&local, sizeof local)) goto fail;
    running = true;
    if (pthread_create(&thread, NULL, worker, NULL)) { running = false; goto fail; }
    started = true; pthread_mutex_unlock(&lock); return 0;
fail:
    if (fd >= 0) close(fd);
    fd = -1; pthread_mutex_unlock(&lock); return -1;
}
void syncn_peers_stop(void)
{
    pthread_mutex_lock(&lock); bool join = started; running = false; pthread_mutex_unlock(&lock);
    if (!join) return;
    pthread_join(thread, NULL);
    pthread_mutex_lock(&lock); close(fd); fd = -1; started = false; count = 0; self.role = 0; master_ip[0] = 0; pthread_mutex_unlock(&lock);
}
int syncn_peers_role(void) { pthread_mutex_lock(&lock); int r = self.role; pthread_mutex_unlock(&lock); return r; }
int syncn_peers_followers(syncn_peer_t *out, int max)
{
    int n = 0; pthread_mutex_lock(&lock);
    if (out && self.role == 1) for (int i = 0; i < count && n < max; i++)
        if (table[i].role == 2 && mono() - table[i].last_seen < 10) out[n++] = table[i];
    pthread_mutex_unlock(&lock); return n;
}
const char *syncn_peers_master_ip(void)
{
    static _Thread_local char copy[16]; pthread_mutex_lock(&lock); strcpy(copy, master_ip); pthread_mutex_unlock(&lock);
    return copy[0] ? copy : NULL;
}
void syncn_peers_set_role_callback(void (*cb)(int, void *), void *u)
{ pthread_mutex_lock(&lock); callback = cb; callback_user = u; pthread_mutex_unlock(&lock); }
