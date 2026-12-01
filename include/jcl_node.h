#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "blelink.h"
#include "jcl_mqtt.h"
#include "cJSON.h"
#include "jcl_system.h"

typedef enum {
    JCL_NODE_IDLE = 0,
    JCL_NODE_CONNECTING, /* BLE connect + GATT discovery */
    JCL_NODE_HANDSHAKE,  /* info / auth in flight */
    JCL_NODE_UNADOPTED,  /* connected; node not in any system yet */
    JCL_NODE_FOREIGN,    /* connected; adopted by another system */
    JCL_NODE_READY,      /* authenticated */
    JCL_NODE_FAILED,     /* see status */
} jcl_node_state_t;

/* result XOR error is non-NULL. Both are owned by the caller of the callback (don't free). */
typedef void (*jcl_node_cb)(void *user, const cJSON *result, const cJSON *error);

typedef struct jcl_node_req jcl_node_req_t;

typedef struct {
    blelink_t          *ble;
    const jcl_system_t *sys;
    int                 conn;
    uint64_t            addr;
    char                name[32];
    jcl_node_state_t    state;
    char                status[160];
    uint16_t            mtu;

    char               *rx;
    size_t              rx_len, rx_cap;
    bool                rx_bad;

    int                 next_id;
    jcl_node_req_t     *pending;

    /* remote (MQTT) transport instead of BLE */
    bool                remote;
    jcl_mqtt_t         *mq;
    char                node_id[13];
    char                topic_cmd[160];
    uint64_t            last_ts;

    cJSON              *info;   /* last info result */
    cJSON              *config; /* last config.get result */
    cJSON              *stats;  /* last stats result */
    bool                rebooting;
} jcl_node_t;

/* GATT service of the devices (128-bit UUID strings). Call once before connecting. */
void        jcl_node_set_service(const char *svc_uuid, const char *rx_uuid, const char *tx_uuid);

void        jcl_node_open(jcl_node_t *n, blelink_t *ble, const jcl_system_t *sys, uint64_t addr, const char *name);
void        jcl_node_close(jcl_node_t *n);

/* Open a session over MQTT (adopted nodes on the network; requests are signed). */
void        jcl_node_open_remote(jcl_node_t *n, jcl_mqtt_t *mq, const jcl_system_t *sys, const char *prefix,
                                 const char *node_id, const char *name);

/* Feed an MQTT response (.../node/<id>/rsp); returns true if it was ours. */
bool        jcl_node_handle_rsp(jcl_node_t *n, const char *node_id, const char *json);

/* Feed a blelink event; returns true if it belonged to this node. */
bool        jcl_node_handle_event(jcl_node_t *n, const blelink_event_t *ev);

/* Timeouts. */
void        jcl_node_tick(jcl_node_t *n, double now);

/* Send an RPC. Takes ownership of params (may be NULL). Returns request id or -1. */
int         jcl_node_call(jcl_node_t *n, const char *method, cJSON *params, jcl_node_cb cb, void *user);

/* Adopt into our system (state must be JCL_NODE_UNADOPTED). */
void        jcl_node_adopt(jcl_node_t *n);

/* Re-fetch config (after a save). */
void        jcl_node_refresh_config(jcl_node_t *n);

const char *jcl_node_state_name(jcl_node_state_t s);
