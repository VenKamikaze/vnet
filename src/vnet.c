// SPDX-License-Identifier: MIT
#include "direct.h"
#include "listing.h"
#include "relay_proto.h"
#include "vnet_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

const char *vnet_strerror(int err) {
    switch (err) {
        case VNET_OK: return "success";
        case VNET_EAGAIN: return "no data available (would block)";
        case VNET_EINVAL: return "invalid argument";
        case VNET_EMSGSIZE: return "datagram too large";
        case VNET_EBADF: return "bad socket handle";
        case VNET_EADDRINUSE: return "address already in use";
        case VNET_ENOMEM: return "out of memory";
        case VNET_ENOSOCK: return "no free socket slot";
        case VNET_EAFNOSUPPORT: return "address family not supported";
        case VNET_EIO: return "I/O error";
        case VNET_ENOTSUP: return "backend not supported in this build";
        case VNET_ENOBUFS: return "output buffer too small";
        case VNET_ETIMEDOUT: return "timed out";
        case VNET_ENOTCONN: return "not connected to a room";
        case VNET_ENOROOM: return "no such room";
        case VNET_EROOMFULL: return "room is full";
        case VNET_ELIMIT: return "refused by the relay (limit reached)";
        case VNET_EPROTO: return "relay protocol error";
        case VNET_ECLOSED: return "session closed by the relay";
        case VNET_ECONNREFUSED: return "relay unreachable";
        case VNET_ELOCKED: return "the host has locked the room";
        case VNET_EPASSWORD: return "the room has a password, and this is not it";
        case VNET_EREMOVED: return "the host has removed this player";
        case VNET_EBANNED: return "banned from the room";
        default: return "unknown error";
    }
}

// strlen(), reading no further than one past `max`.
static size_t strnlen_up_to(const char *s, size_t max) {
    size_t n = 0;
    while (n <= max && s[n]) n++;
    return n;
}

void vnet__logf(vnet *v, int level, const char *fmt, ...) {
    if (!v || !v->log) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    v->log(v->log_user, level, line);
}

