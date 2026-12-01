#include "jcl_node.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jcl_rpc_host.h"
#include "jcl_sha256.h"

static const char *s_svc = "", *s_rx = "", *s_tx = "";

void               jcl_node_set_service(const char *svc_uuid, const char *rx_uuid, const char *tx_uuid) {
    s_svc = svc_uuid;
    s_rx  = rx_uuid;
    s_tx  = tx_uuid;
}

#define RPC_TIMEOUT_S 20.0

struct jcl_node_req {
    int             id;
    char            method[24];
    jcl_node_cb     cb;
    void           *user;
    double          deadline; /* 0 until the clock is known (set on first tick) */
    jcl_node_req_t *next;
};

static double s_now;

static void   on_info_cb_fwd(void *user, const cJSON *res, const cJSON *err);

const char   *jcl_node_state_name(jcl_node_state_t s) {
    switch (s) {
    case JCL_NODE_IDLE:       return "idle";
    case JCL_NODE_CONNECTING: return "connecting";
    case JCL_NODE_HANDSHAKE:  return "handshake";
    case JCL_NODE_UNADOPTED:  return "not adopted";
    case JCL_NODE_FOREIGN:    return "adopted by another system";
    case JCL_NODE_READY:      return "ready";
    case JCL_NODE_FAILED:     return "failed";
    }
    return "?";
}

static void set_status(jcl_node_t *n, jcl_node_state_t st, const char *fmt, ...) {
    n->state = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(n->status, sizeof(n->status), fmt, ap);
    va_end(ap);
}

static void fail_all(jcl_node_t *n, const char *why) {
    cJSON *err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", -1);
    cJSON_AddStringToObject(err, "msg", why);
    jcl_node_req_t *r = n->pending;
    n->pending        = NULL;
    while (r) {
        jcl_node_req_t *next = r->next;
        if (r->cb) {
            r->cb(r->user, NULL, err);
        }
        free(r);
        r = next;
    }
    cJSON_Delete(err);
}

void jcl_node_open(jcl_node_t *n, blelink_t *ble, const jcl_system_t *sys, uint64_t addr, const char *name) {
    jcl_node_close(n);
    memset(n, 0, sizeof(*n));
    n->ble     = ble;
    n->sys     = sys;
    n->addr    = addr;
    n->next_id = 1;
    n->mtu     = 23;
    snprintf(n->name, sizeof(n->name), "%s", name ? name : "");
    n->conn = blelink_connect(ble, addr, s_svc, s_rx, s_tx);
    if (n->conn <= 0) {
        set_status(n, JCL_NODE_FAILED, "connect failed");
    } else {
        set_status(n, JCL_NODE_CONNECTING, "connecting...");
    }
}

void jcl_node_open_remote(jcl_node_t *n, jcl_mqtt_t *mq, const jcl_system_t *sys, const char *prefix,
                          const char *node_id, const char *name) {
    jcl_node_close(n);
    memset(n, 0, sizeof(*n));
    n->sys     = sys;
    n->remote  = true;
    n->mq      = mq;
    n->conn    = -1;
    /* ids are echoed on a shared topic: start somewhere unlikely to collide */
    n->next_id = 1000 + (int)(jcl_epoch_ms() % 900000);
    snprintf(n->node_id, sizeof(n->node_id), "%s", node_id);
    snprintf(n->name, sizeof(n->name), "%s", name ? name : node_id);
    snprintf(n->topic_cmd, sizeof(n->topic_cmd), "%s/%s/node/%s/cmd", prefix, sys->id, node_id);
    for (int i = 0; i < 6; i++) {
        unsigned v;
        sscanf(node_id + 2 * i, "%2x", &v);
        n->addr = n->addr << 8 | v;
    }
    if (!jcl_mqtt_connected(mq)) {
        set_status(n, JCL_NODE_FAILED, "not connected to the broker (Live data)");
        return;
    }
    set_status(n, JCL_NODE_HANDSHAKE, "over network, waiting for the node...");
    jcl_node_call(n, "info", NULL, on_info_cb_fwd, n);
}

