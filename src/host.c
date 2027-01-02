// SPDX-License-Identifier: MIT
#include "host.h"

#include <string.h>

static host_op *at(vnet_host_state *hs, int i) { return &hs->q[(hs->head + i) % HOST_QUEUE]; }

// Nothing was done with anything that waits.
static void give_up(vnet_host_state *hs) {
    for (; hs->done < hs->n; hs->done++) at(hs, hs->done)->result = VNET_HOST_UNSUPPORTED;
    hs->out = 0;
}

int vnet__host_add(vnet_host_state *hs, int what, const vnet_member *who, int ban) {
    if (hs->n == HOST_QUEUE) return VNET_EAGAIN;
    host_op *op = at(hs, hs->n++);
    memset(op, 0, sizeof *op);
    op->what = (uint8_t)what;
    if (who) {
        op->octet = who->addr.bytes[3];
        op->id = (uint16_t)who->id;
        op->ban = ban != 0;
    }
    if (hs->unsupported) give_up(hs);
    return 0;
}

size_t vnet__host_poll(vnet_host_state *hs, uint64_t now, uint8_t *out) {
    if (hs->done == hs->n) return 0;
    if (!hs->out) {
        hs->out = 1;
        hs->seq++;
        hs->sends = 0;
        hs->next_send = now;
    }
    if (now < hs->next_send) return 0;
    // A relay that has answered before knows these: go on asking.
    if (hs->sends >= HOST_SENDS && !hs->answered) {
        hs->unsupported = 1;
        give_up(hs);
        return 0;
    }
    if (hs->sends < HOST_SENDS) hs->sends++;  // counted per send, so that a suspended page does not use them up
    hs->next_send = now + HOST_RETRY_MS;
    host_op *op = at(hs, hs->done);
    op->sent = 1;
    op->seq = hs->seq;
    size_t n = 0;
    out[n++] = RELAY_T_HOST;
    out[n++] = (uint8_t)(hs->seq >> 8);
    out[n++] = (uint8_t)hs->seq;
    out[n++] = op->what;  // (the ops on the wire have the numbers of VNET_HOST_*)
    if (op->what == VNET_HOST_REMOVE) {
        out[n++] = op->octet;
        out[n++] = (uint8_t)(op->id >> 8);
        out[n++] = (uint8_t)op->id;
        out[n++] = op->ban ? RELAY_HOST_BAN : 0;
    }
    return n;
}

static uint8_t result_of(uint8_t result) {
    static const uint8_t results[] = {VNET_HOST_DONE,       VNET_HOST_REFUSED, VNET_HOST_REFUSED,
                                      VNET_HOST_BAN_SHARED, VNET_HOST_BAN_OWN, VNET_HOST_BAN_FULL,
                                      VNET_HOST_BAN_GONE};
    return result < sizeof results ? results[result] : VNET_HOST_REFUSED;
}

void vnet__host_ack(vnet_host_state *hs, uint16_t seq, uint8_t result) {
    // Any answer says that the relay knows these: a stall is not an old relay.
    hs->answered = 1;
    hs->unsupported = 0;
    if (hs->out && seq == hs->seq) {
        at(hs, hs->done++)->result = result_of(result);
        hs->out = 0;
        return;
    }
    for (int i = 0; i < hs->done; i++) {  // one that was given up
        host_op *op = at(hs, i);
        if (op->result == VNET_HOST_UNSUPPORTED && op->sent && op->seq == seq) op->result = result_of(result);
    }
}

int vnet__host_next_due(const vnet_host_state *hs, uint64_t *due) {
    if (hs->done == hs->n) return 0;
    *due = hs->out ? hs->next_send : 0;
    return 1;
}

int vnet__host_next(vnet_host_state *hs, vnet_host_result *out) {
    if (!hs->done) return 0;
    const host_op *op = at(hs, 0);
    memset(out, 0, sizeof *out);
    out->what = op->what;
    out->result = op->result;
    if (op->what == VNET_HOST_REMOVE) {
        out->member.addr.family = VNET_AF_IPV4;
        out->member.addr.bytes[0] = 10;
        out->member.addr.bytes[3] = op->octet;
        out->member.id = op->id;
    }
    hs->head = (hs->head + 1) % HOST_QUEUE;
    hs->n--;
    hs->done--;
    return 1;
}
