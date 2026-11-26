#include "test.h"
#include "syncn/peers.h"
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

static syncn_peer_t panel(const char *serial, int role, long since)
{
    syncn_peer_t p = { .role = role, .has_door = true, .master_since = since, .last_seen = 100 };
    snprintf(p.serial, sizeof p.serial, "%s", serial);
    strcpy(p.ip, "127.0.0.2"); return p;
}
void suite_peers(void)
{
    SUITE("peers config, election, expiry, hostile hello and state");
    syncn_peer_t a = panel("100", 1, 20), b = panel("200", 1, 20);
    CHECK_EQ_INT(syncn_elect(&a, &b, 1), 1);
    CHECK_EQ_INT(syncn_elect(&b, &a, 1), 2);
    b.master_since = 10;
    CHECK_EQ_INT(syncn_elect(&a, &b, 1), 2);
    CHECK_EQ_INT(syncn_elect(&b, &a, 1), 1);
    /* Split brain converges to the same winner from both views. */
    a.role = 2;
    CHECK_EQ_INT(syncn_elect(&a, &b, 1), 2);
    CHECK_EQ_INT(syncn_elect(&b, &a, 1), 1);
    syncn_peer_t duplicate = a; duplicate.master_since = 0;
    CHECK_EQ_INT(syncn_elect(&a, &duplicate, 1), 1);
    b.last_seen = 100;
    CHECK_EQ_INT(syncn_peers_expire(&b, 1, 109), 1);
    CHECK_EQ_INT(syncn_peers_expire(&b, 1, 110), 0);
    CHECK_EQ_INT(syncn_elect(&a, NULL, 0), 1);
    a.has_door = false; a.role = 0;
    CHECK_EQ_INT(syncn_elect(&a, NULL, 0), 0);
    CHECK_EQ_INT(syncn_elect(&a, &b, 1), 2);
    a.has_door = true;
    char msg[513]; syncn_peer_t decoded;
    size_t len = syncn_peers_encode(&a, "home", "192.0.2.250", msg, sizeof msg);
    CHECK(len > 0 && len <= 512);
    CHECK(syncn_peers_decode(msg, len, "home", "200", 123, &decoded));
    CHECK_EQ_INT(decoded.last_seen, 123);
    CHECK(!strcmp(decoded.serial, "100"));
    CHECK(!syncn_peers_decode(msg, len, "other", "200", 123, &decoded));
    CHECK(!syncn_peers_decode(msg, len, "home", "100", 123, &decoded));
    CHECK_EQ_INT(syncn_peers_encode(&a, "home", "", msg, 2), 0);
    const char *bad[] = {"", "{", "{}", "[]", "null", "{\"v\":2}",
        "{\"v\":1,\"serial\":\"x\",\"serial\":\"y\"}",
        "{\"v\":1,\"serial\":\"x\",\"ip\":\"bad\",\"role\":\"master\",\"has_door\":true,\"master_since\":1,\"home\":\"home\",\"door_vip\":\"\"}",
        "{\"v\":1,\"serial\":\"x\",\"ip\":\"127.0.0.1\",\"role\":\"master\",\"has_door\":true,\"master_since\":1e300,\"home\":\"home\",\"door_vip\":\"\"}"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!syncn_peers_decode(bad[i], strlen(bad[i]), "home", "200", 1, &decoded));
    memset(msg, 'x', sizeof msg);
    CHECK(!syncn_peers_decode(msg, sizeof msg, "home", "200", 1, &decoded));
    CHECK(!syncn_peers_decode(msg, 512, "home", "200", 1, &decoded));
    /* Every truncation and deterministic random byte sequence is bounded. */
    len = syncn_peers_encode(&a, "home", "", msg, sizeof msg);
    for (size_t i = 0; i < len; i++) CHECK(!syncn_peers_decode(msg, i, "home", "200", 1, &decoded));
    unsigned seed = 123;
    for (int j = 0; j < 1000; j++) {
        for (size_t i = 0; i < sizeof msg; i++) { seed = seed * 1664525u + 1013904223u; msg[i] = (char)(seed >> 24); }
        CHECK(!syncn_peers_decode(msg, (size_t)j % sizeof msg, "home", "200", 1, &decoded));
    }
    char path[] = "/tmp/syncn-peers-XXXXXX"; int fd = mkstemp(path); CHECK(fd >= 0); close(fd);
    FILE *f = fopen(path, "w");
    fputs("[panels]\nenabled = true\nrole = follower\nhome = house\nport = 18090\ndoor_vip = 192.0.2.250\niface = lo\nunknown = ignored\n", f); fclose(f);
    syncn_config cfg; syncn_config_defaults(&cfg);
    CHECK(!cfg.panels_enabled); CHECK_EQ_INT(cfg.panels_port, 8090); CHECK(!strcmp(cfg.panels_role, "auto"));
    CHECK(syncn_config_load(&cfg, path)); CHECK(cfg.panels_enabled);
    CHECK(!strcmp(cfg.panels_role, "follower")); CHECK(!strcmp(cfg.panels_home, "house"));
    CHECK_EQ_INT(cfg.panels_port, 18090); CHECK(!strcmp(cfg.panels_door_vip, "192.0.2.250")); CHECK(!strcmp(cfg.panels_iface, "lo"));
    CHECK_EQ_INT(syncn_peers_state_write(path, &a, &b, 1, "192.0.2.250", 100), 1);
    struct stat before, after; stat(path, &before);
    CHECK_EQ_INT(syncn_peers_state_write(path, &a, &b, 1, "192.0.2.250", 101), 0);
    stat(path, &after); CHECK(before.st_ino == after.st_ino);
    b.role = 2;
    CHECK_EQ_INT(syncn_peers_state_write(path, &a, &b, 1, "192.0.2.250", 102), 1);
    CHECK_EQ_INT(syncn_peers_state_write("/nonexistent/syncn/state", &a, &b, 1, "", 1), -1);
    unlink(path);
    syncn_config_defaults(&cfg); CHECK_EQ_INT(syncn_peers_start(&cfg), 0); syncn_peers_stop();
    CHECK_EQ_INT(syncn_peers_role(), 0); CHECK(syncn_peers_master_ip() == NULL);
}
