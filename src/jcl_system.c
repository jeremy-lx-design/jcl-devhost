#include "jcl_system.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "jcl_paths.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define MKDIR(p) mkdir((p), 0700)
#if defined(__APPLE__)
#include <stdlib.h> /* arc4random_buf */
#else
#include <sys/random.h>
#endif
#endif

bool jcl_os_random(void *buf, int n) {
#ifdef _WIN32
    return BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
    arc4random_buf(buf, (size_t)n);
    return true;
#else
    return getrandom(buf, (size_t)n, 0) == n;
#endif
}

static void config_dir(char *out, size_t cap) { jcl_config_dir(out, cap); }

void        jcl_system_key_hex(const jcl_system_t *s, char out[2 * JCL_SYSTEM_KEY_LEN + 1]) {
    static const char h[] = "0123456789abcdef";
    for (int i = 0; i < JCL_SYSTEM_KEY_LEN; i++) {
        out[2 * i]     = h[s->key[i] >> 4];
        out[2 * i + 1] = h[s->key[i] & 0xf];
    }
    out[2 * JCL_SYSTEM_KEY_LEN] = '\0';
}

static bool parse_key(const char *hex, uint8_t *key) {
    if (!hex || strlen(hex) != 2 * JCL_SYSTEM_KEY_LEN) {
        return false;
    }
    for (int i = 0; i < JCL_SYSTEM_KEY_LEN; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        key[i] = (uint8_t)v;
    }
    return true;
}

static bool valid_id(const char *id) {
    size_t n = strlen(id);
    if (n == 0 || n >= JCL_SYSTEM_ID_MAX) {
        return false;
    }
    for (const char *p = id; *p; p++) {
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || *p == '-')) {
            return false;
        }
    }
    return true;
}

bool   jcl_system_net_ready(const jcl_system_t *s) { return s->net.ssid[0] && s->net.mqtt_uri[0]; }

cJSON *jcl_system_net_params(const jcl_system_t *s) {
    const jcl_sys_net_t *n = &s->net;
    cJSON               *p = cJSON_CreateObject();
    cJSON_AddBoolToObject(p, "net.custom", false);
    cJSON_AddStringToObject(p, "wifi.ssid", n->ssid);
    cJSON_AddStringToObject(p, "wifi.pass", n->pass);
    cJSON_AddStringToObject(p, "mqtt.uri", n->mqtt_uri);
    cJSON_AddStringToObject(p, "mqtt.user", n->mqtt_user);
    cJSON_AddStringToObject(p, "mqtt.pass", n->mqtt_pass);
    cJSON_AddStringToObject(p, "mqtt.prefix", n->mqtt_prefix[0] ? n->mqtt_prefix : jcl_paths_app());
    if (n->ntp[0]) cJSON_AddStringToObject(p, "ntp.server", n->ntp);
    return p;
}

#define NET_FIELDS(X)                                                                                \
    X(ssid, "wifi_ssid")                                                                             \
    X(pass, "wifi_pass") X(mqtt_uri, "mqtt_uri") X(mqtt_user, "mqtt_user") X(mqtt_pass, "mqtt_pass") \
        X(mqtt_prefix, "mqtt_prefix") X(ntp, "ntp")

static bool save(jcl_system_t *s, char *msg, int cap) {
    char dir[480];
    config_dir(dir, sizeof(dir));
    MKDIR(dir); /* ok if it exists */

    char hex[2 * JCL_SYSTEM_KEY_LEN + 1];
    jcl_system_key_hex(s, hex);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "system_id", s->id);
    cJSON_AddStringToObject(o, "key", hex);
    cJSON *net = cJSON_AddObjectToObject(o, "network");
#define PUT(f, k) cJSON_AddStringToObject(net, k, s->net.f);
    NET_FIELDS(PUT)
#undef PUT
    char *txt = cJSON_Print(o);
    cJSON_Delete(o);

    FILE *f = fopen(s->path, "wb");
    if (!f) {
        snprintf(msg, cap, "can't write %s: %s", s->path, strerror(errno));
        cJSON_free(txt);
        return false;
    }
    fputs(txt, f);
    fclose(f);
    cJSON_free(txt);
#ifndef _WIN32
    chmod(s->path, 0600); /* contains the system key */
#endif
    return true;
}

bool jcl_system_load_or_create(jcl_system_t *s, char *msg, int cap) {
    char dir[480];
    config_dir(dir, sizeof(dir));
#ifdef _WIN32
    snprintf(s->path, sizeof(s->path), "%s\\system.json", dir);
#else
    snprintf(s->path, sizeof(s->path), "%s/system.json", dir);
#endif

    FILE *f = fopen(s->path, "rb");
    if (f) {
        char   buf[4096];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n]           = '\0';
        cJSON       *o   = cJSON_Parse(buf);
        const cJSON *id  = cJSON_GetObjectItemCaseSensitive(o, "system_id");
        const cJSON *key = cJSON_GetObjectItemCaseSensitive(o, "key");
        bool         ok  = cJSON_IsString(id) && valid_id(id->valuestring) && cJSON_IsString(key) &&
                  parse_key(key->valuestring, s->key);
        if (ok) {
            snprintf(s->id, sizeof(s->id), "%s", id->valuestring);
            const cJSON *net = cJSON_GetObjectItemCaseSensitive(o, "network");
            memset(&s->net, 0, sizeof(s->net));
#define GET(f, k)                                                                          \
    {                                                                                      \
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(net, k);                         \
        if (cJSON_IsString(v)) snprintf(s->net.f, sizeof(s->net.f), "%s", v->valuestring); \
    }
            NET_FIELDS(GET)
#undef GET
        }
        cJSON_Delete(o);
        if (ok) {
            return true;
        }
        snprintf(msg, cap, "%s is invalid; not overwriting it", s->path);
        return false;
    }

    /* First run: new system. */
    uint8_t rnd[3];
    if (!jcl_os_random(rnd, sizeof(rnd)) || !jcl_os_random(s->key, JCL_SYSTEM_KEY_LEN)) {
        snprintf(msg, cap, "no OS random source");
        return false;
    }
    snprintf(s->id, sizeof(s->id), "sys-%02x%02x%02x", rnd[0], rnd[1], rnd[2]);
    return save(s, msg, cap);
}

bool jcl_system_save(jcl_system_t *s, char *msg, int cap) { return save(s, msg, cap); }

bool jcl_system_import(jcl_system_t *s, const char *id, const char *key_hex, char *msg, int cap) {
    jcl_system_t n = *s;
    if (!valid_id(id)) {
        snprintf(msg, cap, "system id: 1-16 chars of [0-9a-z-]");
        return false;
    }
    if (!parse_key(key_hex, n.key)) {
        snprintf(msg, cap, "key: 64 hex characters");
        return false;
    }
    snprintf(n.id, sizeof(n.id), "%s", id);
    if (!save(&n, msg, cap)) {
        return false;
    }
    *s = n;
    return true;
}