uint64_t vnet__system_clock(void *user) {
    (void)user;
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    // Split to avoid overflowing QuadPart * 1000 on long uptimes.
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000u +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000u / (uint64_t)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

uint64_t vnet__now(vnet *v) { return v->clock(v->clock_user); }

uint64_t vnet_time(vnet *v) { return v ? vnet__now(v) : 0; }

#define VNET_STR_(x) #x
#define VNET_STR(x) VNET_STR_(x)
const char *vnet_version(void) {
    return VNET_STR(VNET_VERSION_MAJOR) "." VNET_STR(VNET_VERSION_MINOR) "." VNET_STR(VNET_VERSION_PATCH);
}

void vnet__wake(vnet *v) {
    if (v && v->wake) v->wake(v->wake_user);
}

void vnet_config_init(vnet_config *cfg) {
    if (cfg) memset(cfg, 0, sizeof *cfg);
}

typedef struct fallback_spec {
    unsigned primary_timeout_ms;
    relay_fallback_fn fn;
    const void *arg;
    size_t arg_len;
} fallback_spec;

static vnet *create(const vnet_config *cfg_in, int *err, const relay_transport_ops *ops, void *tp,
                    const fallback_spec *fb) {
    vnet_config cfg;
    int rc;
    int owns_tp = ops != NULL;  // the caller's transport is ours to destroy until the relay backend takes it
    if (cfg_in) cfg = *cfg_in;
    else memset(&cfg, 0, sizeof cfg);
    if (err) *err = VNET_OK;

    vnet *v = calloc(1, sizeof *v);
    if (!v) {
        rc = VNET_ENOMEM;
        goto fail_noctx;
    }
    v->log = cfg.log;
    v->log_user = cfg.log_user;
    v->clock = cfg.clock;
    v->clock_user = cfg.clock_user;
    v->wake = cfg.wake;
    v->wake_user = cfg.wake_user;
    v->imp_queue_len = cfg.impair_queue_len;
    v->max_sockets = cfg.max_sockets > 0 ? cfg.max_sockets : 16;
    v->max_dgram = VNET_MAX_DATAGRAM;

    // Impairment: environment replaces the configured value unless ignored.
    vnet_impair imp = cfg.impair;
    if (!cfg.ignore_env) {
        const char *env = getenv("VNET_IMPAIR");
        if (env && *env) {
            // Everything but the seed is replaced; the seed survives unless given.
            vnet_impair parsed;
            memset(&parsed, 0, sizeof parsed);
            parsed.seed = cfg.impair.seed;
            if (vnet__impair_parse_into(env, &parsed) != VNET_OK) {
                vnet__logf(v, VNET_LOG_ERROR, "VNET_IMPAIR is malformed: \"%s\"", env);
                rc = VNET_EINVAL;
                goto fail;
            }
            imp = parsed;
            vnet__logf(v, VNET_LOG_INFO, "impairment from VNET_IMPAIR=\"%s\"", env);
        }
    }
    rc = vnet__imp_validate(&imp);
    if (rc != VNET_OK) {
        vnet__logf(v, VNET_LOG_ERROR, "invalid impairment settings");
        goto fail;
    }

    // Relay backends time their handshake from creation: they need the clock
    // during init. (Loopback installs its virtual clock in its own init.)
    int is_relay = ops || cfg.backend == VNET_BACKEND_RELAY_UDP || cfg.backend == VNET_BACKEND_RELAY_WS ||
                   cfg.backend == VNET_BACKEND_RELAY_WT || cfg.backend == VNET_BACKEND_RELAY_AUTO;
    if (!v->clock && is_relay) v->clock = vnet__system_clock;
    rc = is_relay ? vnet__direct_check_config(&cfg) : cfg.direct == VNET_DIRECT_OFF ? VNET_OK : VNET_EINVAL;
    if (rc != VNET_OK) {
        vnet__logf(v, VNET_LOG_ERROR, "bad `direct` or `ice_servers` (direct paths need a relay backend, and ICE "
                                      "servers are \"stun:host:port\")");
        goto fail;
    }
    if (cfg.listing && cfg.listing->listed &&
        (!is_relay || (cfg.room && cfg.room[0]) || vnet__listing_check(cfg.listing) != VNET_OK)) {
        vnet__logf(v, VNET_LOG_ERROR, "bad `listing` (only the creator of a relay room can list it; see vnet_listing)");
        rc = VNET_EINVAL;
        goto fail;
    }
    if (is_relay && cfg.password && strnlen_up_to(cfg.password, RELAY_PASSWORD_MAX) > RELAY_PASSWORD_MAX) {
        vnet__logf(v, VNET_LOG_ERROR, "`password` is longer than %d bytes", RELAY_PASSWORD_MAX);  // (not shown)
        rc = VNET_EINVAL;
        goto fail;
    }
    if (ops) {  // test seam: a relay backend over the caller's transport
        owns_tp = 0;  // vnet__relay_init destroys it itself on failure
        if (fb) rc = vnet__relay_init_fallback(v, &cfg, ops, tp, fb->primary_timeout_ms, fb->fn, fb->arg, fb->arg_len);
        else rc = vnet__relay_init(v, &cfg, ops, tp);
    } else {
        switch (cfg.backend) {
            case VNET_BACKEND_UDP: rc = vnet__udp_init(v, &cfg); break;
            case VNET_BACKEND_LOOPBACK: rc = vnet__loopback_init(v, &cfg); break;
            case VNET_BACKEND_RELAY_UDP: rc = vnet__relay_udp_init(v, &cfg); break;
            case VNET_BACKEND_RELAY_WS: rc = vnet__relay_ws_init(v, &cfg); break;
            case VNET_BACKEND_RELAY_WT: rc = vnet__relay_wt_init(v, &cfg); break;
            case VNET_BACKEND_RELAY_AUTO: rc = vnet__relay_auto_init(v, &cfg); break;
            default: rc = VNET_ENOTSUP; break;
        }
    }
    if (rc != VNET_OK) goto fail;

    if (!v->clock) v->clock = vnet__system_clock;

    if (vnet__imp_enabled(&imp)) {
        v->imp = vnet__imp_create(v, &imp, cfg.impair_queue_len);
        if (!v->imp) {
            rc = VNET_ENOMEM;
            v->be->destroy(v);
            goto fail;
        }
    }
    return v;

fail:
    free(v);
fail_noctx:
    if (owns_tp) ops->destroy(tp);
    if (err) *err = rc;
    return NULL;
}

vnet *vnet_create(const vnet_config *cfg, int *err) { return create(cfg, err, NULL, NULL, NULL); }

vnet *vnet__create_with_relay_transport(const vnet_config *cfg, const relay_transport_ops *ops,
                                        void *tp, int *err) {
    return create(cfg, err, ops, tp, NULL);
}

vnet *vnet__create_with_relay_fallback(const vnet_config *cfg, const relay_transport_ops *ops, void *tp,
                                       unsigned primary_timeout_ms, relay_fallback_fn fb, const void *fb_arg,
                                       size_t fb_arg_len, int *err) {
    fallback_spec spec = {primary_timeout_ms, fb, fb_arg, fb_arg_len};
    return create(cfg, err, ops, tp, &spec);
}

void vnet_destroy(vnet *v) {
    if (!v) return;
    vnet__imp_destroy(v->imp);
    v->be->destroy(v);
    free(v);
}

int vnet_open(vnet *v, uint16_t port) {
    if (!v) return VNET_EINVAL;
    return v->be->open(v, port);
}

void vnet_close(vnet *v, int s) {
    if (!v) return;
    vnet__imp_purge_socket(v, s);
    v->be->close(v, s);
}

int vnet_local_addr(vnet *v, int s, vnet_addr *out) {
    if (!v || !out) return VNET_EINVAL;
    return v->be->local_addr(v, s, out);
}

int vnet__wire_send(vnet *v, int s, const void *buf, size_t len, const vnet_addr *to) {
    int rc = v->be->send(v, s, buf, len, to);
    if (rc >= 0) v->stats.wire_datagrams++;  // failed sends are not counted
    else if (rc == VNET_EAGAIN) v->stats.tx_dropped++;
    return rc;
}

int vnet_sendto(vnet *v, int s, const void *buf, size_t len, const vnet_addr *to) {
    if (!v) return VNET_EINVAL;
    if (len > VNET_MAX_DATAGRAM) return VNET_EMSGSIZE;
    if (!buf && len > 0) return VNET_EINVAL;
    if (!to || to->port == 0 || (to->family != VNET_AF_IPV4 && to->family != VNET_AF_IPV6))
        return VNET_EINVAL;

    if (!vnet__imp_active(v)) {
        int rc = vnet__wire_send(v, s, buf, len, to);
        if (rc < 0) return rc;
        v->stats.tx_datagrams++;
        v->stats.tx_bytes += len;
        return (int)len;
    }
    // Impaired: the datagram is accepted if the socket and family are usable,
    // exactly as the unimpaired path would have reported.
    int rc = v->be->check_send(v, s, to);
    if (rc < 0) return rc;
    v->stats.tx_datagrams++;
    v->stats.tx_bytes += len;
    vnet__imp_submit(v, s, buf, len, to);
    return (int)len;
}

int vnet_recvfrom(vnet *v, int s, void *buf, size_t cap, vnet_addr *from) {
    if (!v) return VNET_EINVAL;
    if (!buf && cap > 0) return VNET_EINVAL;
    vnet_addr tmp;
    int rc = v->be->recv(v, s, buf, cap, from ? from : &tmp);
    if (rc >= 0) {
        v->stats.rx_datagrams++;
        v->stats.rx_bytes += (uint64_t)rc;
    }
    return rc;
}

void vnet__release(vnet *v) { vnet__imp_release(v); }

int vnet_set_impair(vnet *v, const vnet_impair *imp) {
    if (!v) return VNET_EINVAL;
    int rc = vnet__imp_set(v, imp, v->imp_queue_len);
    if (rc == VNET_EINVAL) vnet__logf(v, VNET_LOG_ERROR, "invalid impairment settings");
    return rc;
}

void vnet__sleep(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);  // a signal ends it early: the caller looks around
#endif
}

