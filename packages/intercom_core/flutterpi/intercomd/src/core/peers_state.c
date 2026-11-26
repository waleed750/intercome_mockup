#define _POSIX_C_SOURCE 200809L
#include "syncn/peers.h"
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static const char *role(int r) { return r == 1 ? "master" : r == 2 ? "follower" : "alone"; }
static cJSON *identity(const syncn_peer_t *p)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "serial", p->serial);
    cJSON_AddStringToObject(o, "ip", p->ip);
    return o;
}
int syncn_peers_state_write(const char *path, const syncn_peer_t *s,
                            const syncn_peer_t *peers, int n, const char *vip, long updated)
{
    cJSON *o = cJSON_CreateObject(), *list = cJSON_CreateArray();
    if (!o || !list) { cJSON_Delete(o); cJSON_Delete(list); return -1; }
    cJSON_AddStringToObject(o, "role", role(s->role));
    const syncn_peer_t *master = s;
    if (s->role == 2) {
        master = NULL;
        for (int i = 0; i < n; i++) if (peers[i].role == 1 && (!master ||
            peers[i].master_since < master->master_since ||
            (peers[i].master_since == master->master_since && strcmp(peers[i].serial, master->serial) < 0))) master = &peers[i];
    }
    cJSON_AddItemToObject(o, "master", master ? identity(master) : cJSON_CreateNull());
    cJSON_AddStringToObject(o, "vip", vip);
    cJSON_AddItemToObject(o, "peers", list);
    for (int i = 0; i < n; i++) {
        cJSON *p = identity(&peers[i]);
        cJSON_AddStringToObject(p, "role", role(peers[i].role));
        cJSON_AddNumberToObject(p, "last_seen", peers[i].last_seen);
        cJSON_AddItemToArray(list, p);
    }
    /* Compare structured content, excluding the write timestamp. */
    FILE *f = fopen(path, "rb");
    if (f) {
        char old[32768]; size_t len = fread(old, 1, sizeof old - 1, f); old[len] = 0; fclose(f);
        cJSON *previous = cJSON_Parse(old);
        if (previous) cJSON_DeleteItemFromObjectCaseSensitive(previous, "updated");
        bool same = previous && cJSON_Compare(previous, o, true); cJSON_Delete(previous);
        if (same) { cJSON_Delete(o); return 0; }
    }
    cJSON_AddNumberToObject(o, "updated", updated);
    char *json = cJSON_PrintUnformatted(o); cJSON_Delete(o);
    if (!json) return -1;
    char *temp = malloc(strlen(path) + 12);
    if (!temp) { cJSON_free(json); return -1; }
    sprintf(temp, "%s.XXXXXX", path);
    int fd = mkstemp(temp), result = -1;
    if (fd >= 0) {
        f = fdopen(fd, "w");
        if (f) {
            bool ok = fputs(json, f) >= 0 && fflush(f) == 0 && fsync(fd) == 0;
            if (fclose(f)) ok = false;
            if (ok && rename(temp, path) == 0) result = 1;
        } else close(fd);
        unlink(temp);
    }
    free(temp); cJSON_free(json); return result;
}