void jcl_node_close(jcl_node_t *n) {
    if (n->conn > 0 && n->ble) {
        blelink_disconnect(n->ble, n->conn);
    }
    fail_all(n, "closed");
    free(n->rx);
    cJSON_Delete(n->info);
    cJSON_Delete(n->config);
    cJSON_Delete(n->stats);
    blelink_t          *ble = n->ble;
    const jcl_system_t *sys = n->sys;
    memset(n, 0, sizeof(*n));
    n->ble = ble;
    n->sys = sys;
}

/* ---- RPC ---- */

static void send_frames(jcl_node_t *n, const char *msg, size_t len) {
    size_t  chunk = JCL_RPC_FRAME_SIZE(n->mtu >= 23 ? n->mtu : 23) - 1;
    uint8_t frame[BLELINK_DATA_MAX];
    if (chunk > sizeof(frame) - 1) {
        chunk = sizeof(frame) - 1;
    }
    size_t  off = 0;
    uint8_t seq = 0;
    do {
        size_t take  = len - off < chunk ? len - off : chunk;
        bool   final = off + take >= len;
        frame[0]     = (uint8_t)((seq & JCL_RPC_FRAME_SEQ_MASK) | (final ? JCL_RPC_FRAME_FINAL : 0));
        memcpy(frame + 1, msg + off, take);
        blelink_write(n->ble, n->conn, frame, take + 1);
        off += take;
        seq++;
    } while (off < len);
}

int jcl_node_call(jcl_node_t *n, const char *method, cJSON *params, jcl_node_cb cb, void *user) {
    if (n->remote) {
        if (n->state == JCL_NODE_FAILED || n->state == JCL_NODE_IDLE || !jcl_mqtt_connected(n->mq)) {
            cJSON_Delete(params);
            return -1;
        }
        int             id  = n->next_id++;
        char           *env = jcl_rpc_envelope(n->sys->key, JCL_SYSTEM_KEY_LEN, id, method, params, &n->last_ts);
        jcl_node_req_t *r   = calloc(1, sizeof(*r));
        r->id               = id;
        snprintf(r->method, sizeof(r->method), "%s", method);
        r->cb       = cb;
        r->user     = user;
        r->deadline = s_now + RPC_TIMEOUT_S;
        r->next     = n->pending;
        n->pending  = r;
        jcl_mqtt_publish(n->mq, n->topic_cmd, env, strlen(env), false);
        cJSON_free(env);
        return id;
    }
    if (n->conn <= 0 || n->state == JCL_NODE_CONNECTING || n->state == JCL_NODE_FAILED) {
        cJSON_Delete(params);
        return -1;
    }
    cJSON *req = cJSON_CreateObject();
    int    id  = n->next_id++;
    cJSON_AddNumberToObject(req, "id", id);
    cJSON_AddStringToObject(req, "m", method);
    cJSON_AddItemToObject(req, "p", params ? params : cJSON_CreateObject());
    char *txt = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!txt) {
        return -1;
    }
    size_t len = strlen(txt);
    if (len > JCL_RPC_MAX_REQ) {
        cJSON_free(txt);
        return -1;
    }

    jcl_node_req_t *r = calloc(1, sizeof(*r));
    r->id             = id;
    snprintf(r->method, sizeof(r->method), "%s", method);
    r->cb       = cb;
    r->user     = user;
    r->deadline = s_now + RPC_TIMEOUT_S;
    r->next     = n->pending;
    n->pending  = r;

    send_frames(n, txt, len);
    cJSON_free(txt);
    return id;
}