int vnet_wait(vnet *v, int timeout_ms) {
    if (!v || timeout_ms < 0) return VNET_EINVAL;
    if (!v->be->wait) return VNET_ENOTSUP;
    // Never sleep past a delayed datagram's release: the caller must poll then.
    uint64_t due;
    if (vnet__imp_next_due(v, &due)) {
        uint64_t now = vnet__now(v);
        uint64_t left = due > now ? due - now : 0;
        if (left < (uint64_t)timeout_ms) timeout_ms = (int)left;
    }
    return v->be->wait(v, timeout_ms);
}

void vnet_poll(vnet *v) {
    if (!v) return;
    vnet__imp_release(v);
    v->be->poll(v);
}

int vnet_status(vnet *v, vnet_status_info *out) {
    if (!v) return VNET_EINVAL;
    vnet_status_info tmp;
    if (!out) out = &tmp;
    memset(out, 0, sizeof *out);
    out->state = VNET_STATUS_READY;
    out->transport = v->be->name;
    if (v->be->status) return v->be->status(v, out);
    return out->state;
}

int vnet_peer_path(vnet *v, const vnet_addr *peer) {
    if (!v || !peer) return VNET_EINVAL;
    vnet_direct *d = vnet__relay_direct(v);
    if (!d) return VNET_ENOTSUP;
    if (peer->family != VNET_AF_IPV4) return VNET_EINVAL;
    if (peer->bytes[0] != 10 || peer->bytes[1] != 0 || peer->bytes[2] != 0) return VNET_PATH_RELAY;
    return vnet__direct_path(d, peer->bytes[3]);
}

int vnet_set_direct(vnet *v, int direct) {
    if (!v) return VNET_EINVAL;
    vnet_direct *d = vnet__relay_direct(v);
    if (!d) return VNET_ENOTSUP;
    if (direct != VNET_DIRECT_OFF && direct != VNET_DIRECT_AUTO) return VNET_EINVAL;
    vnet__direct_set(d, direct, vnet__now(v));
    return VNET_OK;
}

int vnet_get_peer_info(vnet *v, const vnet_addr *peer, vnet_peer_info *out) {
    if (!out) return VNET_EINVAL;
    int path = vnet_peer_path(v, peer);
    if (path < 0) return path;
    memset(out, 0, sizeof *out);
    out->path = path;
    out->rtt_ms = -1;
    if (peer->bytes[0] == 10 && peer->bytes[1] == 0 && peer->bytes[2] == 0)
        vnet__relay_peer_info(v, peer->bytes[3], out);
    return VNET_OK;
}

const char *vnet_why_string(int why) {
    switch (why) {
        case VNET_WHY_NONE: return "nothing to report";
        case VNET_WHY_OFF_HERE: return "direct paths are turned off in this game";
        case VNET_WHY_NO_WEBRTC_HERE: return "this build or page cannot make direct paths";
        case VNET_WHY_OFF_THERE: return "the other player has direct paths turned off";
        case VNET_WHY_NO_WEBRTC_THERE: return "the other player's build or page cannot make direct paths";
        case VNET_WHY_REFUSED: return "the other player's game refused, without saying why";
        case VNET_WHY_NO_ANSWER:
            return "no answer: an older game, a relay that forbids direct paths, or a game that is paused";
        case VNET_WHY_NO_STUN_HERE: return "no STUN server answered: UDP to the internet may be blocked here";
        case VNET_WHY_NO_STUN_THERE: return "the other player offers no address that works outside their own network";
        case VNET_WHY_SAME_SITE:
            return "same public address but no way to each other: a STUN server on your own network may help";
        case VNET_WHY_BLOCKED: return "a firewall or router does not let the two players reach each other";
        case VNET_WHY_LOST: return "the direct path broke and is being tried again";
        case VNET_WHY_FAILED: return "the direct path failed, for a reason that cannot be told";
        default: return "unknown reason";
    }
}

int vnet_set_listing(vnet *v, const vnet_listing *listing) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_set_listing(v, listing);
}

int vnet_members(vnet *v, vnet_member *out, int cap) {
    if (!v || cap < 0 || (!out && cap > 0)) return VNET_EINVAL;
    return vnet__relay_members(v, out, cap);
}

int vnet_next_member_event(vnet *v, vnet_member_event *out) {
    if (!v || !out) return 0;
    return vnet__relay_next_member_event(v, out);
}

int vnet_remove_member(vnet *v, const vnet_member *who, int ban) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_host(v, VNET_HOST_REMOVE, who, ban, NULL);
}

int vnet_clear_bans(vnet *v) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_host(v, VNET_HOST_CLEAR, NULL, 0, NULL);
}

int vnet_close_room(vnet *v) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_host(v, VNET_HOST_CLOSE, NULL, 0, NULL);
}

int vnet_lock_room(vnet *v, int locked) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_host(v, VNET_HOST_LOCK, NULL, locked, NULL);
}

int vnet_set_password(vnet *v, const char *password) {
    if (!v) return VNET_EINVAL;
    return vnet__relay_host(v, VNET_HOST_PASSWORD, NULL, 0, password);
}

int vnet_next_host_result(vnet *v, vnet_host_result *out) {
    if (!v || !out) return 0;
    return vnet__relay_next_host_result(v, out);
}

void vnet_get_stats(const vnet *v, vnet_stats *out) {
    if (!out) return;
    if (v) *out = v->stats;
    else memset(out, 0, sizeof *out);
}