static void on_message(jcl_node_t *n, const char *txt) {
    cJSON *msg = cJSON_Parse(txt);
    if (!msg) {
        return;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    if (cJSON_IsNumber(id)) {
        jcl_node_req_t **pp = &n->pending;
        while (*pp && (*pp)->id != id->valueint) {
            pp = &(*pp)->next;
        }
        if (*pp) {
            jcl_node_req_t *r = *pp;
            *pp               = r->next;
            const cJSON *res  = cJSON_GetObjectItemCaseSensitive(msg, "r");
            const cJSON *err  = cJSON_GetObjectItemCaseSensitive(msg, "e");
            if (r->cb) {
                r->cb(r->user, err ? NULL : res, err);
            }
            free(r);
        }
    }
    cJSON_Delete(msg);
}

static void on_notify(jcl_node_t *n, const uint8_t *data, size_t len) {
    if (len < 1) {
        return;
    }
    uint8_t hdr = data[0];
    if ((hdr & JCL_RPC_FRAME_SEQ_MASK) == 0) {
        n->rx_len = 0;
        n->rx_bad = false;
    }
    if (n->rx_len + len > JCL_RPC_MAX_RESP + 1) {
        n->rx_bad = true;
    } else {
        if (n->rx_cap < n->rx_len + len + 1) {
            n->rx_cap = JCL_RPC_MAX_RESP + 2;
            n->rx     = realloc(n->rx, n->rx_cap);
        }
        memcpy(n->rx + n->rx_len, data + 1, len - 1);
        n->rx_len += len - 1;
    }
    if (hdr & JCL_RPC_FRAME_FINAL) {
        if (!n->rx_bad) {
            n->rx[n->rx_len] = '\0';
            on_message(n, n->rx);
        }
        n->rx_len = 0;
    }
}

/* ---- handshake ---- */

static void store(cJSON **slot, const cJSON *v) {
    cJSON_Delete(*slot);
    *slot = v ? cJSON_Duplicate(v, 1) : NULL;
}

static void on_config(void *user, const cJSON *res, const cJSON *err) {
    jcl_node_t *n = user;
    if (res) {
        store(&n->config, res);
    }
}

void        jcl_node_refresh_config(jcl_node_t *n) { jcl_node_call(n, "config.get", NULL, on_config, n); }

static void become_ready(jcl_node_t *n) {
    set_status(n, JCL_NODE_READY, "ready");
    jcl_node_refresh_config(n);
}

static void on_auth(void *user, const cJSON *res, const cJSON *err) {
    jcl_node_t *n = user;
    if (res) {
        become_ready(n);
    } else {
        const cJSON *m = cJSON_GetObjectItemCaseSensitive(err, "msg");
        set_status(n, JCL_NODE_FAILED, "auth failed: %s (different key for this system id?)",
                   cJSON_IsString(m) ? m->valuestring : "?");
    }
}

static bool hex_decode(const char *s, uint8_t *out, size_t n) {
    if (!s || strlen(s) != 2 * n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}

static void on_info(void *user, const cJSON *res, const cJSON *err) {
    jcl_node_t *n = user;
    if (!res) {
        set_status(n, JCL_NODE_FAILED, "info failed");
        return;
    }
    store(&n->info, res);
    const cJSON *adopted = cJSON_GetObjectItemCaseSensitive(res, "adopted");
    const cJSON *sid     = cJSON_GetObjectItemCaseSensitive(res, "system_id");
    const cJSON *nonce   = cJSON_GetObjectItemCaseSensitive(res, "nonce");
    const cJSON *name    = cJSON_GetObjectItemCaseSensitive(res, "name");
    if (cJSON_IsString(name)) {
        snprintf(n->name, sizeof(n->name), "%s", name->valuestring);
    }

    if (!cJSON_IsTrue(adopted)) {
        set_status(n, JCL_NODE_UNADOPTED, "not adopted");
        return;
    }
    if (n->remote) {
        /* The node only answers requests signed with our key. */
        become_ready(n);
        return;
    }
    if (!cJSON_IsString(sid) || strcmp(sid->valuestring, n->sys->id) != 0) {
        set_status(n, JCL_NODE_FOREIGN, "adopted by system \"%s\" (hold BOOT 10 s to factory reset)",
                   cJSON_IsString(sid) ? sid->valuestring : "?");
        return;
    }
    uint8_t nb[16], mac[32];
    if (!cJSON_IsString(nonce) || !hex_decode(nonce->valuestring, nb, sizeof(nb))) {
        set_status(n, JCL_NODE_FAILED, "bad nonce");
        return;
    }
    jcl_hmac_sha256(n->sys->key, JCL_SYSTEM_KEY_LEN, nb, sizeof(nb), mac);
    char hex[65];
    for (int i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", mac[i]);
    }
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "mac", hex);
    jcl_node_call(n, "auth", p, on_auth, n);
}

static void on_adopt_net(void *user, const cJSON *res, const cJSON *err) {
    jcl_node_t *n = user;
    if (res && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "reboot"))) {
        n->rebooting = true;
        set_status(n, JCL_NODE_READY, "adopted; restarting to join \"%s\"", n->sys->net.ssid);
    } else {
        become_ready(n);
    }
}

static void on_adopt(void *user, const cJSON *res, const cJSON *err) {
    jcl_node_t *n = user;
    if (res && jcl_system_net_ready(n->sys)) {
        /* new nodes join the system network straight away */
        set_status(n, JCL_NODE_READY, "adopted; sending network settings...");
        jcl_node_call(n, "config.set", jcl_system_net_params(n->sys), on_adopt_net, n);
    } else if (res) {
        become_ready(n);
    } else {
        const cJSON *m = cJSON_GetObjectItemCaseSensitive(err, "msg");
        set_status(n, JCL_NODE_FAILED, "adopt failed: %s", cJSON_IsString(m) ? m->valuestring : "?");
    }
}

void jcl_node_adopt(jcl_node_t *n) {
    if (n->state != JCL_NODE_UNADOPTED) {
        return;
    }
    char hex[2 * JCL_SYSTEM_KEY_LEN + 1];
    jcl_system_key_hex(n->sys, hex);
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "system_id", n->sys->id);
    cJSON_AddStringToObject(p, "key", hex);
    set_status(n, JCL_NODE_HANDSHAKE, "adopting...");
    jcl_node_call(n, "adopt", p, on_adopt, n);
}

/* ---- events ---- */

bool jcl_node_handle_rsp(jcl_node_t *n, const char *node_id, const char *json) {
    if (!n->remote || strcmp(n->node_id, node_id) != 0) {
        return false;
    }
    on_message(n, json);
    return true;
}

static void on_info_cb_fwd(void *user, const cJSON *res, const cJSON *err) { on_info(user, res, err); }

bool        jcl_node_handle_event(jcl_node_t *n, const blelink_event_t *ev) {
    if (n->remote) {
        return false;
    }
    if (n->conn <= 0 || ev->conn != n->conn) {
        return false;
    }
    switch (ev->type) {
    case BLELINK_EV_CONNECTED:
        n->mtu = ev->mtu;
        set_status(n, JCL_NODE_HANDSHAKE, "connected, handshake...");
        jcl_node_call(n, "info", NULL, on_info, n);
        break;
    case BLELINK_EV_MTU: n->mtu = ev->mtu; break;
    case BLELINK_EV_CONNECT_FAILED:
        n->conn = 0;
        fail_all(n, "connect failed");
        set_status(n, JCL_NODE_FAILED, "connect failed: %s", ev->msg);
        break;
    case BLELINK_EV_DISCONNECTED:
        n->conn = 0;
        fail_all(n, "disconnected");
        set_status(n, JCL_NODE_FAILED, n->rebooting ? "node rebooting" : "disconnected");
        break;
    case BLELINK_EV_NOTIFY:       on_notify(n, ev->data, ev->len); break;
    case BLELINK_EV_WRITE_FAILED: set_status(n, n->state, "write failed: %s", ev->msg); break;
    default:                      break;
    }
    return true;
}

void jcl_node_tick(jcl_node_t *n, double now) {
    s_now               = now;
    jcl_node_req_t **pp = &n->pending;
    while (*pp) {
        jcl_node_req_t *r = *pp;
        if (r->deadline == 0) {
            r->deadline = now + RPC_TIMEOUT_S;
        }
        if (now > r->deadline) {
            *pp        = r->next;
            cJSON *err = cJSON_CreateObject();
            cJSON_AddNumberToObject(err, "code", -2);
            cJSON_AddStringToObject(err, "msg", "timeout");
            if (r->cb) {
                r->cb(r->user, NULL, err);
            }
            cJSON_Delete(err);
            free(r);
            if (n->state == JCL_NODE_HANDSHAKE) {
                set_status(n, JCL_NODE_FAILED, "no response from node");
            }
            continue;
        }
        pp = &r->next;
    }
}
