#include "xtun.h"
#include "xdtls.h"
#include "xudp.h"
#include "xpoll.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#ifdef __APPLE__
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#endif
#define XT_QUEUE 64
#define XT_READ_BUDGET 32
/* Linux clamps SO_RCVBUF/SO_SNDBUF to 2x rmem_max and ignores the rest. */
#define XT_UDP_BUFFER (4*1024*1024)
enum { READY = 1, DATA, PING, PONG, CLOSE, ARQ_DATA, ARQ_NACK, ARQ_MARK, ARQ_NACK_PACKED, ARQ_MARK_STATE };
#define ARQ_WINDOW 16384u
_Static_assert(ARQ_WINDOW < 32768u && (65536u % ARQ_WINDOW) == 0,
               "ARQ ring must divide the wire sequence space and stay below half range");
#define ARQ_CACHE_TTL 5000u
#define ARQ_ORDER_WAIT 3000u /* release later packets without abandoning repair */
#define ARQ_REORDER 0u /* new gaps request repair in the current event-loop pass */
#ifndef ARQ_ADAPTIVE_FEEDBACK
#define ARQ_ADAPTIVE_FEEDBACK 1 /* 0 restores the fixed 20ms first retry; first requests stay immediate */
#endif
#define ARQ_FEEDBACK_GAP 5u
#define ARQ_INITIAL 20u
#define ARQ_BACKOFF_MAX 200u
#define ARQ_RESEND_GAP 100u /* fallback until an authenticated PONG gives RTT */
#define ARQ_REPAIR_LIMIT 32u /* covers legitimate 200ms retries throughout the 5s lifetime */
#define ARQ_MARK_INTERVAL 200u
#define ARQ_BATCH 512u /* legacy ID-list limit */
#define ARQ_NACK_BYTES 1024u /* bounded below the minimum inner MTU */
enum { ARQ_IDS, ARQ_RANGE, ARQ_BITMAP };
typedef struct {
    uint32_t seq;
    uint64_t born, feedback_due, received_at;
    unsigned delay;
    int received, expired, requested, gap;
    size_t len;
    unsigned char bytes[XT_MTU_MAX];
} ArqRx;
typedef struct {
    uint32_t seq;
    uint64_t born, retry_at, wanted_at;
    unsigned retries, queued, wanted, wait_reason;
    size_t len;
    unsigned char bytes[2 + XT_MTU_MAX];
} ArqTx;
typedef struct {
    uint32_t next, sent, high;
    uint32_t delivered;
    uint32_t received_through, peer_received; /* strict receipt ACK, never TTL skips */
    uint32_t unavailable, peer_unavailable;
    unsigned buffered;
    uint64_t last_data, last_rx_data, last_mark, nack_due, last_feedback;
    unsigned missing, cursor;
    unsigned pending, repair_cursor, srtt, last_rtt;
    uint64_t ping_token, ping_sent;
    int ping_wait;
    int timer, timer_logged, schedule_dirty, nack_queued, mark_queued;
    ArqRx rx[ARQ_WINDOW];
    ArqTx tx[ARQ_WINDOW];
} Arq;
volatile sig_atomic_t xt_stop;

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3]; }
static void put32(unsigned char *p, uint32_t n) { p[0]=n>>24; p[1]=n>>16; p[2]=n>>8; p[3]=n; }
static uint16_t be16(const unsigned char *p) { return (uint16_t)((unsigned)p[0]<<8 | p[1]); }
static void put16(unsigned char *p, uint16_t n) { p[0]=(unsigned char)(n>>8); p[1]=(unsigned char)n; }
unsigned xt_mtu_offer(size_t payload, unsigned ceiling) {
    if (payload < XT_HEADER + XT_MTU) return 0;
    size_t mtu = payload - XT_HEADER;
    if (mtu > XT_MTU_MAX) mtu = XT_MTU_MAX;
    if (ceiling && mtu > ceiling) mtu = ceiling;
    return mtu >= XT_MTU ? (unsigned)mtu : 0;
}
int xt_packet_valid(const XtConfig *c, const void *bytes, size_t n, int inbound) {
    const unsigned char *p = bytes;
    if (n < 20 || n > (c->mtu ? c->mtu : XT_MTU) || (p[0] >> 4) != 4) return 0;
    size_t header = (p[0] & 15) * 4;
    if (header < 20 || header > n || ((size_t)p[2]<<8 | p[3]) != n) return 0;
    unsigned sum = 0;
    for (size_t i = 0; i < header; i += 2) sum += ((unsigned)p[i]<<8) | p[i+1];
    while (sum >> 16) sum = (sum & 65535) + (sum >> 16);
    if (sum != 65535) return 0;
    uint32_t src = be32(p+12), dst = be32(p+16);
    /* Either peer may route the explicitly authorized networks behind itself. */
    uint32_t local = inbound ? dst : src;
    int local_allowed = 0;
    for (unsigned i = 0; i < c->local_count; ++i)
        if ((local & c->local_networks[i].mask) == c->local_networks[i].network) local_allowed = 1;
    return local_allowed && xt_allowed(c, inbound ? src : dst);
}
typedef struct Tunnel Tunnel;
typedef struct {
    const XtConfig *config;
    Tunnel *slots;
    unsigned count, blocked;
    int routes;
} Listener;

struct Tunnel {
    Listener *listener;
    int blocked;
    XtConfig *cfg;
    xUdp *udp;
    xUdpAddress peer;
    xDtls *dtls;
    XtDevice *dev;
    uint64_t now, born, last_rx, last_tx, last_ready, last_ping, records;
    uint64_t tx_packets, rx_packets, drops, tx_bytes, rx_bytes;
    uint64_t drop_peer, drop_dtls_input, drop_tx_queue, drop_frame, drop_ip, drop_tun_write;
    unsigned head, count;
    unsigned mtu_offer, peer_offer, mtu_selected;
    unsigned peer_arq;
    Arq *arq;
    uint64_t arq_nacks, arq_requests, arq_retransmits, arq_recovered, arq_duplicates;
    uint64_t arq_order_waits, arq_order_skips;
    uint64_t arq_delivery_count, arq_delivery_wait_sum, arq_delivery_wait_max;
    uint64_t arq_delivery_wait_bins[6];
    uint64_t arq_cache_overwritten, arq_cache_report_at;
    uint64_t arq_expired, arq_cache_miss, arq_limited;
    uint64_t arq_expired_ttl, arq_expired_window, arq_expired_remote, arq_cache_absent, arq_cache_ttl;
    uint64_t arq_deferred, arq_deferred_queued, arq_deferred_expired, arq_defer_wait_max;
    uint64_t arq_defer_wait_sum, arq_defer_wait_bins[6];
    uint64_t arq_cooldown_skip, arq_queue_skip, arq_retry_skip;
    struct { size_t len; uint64_t expires; int retry; unsigned char bytes[XT_HEADER + 2 + XT_MTU_MAX]; } queue[XT_QUEUE];
    uint64_t session_retry_at;
    int active, routes, failed, probe_ok, pong;
};
static void arq_log(Tunnel *t, const char *event, const char *format, ...) {
    if (!t->cfg->arq_log) return;
    printf("ARQ_EVENT unix=%lld mono_ms=%llu side=%s session=%llu event=%s ",
           (long long)time(NULL), (unsigned long long)t->now,
           t->cfg->server ? "server" : "client", (unsigned long long)t->born, event);
    va_list args; va_start(args, format); vprintf(format, args); va_end(args);
    putchar('\n'); fflush(stdout);
}
static void arq_log_batch(Tunnel *t, const char *event, const uint16_t *seqs, unsigned count) {
    if (!t->cfg->arq_log) return;
    char list[16*6+1]; size_t used=0;
    unsigned shown=count<16 ? count : 16;
    list[0]=0;
    for (unsigned i=0; i<shown; ++i)
        used+=(size_t)snprintf(list+used, sizeof(list)-used, "%s%u", i ? "," : "", seqs[i]);
    arq_log(t,event,"count=%u seqs=%s omitted=%u missing=%u", count,list,count-shown,t->arq->missing);
}
static void arq_timer_cancel(Tunnel *t, const char *reason) {
    Arq *a=t->arq;
    if (a->timer) arq_log(t,"timer_cancel","reason=%s missing=%u",reason,a->missing);
    a->timer=0; a->timer_logged=0; a->schedule_dirty=0;
}
static unsigned arq_cooldown(const Arq *a) {
    if (!a->srtt) return ARQ_RESEND_GAP;
    unsigned rtt=a->srtt>a->last_rtt ? a->srtt : a->last_rtt;
    unsigned delay=rtt+rtt/2;
    return delay<20 ? 20 : delay>500 ? 500 : delay;
}
/* Snapshot retry tuning when a gap is created. Later RTT samples must never
 * postpone existing deadlines. First feedback is immediate with or without RTT. */
static unsigned arq_reorder_grace(const Arq *a) {
    (void)a;
    return ARQ_REORDER;
}
static unsigned arq_initial_feedback(const Arq *a) {
    if (!ARQ_ADAPTIVE_FEEDBACK || !a->srtt) return ARQ_INITIAL;
    unsigned delay=arq_cooldown(a);
    return delay>ARQ_BACKOFF_MAX ? ARQ_BACKOFF_MAX : delay;
}
static unsigned arq_next_feedback_delay(unsigned delay) {
    if (delay==20) return 50;
    if (delay==50) return 100;
    return delay>=ARQ_BACKOFF_MAX/2 ? ARQ_BACKOFF_MAX : delay*2;
}
static void arq_pong(Tunnel *t, uint64_t token) {
    Arq *a=t->arq;
    if (!a || !a->ping_wait || token!=a->ping_token || t->now<a->ping_sent) return;
    a->ping_wait=0;
    uint64_t elapsed=t->now-a->ping_sent;
    if (elapsed>5000) return;
    unsigned sample=elapsed ? (unsigned)elapsed : 1;
    a->last_rtt=sample; a->srtt=a->srtt ? (7*a->srtt+sample+4)/8 : sample;
    arq_log(t,"rtt_sample","sample_ms=%u srtt_ms=%u cooldown_ms=%u reorder_grace_ms=%u initial_feedback_ms=%u",sample,a->srtt,arq_cooldown(a),arq_reorder_grace(a),arq_initial_feedback(a));
}
static void arq_defer_clear(Tunnel *t, ArqTx *c, const char *reason) {
    if (!c->wanted) return;
    c->wanted=0; --t->arq->pending;
    if (reason) {
        ++t->arq_deferred_expired;
        arq_log(t,"repair_defer_drop","seq=%u reason=%s wait_ms=%llu",(uint16_t)c->seq,reason,
                (unsigned long long)(t->now-c->wanted_at));
    }
    c->wait_reason=0;
}
/* Each missing sequence owns its grace/backoff deadline. This single cached
 * minimum drives the event loop; no scan is needed on the gap-free path. */
static void arq_timer_update(Tunnel *t) {
    Arq *a=t->arq; uint64_t due=UINT64_MAX, first_due=UINT64_MAX; unsigned expired=0;
    for (unsigned i=0; i<ARQ_WINDOW; ++i) {
        ArqRx *r=&a->rx[i];
        if (!r->seq || r->received || r->expired) continue;
        if (t->now-r->born >= ARQ_CACHE_TTL) {
            r->expired=1; --a->missing; ++t->arq_expired; ++t->arq_expired_ttl; ++expired; continue;
        }
        uint64_t next=r->feedback_due < r->born+ARQ_CACHE_TTL ? r->feedback_due : r->born+ARQ_CACHE_TTL;
        if (next<due) due=next;
        if (!r->requested && next<first_due) first_due=next;
    }
    a->schedule_dirty=0;
    if (expired) arq_log(t,"gap_expired","reason=ttl count=%u missing=%u",expired,a->missing);
    if (!a->missing) { arq_timer_cancel(t,expired ? "expired" : "no_gaps"); return; }
    if (a->last_feedback && due<a->last_feedback+ARQ_FEEDBACK_GAP) due=a->last_feedback+ARQ_FEEDBACK_GAP;
    /* Fresh gaps bypass inter-feedback spacing; repeated requests retain it. */
    if (first_due<due) due=first_due;
    if (!a->timer || a->nack_due!=due) {
        arq_log(t,a->timer ? "timer_arm" : "timer_start",
                "delay_ms=%llu due_ms=%llu missing=%u",
                (unsigned long long)(due>t->now ? due-t->now : 0),(unsigned long long)due,a->missing);
        a->timer_logged=0;
    }
    a->timer=1; a->nack_due=due;
}
/* A shared socket must stay watched while any session needs a retry. */
static int writable_interest(Tunnel *t, int blocked) {
    Listener *l = t->listener;
    if (!l) return xudp_wait_writable(t->udp, blocked);
    if (t->blocked != blocked) {
        if (blocked) ++l->blocked;
        else --l->blocked;
        t->blocked = blocked;
    }
    return xudp_wait_writable(t->udp, l->blocked != 0);
}

static int dtls_send(void *p, const unsigned char *data, size_t n) {
    Tunnel *t = p; int error;
    int rc = xudp_sendto(t->udp, data, n, &t->peer, &error);
    if (writable_interest(t, rc == XUDP_WOULD_BLOCK) != XUDP_OK) return XDTLS_ERROR;
    return rc == XUDP_OK ? (int)n : rc == XUDP_WOULD_BLOCK ? XDTLS_AGAIN : XDTLS_ERROR;
}
static int new_session(Tunnel *t) {
    char error[256], id[96];
    snprintf(id, sizeof(id), "%s:%u", t->peer.ip, t->peer.port);
    xDtlsConfig cfg = {0}; cfg.server = t->cfg->server; cfg.psk = t->cfg->key;
    cfg.identity = t->cfg->identity; cfg.transport_id = id; cfg.transport_id_len = strlen(id);
    cfg.send = dtls_send; cfg.userdata = t; cfg.now_ms = t->now;
    t->dtls = xdtls_create(&cfg, error);
    if (!t->dtls) {
        fprintf(stderr, "DTLS initialization failed: %s\n", *error ? error : "out of memory");
        t->session_retry_at = t->now + 1000;
        return 0;
    }
    t->born = t->last_rx = t->last_tx = t->now;
    t->last_ready = t->last_ping = 0; t->records = 0;
    return 1;
}
static void udp_receive(xUdp *u, const char *data, size_t n, const xUdpAddress *from, void *p) {
    Tunnel *t = p; (void)u;
    Listener *l = t->listener;
    if (l) {
        Tunnel *slot = NULL;
        for (unsigned i = 0; i < l->count; ++i) {
            Tunnel *candidate = &l->slots[i];
            if (!candidate->dtls) {
                if (!slot && candidate->session_retry_at <= t->now) slot = candidate;
            } else if (from->port == candidate->peer.port && !strcmp(from->ip, candidate->peer.ip)) {
                slot = candidate;
                break;
            }
        }
        if (!slot) { ++t->drops; ++t->drop_peer; return; }
        t = slot;
    }
    if (!t->dtls) {
        if (!t->cfg->server || n < 13 || (unsigned char)data[0] != 22 ||
            (unsigned char)data[1] != 0xfe || ((unsigned char)data[2] != 0xff && (unsigned char)data[2] != 0xfd)) return;
        t->peer = *from;
        uint32_t outer;
        if (!xt_parse_ip(from->ip, &outer) || xt_allowed(l ? l->config : t->cfg, outer)) {
            ++t->drops; ++t->drop_peer; return;
        }
        if (t->now < t->session_retry_at || !new_session(t)) return;
    }
    if (from->port != t->peer.port || strcmp(from->ip, t->peer.ip)) { ++t->drops; ++t->drop_peer; return; }
    if (xdtls_feed(t->dtls, data, n)) { ++t->drops; ++t->drop_dtls_input; }
    /* Stop this receive pass as soon as the downstream queue is full. */
    if (!l && !xdtls_input_space(t->dtls)) xudp_pause_read(t->udp);
}
static void udp_error(xUdp *u, int error, bool fatal, void *p) {
    (void)u;
    if (fatal) { fprintf(stderr, "fatal UDP error: %d\n", error); ((Tunnel *)p)->failed = 1; }
}
static int enqueue(Tunnel *t, unsigned type, const void *data, size_t n) {
    int original = type == DATA && t->arq;
    int is_data = type == DATA || type == ARQ_DATA;
    /* Reserve four slots for control. All buffers have fixed byte bounds. */
    if (n > (type == ARQ_DATA ? XT_MTU_MAX+2 : XT_MTU_MAX) || (type == DATA && n > t->cfg->mtu) ||
        t->count >= (is_data ? XT_QUEUE-4 : XT_QUEUE)) { ++t->drops; ++t->drop_tx_queue; return 0; }
    /* Real sessions renew after 2^24 records; also guard synthetic/long-lived
     * callers so full logical IDs never wrap inside one authenticated session. */
    if (original && t->arq->next>=UINT32_MAX-1) { t->records=1u<<24; return 0; }
    unsigned tail = (t->head + t->count) % XT_QUEUE;
    unsigned char *p = t->queue[tail].bytes;
    p[0] = 1; p[1] = (unsigned char)(original ? ARQ_DATA : type); p[2] = p[3] = 0;
    put32(p+4, (uint32_t)n + (original ? 2 : 0));
    if (original) put16(p+8, (uint16_t)++t->arq->next);
    if (n) memcpy(p+8+(original ? 2 : 0), data, n);
    t->queue[tail].len = XT_HEADER + n + (original ? 2 : 0);
    t->queue[tail].retry = 0; t->queue[tail].expires = 0;
    ++t->count; return 1;
}
static void queue_ready(Tunnel *t) {
    unsigned char p[16] = {0}; put32(p, t->cfg->address); put32(p+4, t->cfg->peer_address);
    p[8] = t->mtu_offer >> 8; p[9] = t->mtu_offer & 255;
    p[10] = t->mtu_selected >> 8; p[11] = t->mtu_selected & 255;
    p[12] = 1; /* MTU negotiation version; selected=0 until peer offer arrives */
    p[13] = (unsigned char)t->cfg->arq;
    p[14] = (unsigned char)(t->cfg->arq && t->peer_arq);
    if (enqueue(t, READY, p, sizeof(p))) t->last_ready = t->now;
}
/* Packed feedback: mode byte, then either 16-bit IDs, or start/count and
 * optional bitmap. Bit i (LSB first) requests (start+i) modulo 65536.
 * Zero bits never acknowledge receipt. Legacy NACKs remain decode-only. */
static unsigned arq_nack_decode(unsigned type, const unsigned char *p, size_t n, uint16_t *ids) {
    if (!n || n>ARQ_NACK_BYTES) return 0;
    if (type==ARQ_NACK) {
        if (n%2) return 0;
        for (unsigned i=0; i<n/2; ++i) ids[i]=be16(p+2*i);
        return (unsigned)n/2;
    }
    unsigned mode=*p++; --n;
    if (mode==ARQ_IDS) {
        if (!n || n%2) return 0;
        for (unsigned i=0; i<n/2; ++i) ids[i]=be16(p+2*i);
        return (unsigned)n/2;
    }
    if ((mode!=ARQ_RANGE && mode!=ARQ_BITMAP) || n<4) return 0;
    uint16_t start=be16(p); unsigned span=be16(p+2), count=0;
    if (!span || span>ARQ_WINDOW) return 0;
    if (mode==ARQ_RANGE) {
        if (n!=4) return 0;
    } else {
        if (n!=4+(span+7)/8) return 0;
        if (span%8 && (p[n-1] >> (span%8))) return 0;
    }
    for (unsigned i=0; i<span; ++i)
        if (mode==ARQ_RANGE || (p[4+i/8] & (1u<<(i%8)))) ids[count++]=(uint16_t)(start+i);
    return count;
}
static unsigned arq_nack_encode(const uint16_t *ids, unsigned count, unsigned char *out) {
    if (!count) return 0;
    unsigned span=(uint16_t)(ids[count-1]-ids[0])+1u;
    unsigned list=1+2*count, bitmap=5+(span+7)/8;
    /* A full-window bitmap plus its header is slightly over the byte cap.
     * Leave its tail for the next feedback; per-gap backoff prevents starvation. */
    if (count!=span && list>ARQ_NACK_BYTES && bitmap>ARQ_NACK_BYTES) {
        while ((uint16_t)(ids[count-1]-ids[0]) >= (ARQ_NACK_BYTES-5)*8) --count;
        span=(uint16_t)(ids[count-1]-ids[0])+1u;
        list=1+2*count; bitmap=5+(span+7)/8;
    }
    if (list<=5 || (count!=span && list<=bitmap)) {
        out[0]=ARQ_IDS;
        for (unsigned i=0; i<count; ++i) put16(out+1+2*i,ids[i]);
        return list;
    }
    out[0]=(unsigned char)(count==span ? ARQ_RANGE : ARQ_BITMAP);
    put16(out+1,ids[0]); put16(out+3,(uint16_t)span);
    if (count==span) return 5;
    memset(out+5,0,bitmap-5);
    for (unsigned i=0; i<count; ++i) {
        unsigned offset=(uint16_t)(ids[i]-ids[0]);
        out[5+offset/8] |= (unsigned char)(1u<<(offset%8));
    }
    return bitmap;
}
static unsigned arq_feedback(Tunnel *t, unsigned char *out) {
    Arq *a=t->arq; unsigned count=0; uint32_t first=UINT32_MAX;
    uint16_t ids[ARQ_WINDOW];
    arq_timer_update(t);
    if (!a->timer || t->now<a->nack_due) return 0;
    for (unsigned i=0; i<ARQ_WINDOW; ++i) {
        ArqRx *r=&a->rx[i];
        if (r->seq && !r->received && !r->expired && t->now>=r->feedback_due && r->seq<first) first=r->seq;
    }
    if (first==UINT32_MAX) return 0;
    /* Sort by full logical sequence, never by the wrapped wire ID. */
    for (unsigned i=0; i<ARQ_WINDOW && first+i<=a->high; ++i) {
        ArqRx *r=&a->rx[(first+i)%ARQ_WINDOW];
        if (r->seq==first+i && !r->received && !r->expired && t->now>=r->feedback_due)
            ids[count++]=(uint16_t)r->seq;
    }
    return arq_nack_encode(ids,count,out);
}
static void arq_feedback_sent(Tunnel *t, const unsigned char *p, size_t n) {
    Arq *a=t->arq; ++t->arq_nacks;
    uint16_t ids[ARQ_WINDOW];
    unsigned count=arq_nack_decode(ARQ_NACK_PACKED,p,n,ids);
    arq_log_batch(t,"nack_sent",ids,count);
    arq_log(t,"nack_encoding","mode=%u bytes=%zu count=%u",p[0],n,count);
    for (unsigned j=0; j<count; ++j) {
        uint16_t seq = ids[j]; ArqRx *r = &a->rx[seq%ARQ_WINDOW];
        if (r->seq && (uint16_t)r->seq == seq && !r->received && !r->expired) {
            r->requested=1; r->feedback_due=t->now+r->delay;
            r->delay=arq_next_feedback_delay(r->delay);
        }
        a->cursor=(seq+1u)%ARQ_WINDOW;
    }
    a->last_feedback=t->now;
    arq_timer_update(t);
}
static void arq_pop(Tunnel *t) {
    t->head = (t->head+1)%XT_QUEUE; --t->count;
}
/* Repairs overtake unsent DATA, preserving FIFO and pending DTLS writes. */
static void arq_prioritize_repair(Tunnel *t) {
    if (!t->arq || t->count<2 || t->queue[t->head].retry ||
        t->queue[t->head].bytes[1]!=ARQ_DATA || xdtls_write_pending(t->dtls)) return;
    for (unsigned i=1; i<t->count; ++i) {
        unsigned index=(t->head+i)%XT_QUEUE;
        if (!t->queue[index].retry) continue;
        unsigned char saved[sizeof(t->queue[0])];
        memcpy(saved,&t->queue[index],sizeof(saved));
        for (unsigned j=i; j; --j)
            memcpy(&t->queue[(t->head+j)%XT_QUEUE],
                   &t->queue[(t->head+j-1)%XT_QUEUE],sizeof(saved));
        memcpy(&t->queue[t->head],saved,sizeof(saved));
        return;
    }
}
/* Only a contiguous unavailable prefix can be advertised. A live cache
 * entry stops advancement even if later entries have already been cleared. */
static uint32_t arq_unavailable(Tunnel *t) {
    Arq *a=t->arq;
    uint32_t cutoff=a->unavailable;
    if (a->sent>ARQ_WINDOW && cutoff<a->sent-ARQ_WINDOW) cutoff=a->sent-ARQ_WINDOW;
    while (cutoff<a->sent) {
        uint32_t next=cutoff+1; ArqTx *c=&a->tx[next%ARQ_WINDOW];
        if (c->seq==next && c->len && t->now-c->born<ARQ_CACHE_TTL) break;
        cutoff=next;
    }
    return a->unavailable=cutoff;
}
static int arq_mark_active(Tunnel *t) {
    Arq *a=t->arq;
    /* Repeat the final expiry boundary after the last original has expired,
     * including idle sessions and lost final MARKs. */
    return (a->sent && t->now-a->last_data<2*ARQ_CACHE_TTL) ||
           (a->high && t->now-a->last_rx_data<ARQ_CACHE_TTL);
}
static int flush(Tunnel *t, unsigned budget) {
    for (unsigned i = 0; i < budget && t->count; ++i) {
        arq_prioritize_repair(t);
        unsigned head = t->head; size_t n = t->queue[head].len;
        unsigned char *p = t->queue[head].bytes;
        /* Refresh/cancel queued feedback only before a DTLS write starts.
         * WANT_WRITE requires an immutable retry of the exact same message. */
        if (p[1] == ARQ_NACK_PACKED && !xdtls_write_pending(t->dtls)) {
            unsigned count = arq_feedback(t, p+XT_HEADER);
            if (!count) {
                arq_log(t,"nack_cancel","reason=no_due_gaps");
                t->arq->nack_queued=0; arq_pop(t); continue;
            }
            put32(p+4, count); n = t->queue[head].len = XT_HEADER+count;
        }
        if (p[1] == ARQ_MARK_STATE && !xdtls_write_pending(t->dtls)) {
            if (!arq_mark_active(t)) { t->arq->mark_queued=0; arq_pop(t); continue; }
            put32(p+XT_HEADER,t->arq->sent);
            put32(p+XT_HEADER+4,t->arq->received_through);
            put32(p+XT_HEADER+8,arq_unavailable(t));
            unsigned feedback=arq_feedback(t,p+XT_HEADER+12);
            put32(p+4,12+feedback); n=t->queue[head].len=XT_HEADER+12+feedback;
        }
        if (t->queue[head].retry && (t->now >= t->queue[head].expires ||
            (t->arq->tx[be16(p+XT_HEADER)%ARQ_WINDOW].seq &&
             t->arq->tx[be16(p+XT_HEADER)%ARQ_WINDOW].seq <= t->arq->peer_received)) && !xdtls_write_pending(t->dtls)) {
            uint16_t seq = be16(p+XT_HEADER);
            ArqTx *cached = &t->arq->tx[seq % ARQ_WINDOW];
            if ((uint16_t)cached->seq == seq) cached->queued = 0;
            arq_log(t,"repair_drop","seq=%u reason=%s late_ms=%llu",seq,
                    t->now >= t->queue[head].expires ? "expired" : "acked",
                    (unsigned long long)(t->now >= t->queue[head].expires ? t->now-t->queue[head].expires : 0));
            arq_pop(t); continue;
        }
        int rc = xdtls_write(t->dtls, t->queue[head].bytes, n);
        if (rc == XDTLS_AGAIN) return 1;
        if (rc != (int)n) return 0;
        if (t->queue[head].bytes[1] == DATA) { ++t->tx_packets; t->tx_bytes += n-XT_HEADER; }
        if (t->queue[head].bytes[1] == ARQ_DATA) {
            Arq *a = t->arq;
            uint16_t seq = be16(p+XT_HEADER);
            ArqTx *cached = &a->tx[seq % ARQ_WINDOW];
            if (t->queue[head].retry) {
                ++t->arq_retransmits;
                if ((uint16_t)cached->seq == seq) { cached->queued = 0; ++cached->retries; cached->retry_at = t->now+arq_cooldown(a); }
                arq_log(t,"repair_sent","seq=%u retry=%u age_ms=%llu bytes=%zu",seq,cached->retries,
                        (unsigned long long)(t->now-cached->born),n);
            } else {
                ++t->tx_packets; t->tx_bytes += n-XT_HEADER-2;
                if (!a->sent) a->last_mark = t->now;
                arq_defer_clear(t,cached,"cache_evicted");
                ++a->sent; cached->seq = a->sent; cached->born = t->now; cached->retry_at = 0;
                cached->retries = cached->queued = 0; cached->len = n-XT_HEADER;
                memcpy(cached->bytes, t->queue[head].bytes+XT_HEADER, cached->len);
                a->last_data = t->now;
            }
        }
        if (p[1] == ARQ_NACK_PACKED) {
            t->arq->nack_queued=0;
            arq_feedback_sent(t,p+XT_HEADER,n-XT_HEADER);
        }
        if (p[1] == ARQ_MARK_STATE) {
            if (n>XT_HEADER+12) arq_feedback_sent(t,p+XT_HEADER+12,n-XT_HEADER-12);
            arq_log(t,"mark_sent","seq=%u received_through=%u unavailable_through=%u",be32(p+XT_HEADER),be32(p+XT_HEADER+4),be32(p+XT_HEADER+8));
            t->arq->mark_queued=0; t->arq->last_mark=t->now;
        }
        if (p[1] == PING && t->arq) {
            t->arq->ping_token=(uint64_t)be32(p+XT_HEADER)<<32 | be32(p+XT_HEADER+4);
            t->arq->ping_sent=t->now; t->arq->ping_wait=1;
        }
        ++t->records; t->last_tx = t->now;
        arq_pop(t);
    }
    return 1;
}
/* Time from receipt to successful TUN delivery, including ordering and
 * local adapter backpressure. Late repairs delivered immediately count as zero. */
static void arq_delivery_stats(Tunnel *t, const ArqRx *r) {
    uint64_t wait=t->now-r->received_at;
    ++t->arq_delivery_count; t->arq_delivery_wait_sum+=wait;
    if (wait>t->arq_delivery_wait_max) t->arq_delivery_wait_max=wait;
    unsigned bin=wait==0 ? 0 : wait<=10 ? 1 : wait<=50 ? 2 : wait<=100 ? 3 : wait<=250 ? 4 : 5;
    ++t->arq_delivery_wait_bins[bin];
}
/* Ordering patience is shorter than repair retention. Passing a gap releases
 * later IP packets but leaves the gap eligible for late repair and receipt ACK. */
static int arq_drain(Tunnel *t, uint32_t through) {
    Arq *a = t->arq;
    if (!a || !t->dev) return 1;
    while (a->delivered < a->high) {
        uint32_t seq = a->delivered + 1;
        ArqRx *r = &a->rx[seq % ARQ_WINDOW];
        if (r->seq != seq) {
            fprintf(stderr, "ARQ window mismatch: expected=%u actual=%u\n", seq, r->seq);
            return 0;
        }
        int forced = seq <= through;
        if (!r->received) {
            if (!forced && !r->expired && t->now-r->born < ARQ_ORDER_WAIT) break;
            if (!r->expired && (forced || t->now-r->born >= ARQ_CACHE_TTL)) {
                r->expired = 1; --a->missing; ++t->arq_expired;
                if (forced) ++t->arq_expired_window; else ++t->arq_expired_ttl;
                a->schedule_dirty = 1;
            }
            ++t->arq_order_skips;
            arq_log(t,"order_skip","seq=%u reason=%s",(uint16_t)seq,forced ? "window" : seq<=a->peer_unavailable ? "remote" : r->expired ? "ttl" : "order_timeout");
        } else if (r->len) {
            if (xt_device_write(t->dev, r->bytes, r->len) <= 0) {
                if (!forced && t->now-r->born < ARQ_CACHE_TTL) break;
                ++t->drops; ++t->drop_tun_write;
            } else { ++t->rx_packets; t->rx_bytes += r->len; arq_delivery_stats(t,r); }
            r->len = 0; --a->buffered;
        }
        a->delivered = seq;
    }
    return 1;
}
static int arq_expire_remote(Tunnel *t, uint32_t cutoff) {
    Arq *a=t->arq;
    if (cutoff<=a->peer_unavailable || cutoff>a->high) return 1;
    a->peer_unavailable=cutoff;
    unsigned count=0;
    for (unsigned i=0; i<ARQ_WINDOW; ++i) {
        ArqRx *r=&a->rx[i];
        if (!r->seq || r->seq>cutoff || r->received || r->expired) continue;
        r->expired=1; --a->missing; ++t->arq_expired; ++t->arq_expired_remote; ++count;
    }
    a->schedule_dirty=1;
    arq_log(t,"remote_expired","unavailable_through=%u count=%u",cutoff,count);
    if (!arq_drain(t,0)) return 0;
    arq_timer_update(t);
    return 1;
}
static int arq_advance(Tunnel *t, uint16_t wire, uint32_t *logical, int watermark) {
    Arq *a = t->arq;
    unsigned delta = (uint16_t)(wire-(uint16_t)a->high);
    if (delta && delta < 32768) {
        /* Beyond the bounded window we cannot repair/interpret a blackout
         * safely. A new DTLS session resets both directions and rejects old data. */
        if (delta >= ARQ_WINDOW || a->high>=UINT32_MAX-delta) return -1;
        uint32_t seq = a->high+delta, previous=a->high;
        if (seq >= ARQ_WINDOW && !arq_drain(t, seq-ARQ_WINDOW)) return -1;
        unsigned evicted=0;
        for (uint32_t i = a->high+1; i <= seq; ++i) {
            ArqRx *r = &a->rx[i % ARQ_WINDOW];
            if (r->seq && !r->received && !r->expired) { --a->missing; ++t->arq_expired; ++t->arq_expired_window; ++evicted; }
            *r = (ArqRx){.seq=i, .born=t->now, .feedback_due=t->now+arq_reorder_grace(a),
                         .delay=arq_initial_feedback(a), .gap=watermark || i<seq}; ++a->missing;
        }
        a->high = seq;
        a->schedule_dirty=1;
        if (evicted) arq_log(t,"gap_expired","reason=window_evicted count=%u missing=%u",evicted,a->missing);
        unsigned gaps=delta-(watermark ? 0 : 1);
        if (gaps) arq_log(t,"gap_detect","trigger=%s first=%u last=%u count=%u logical_first=%u",
                          watermark ? "watermark" : "data",(uint16_t)(previous+1),
                          (uint16_t)(previous+gaps),gaps,previous+1);
        *logical=seq; return 1;
    }
    unsigned back = (uint16_t)((uint16_t)a->high-wire);
    if (back >= ARQ_WINDOW) return -1;
    if (back >= a->high) return 0;
    *logical=a->high-back;
    return a->rx[*logical%ARQ_WINDOW].seq == *logical;
}
static int arq_receive(Tunnel *t, uint16_t wire, int delivered) {
    uint32_t seq; int rc = arq_advance(t, wire, &seq, 0);
    if (rc <= 0) return rc;
    ArqRx *r = &t->arq->rx[seq % ARQ_WINDOW];
    if (seq <= t->arq->delivered && r->expired) { ++t->arq_duplicates; return 0; }
    if (r->received) { ++t->arq_duplicates; arq_log(t,"duplicate","seq=%u logical_seq=%u",wire,seq); return 0; }
    if (delivered) {
        if (r->requested) ++t->arq_recovered; /* gap filled, possibly by a late original */
        r->received = 1; r->received_at=t->now;
        while (t->arq->received_through < t->arq->high) {
            uint32_t next=t->arq->received_through+1;
            ArqRx *contiguous=&t->arq->rx[next%ARQ_WINDOW];
            if (contiguous->seq!=next || !contiguous->received) break;
            t->arq->received_through=next;
        }
        if (!r->expired) --t->arq->missing;
        t->arq->schedule_dirty=1;
        if (r->gap || r->requested) arq_log(t,"gap_filled","seq=%u logical_seq=%u requested=%d age_ms=%llu missing=%u",
                                          wire,seq,r->requested,(unsigned long long)(t->now-r->born),t->arq->missing);
        if (!t->arq->missing) arq_timer_cancel(t,"gap_filled");
    }
    return 1;
}
static int arq_store_packet(Tunnel *t, uint16_t wire, const void *ip, size_t len) {
    int accepted = arq_receive(t, wire, 0);
    if (accepted <= 0) return accepted;
    uint32_t seq = t->arq->high - (uint16_t)((uint16_t)t->arq->high-wire);
    ArqRx *r = &t->arq->rx[seq % ARQ_WINDOW];
    if (seq <= t->arq->delivered) {
        /* Ordering already moved on. Late repairs remain useful to inner flows.
         * Do not ACK a failed local write: leave the gap eligible for retry. */
        if (t->now-r->born >= ARQ_CACHE_TTL) return 0;
        if (xt_device_write(t->dev,ip,len)<=0) {
            arq_log(t,"delivery_failed","seq=%u reason=late_tun_write",wire);
            return 0;
        }
        arq_receive(t,wire,1);
        ++t->rx_packets; t->rx_bytes+=len; arq_delivery_stats(t,r);
        arq_log(t,"late_delivered","seq=%u logical_seq=%u age_ms=%llu",wire,seq,
                (unsigned long long)(t->now-r->born));
        return 1;
    }
    memcpy(r->bytes, ip, len); r->len = len;
    ++t->arq->buffered;
    if (seq != t->arq->delivered+1) ++t->arq_order_waits;
    /* Buffered packets are received, even while delivery waits for a gap. */
    arq_receive(t, wire, 1);
    return arq_drain(t, 0) ? 1 : -1;
}
/* Only retain unserved requests blocked by local resources. A NACK inside
 * repair cooldown can predate receipt of the previous repair: retaining that
 * NACK would cause an unnecessary second repair without positive ACKs. */
static void arq_try_repair(Tunnel *t, ArqTx *c, int from_nack) {
    uint16_t seq=(uint16_t)c->seq;
    if (t->now-c->born>=ARQ_CACHE_TTL) { arq_defer_clear(t,c,"ttl"); return; }
    if (c->queued || c->retries>=ARQ_REPAIR_LIMIT || t->now<c->retry_at) return;
    size_t cost = XT_HEADER+c->len;
    unsigned reason=t->count>=XT_QUEUE-4 ? 1 : 0;
    if (reason) {
        if (from_nack) {
            ++t->arq_queue_skip;
        }
        if (!c->wanted) {
            c->wanted=1; c->wanted_at=t->now; ++t->arq->pending; ++t->arq_deferred;
        }
        if (c->wait_reason!=reason) arq_log(t,"repair_deferred","seq=%u reason=queue_full queue=%u",seq,t->count);
        c->wait_reason=reason; return;
    }
    unsigned tail = (t->head+t->count) % XT_QUEUE;
    if (!enqueue(t, ARQ_DATA, c->bytes, c->len)) return;
    t->queue[tail].retry = 1; t->queue[tail].expires = c->born+ARQ_CACHE_TTL;
    uint64_t wait=c->wanted ? t->now-c->wanted_at : 0;
    if (c->wanted) {
        ++t->arq_deferred_queued;
        if (wait>t->arq_defer_wait_max) t->arq_defer_wait_max=wait;
        t->arq_defer_wait_sum+=wait;
        unsigned bin=wait<=10 ? 0 : wait<=50 ? 1 : wait<=100 ? 2 : wait<=250 ? 3 : wait<=500 ? 4 : 5;
        ++t->arq_defer_wait_bins[bin];
        arq_defer_clear(t,c,NULL);
    }
    c->queued = 1;
    arq_log(t,"repair_queued","seq=%u retry=%u bytes=%zu wait_ms=%llu",seq,c->retries+1,cost,(unsigned long long)wait);
}
static void arq_ack(Tunnel *t, uint32_t ack) {
    Arq *a=t->arq;
    if (ack<=a->peer_received || ack>a->sent) return;
    a->peer_received=ack;
    for (unsigned i=0; i<ARQ_WINDOW; ++i) {
        ArqTx *c=&a->tx[i];
        if (!c->seq || c->seq>ack) continue;
        arq_defer_clear(t,c,NULL);
        /* Keep sequence identity until queued/in-flight writes finish. */
        c->len=0;
    }
    arq_log(t,"ack_received","received_through=%u",ack);
}
static void arq_request(Tunnel *t, uint16_t seq) {
    unsigned back=(uint16_t)((uint16_t)t->arq->sent-seq);
    if (back<32768 && t->arq->sent>=back && t->arq->sent-back<=t->arq->peer_received) return;
    ArqTx *c=&t->arq->tx[seq%ARQ_WINDOW];
    if (!c->seq || (uint16_t)c->seq!=seq || t->now-c->born>=ARQ_CACHE_TTL) {
        int absent=!c->seq || (uint16_t)c->seq!=seq;
        ++t->arq_cache_miss;
        if (absent) ++t->arq_cache_absent; else ++t->arq_cache_ttl;
        unsigned back=(uint16_t)((uint16_t)t->arq->sent-seq);
        uint32_t requested=t->arq->sent>=back ? t->arq->sent-back : 0;
        int overwritten=back<32768 && requested && c->seq>requested && (uint16_t)c->seq!=seq;
        if (overwritten) {
            ++t->arq_cache_overwritten;
            /* Rare failure evidence remains visible without per-packet tracing.
             * Bound synchronous output to one report per second per tunnel. */
            if (t->arq_cache_overwritten==1 || t->now-t->arq_cache_report_at>=1000) {
                printf("ARQ_CACHE_MISS side=%s reason=overwritten requested_seq=%u requested_logical=%u "
                       "cached_seq=%u cached_logical=%u newest_logical=%u behind=%u window=%u overwritten_total=%llu\n",
                       t->cfg->server ? "server" : "client",seq,requested,(uint16_t)c->seq,c->seq,
                       t->arq->sent,back,ARQ_WINDOW,(unsigned long long)t->arq_cache_overwritten);
                fflush(stdout); t->arq_cache_report_at=t->now;
            }
        }
        arq_log(t,"repair_skip","seq=%u reason=%s",seq,absent ? "cache_absent" : "cache_expired"); return;
    }
    if (c->queued || c->retries>=ARQ_REPAIR_LIMIT || t->now<c->retry_at) {
        if (!c->queued) {
            if (c->retries>=ARQ_REPAIR_LIMIT) ++t->arq_retry_skip; else ++t->arq_cooldown_skip;
        }
        arq_log(t,"repair_skip","seq=%u reason=%s",seq,c->queued ? "already_queued" : c->retries>=ARQ_REPAIR_LIMIT ? "retry_limit" : "cooldown"); return;
    }
    arq_try_repair(t,c,1);
}
static void arq_retry_deferred(Tunnel *t) {
    Arq *a=t->arq;
    if (!a->pending) return;
    unsigned start=a->repair_cursor;
    for (unsigned i=0; i<ARQ_WINDOW && a->pending; ++i) {
        unsigned index=(start+i)%ARQ_WINDOW;
        if (a->tx[index].wanted) arq_try_repair(t,&a->tx[index],0);
        a->repair_cursor=(index+1)%ARQ_WINDOW;
    }
}
/* Only payload traffic keeps fast sampling active; PING/PONG and MARK must
 * not keep an otherwise idle tunnel in the fast sampling mode. */
static void ping_tick(Tunnel *t) {
    if (!t->active) return;
    unsigned interval=t->cfg->probe ? 1000u : 20000u;
    if (t->arq && !t->cfg->probe) {
        uint64_t activity=t->arq->last_data>t->arq->last_rx_data ?
                          t->arq->last_data : t->arq->last_rx_data;
        if (activity && t->now-activity<5000u) interval=1000u;
    }
    if (t->last_ping && t->now-t->last_ping<interval) return;
    unsigned char stamp[8];
    put32(stamp,(uint32_t)(t->now>>32)); put32(stamp+4,(uint32_t)t->now);
    if (enqueue(t,PING,stamp,sizeof(stamp))) t->last_ping=t->now;
}
static int arq_tick(Tunnel *t) {
    Arq *a = t->arq;
    if (!a) return 1;
    if (!arq_drain(t, 0)) return 0;
    arq_retry_deferred(t);
    if ((a->sent || a->high) && !a->mark_queued &&
        arq_mark_active(t) &&
        t->now-a->last_mark >= ARQ_MARK_INTERVAL && t->count < XT_QUEUE-2) {
        unsigned char mark[12]={0};
        if (enqueue(t, ARQ_MARK_STATE, mark, sizeof(mark))) a->mark_queued=1;
    }
    if (!a->missing) { arq_timer_cancel(t,"no_gaps"); return 1; }
    if (!a->timer || a->schedule_dirty || t->now>=a->nack_due) arq_timer_update(t);
    if (!a->timer) return 1;
    if (t->now >= a->nack_due && !a->timer_logged) {
        arq_log(t,"timer_expire","due_ms=%llu late_ms=%llu missing=%u queue=%u",
                (unsigned long long)a->nack_due,(unsigned long long)(t->now-a->nack_due),a->missing,t->count);
        a->timer_logged=1;
    }
    if (a->nack_queued || t->now < a->nack_due || t->count >= XT_QUEUE-2) return 1;
    unsigned char placeholder[2] = {0};
    if (enqueue(t, ARQ_NACK_PACKED, placeholder, sizeof(placeholder))) {
        a->nack_queued=1;
    }
    return 1;
}
/* Only authenticated READY frames can claim an address. Narrow the
 * session's packet filter to that /32 in both directions. */
static int claim_peer(Tunnel *t, uint32_t ip) {
    Listener *l = t->listener;
    if (!l || t->peer_offer) return ip == t->cfg->peer_address;
    if (!xt_allowed(l->config, ip)) return 0;
    for (unsigned i = 0; i < l->count; ++i) {
        Tunnel *other = &l->slots[i];
        if (other->peer_offer && other->cfg->peer_address == ip) return 0;
    }
    t->cfg->peer_address = ip;
    t->cfg->routes[0] = (XtRoute){ip, UINT32_MAX, 32};
    t->cfg->route_count = 1;
    return 1;
}

static int receive_messages(Tunnel *t) {
    unsigned char p[2048];
    for (unsigned i = 0; i < 64; ++i) {
        int rc = xdtls_read(t->dtls, p, sizeof(p));
        if (rc == XDTLS_AGAIN) return 1;
        if (rc < XT_HEADER || p[0] != 1 || p[2] || p[3] || be32(p+4) != (unsigned)rc-XT_HEADER) {
            if (rc < 0) return 0;
            ++t->drops; ++t->drop_frame; continue;
        }
        size_t n = (size_t)rc-XT_HEADER;
        if (p[1] == READY) {
            if (n != 16 || !claim_peer(t, be32(p+8)) || be32(p+12) != t->cfg->address ||
                p[20] != 1 || p[21] > 1 || p[22] > 1 || p[23]) {
                fputs("peer tunnel parameters mismatch\n", stderr); return 0;
            }
            unsigned offer = (unsigned)p[16]<<8 | p[17];
            unsigned confirmed = (unsigned)p[18]<<8 | p[19];
            unsigned selected = offer < t->mtu_offer ? offer : t->mtu_offer;
            unsigned arq = t->cfg->arq && p[21];
            if (offer < XT_MTU || offer > XT_MTU_MAX ||
                (t->peer_offer && (offer != t->peer_offer || t->peer_arq != p[21])) ||
                (confirmed && (confirmed != selected || p[22] != arq)) || (!confirmed && p[22])) {
                fputs("peer MTU negotiation mismatch\n", stderr); return 0;
            }
            t->peer_offer = offer; t->mtu_selected = selected; t->peer_arq = p[21];
            t->last_rx = t->now;
            if (t->now - t->last_ready >= 500 || !t->active) queue_ready(t);
            if (!t->active && confirmed) {
                char error[256];
                if (arq) {
                    t->arq = calloc(1, sizeof(*t->arq));
                    if (!t->arq) {
                        fputs("ARQ allocation failed\n", stderr);
                        t->session_retry_at = t->now + 1000;
                        return 0;
                    }
                }
                if (!t->listener && !t->cfg->probe && !xt_device_set_mtu(t->dev, selected, error)) {
                    fprintf(stderr, "MTU: %s\n", error); t->failed = 1; return 0;
                }
                t->cfg->mtu = selected;
                int *installed = t->listener ? &t->listener->routes : &t->routes;
                if (!t->cfg->probe && !*installed) {
                    char error[256];
                    if (!xt_device_routes(t->dev, t->listener ? t->listener->config : t->cfg, error)) { fprintf(stderr, "routes: %s\n", error); t->failed = 1; return 0; }
                    *installed = 1;
                }
                t->active = 1;
                if (t->listener) {
                    uint32_t ip = t->cfg->peer_address;
                    printf("PEER slot=%u address=%u.%u.%u.%u\n",
                           (unsigned)(t - t->listener->slots), ip>>24, (ip>>16)&255, (ip>>8)&255, ip&255);
                }
                arq_log(t,"session_ready","enabled=%u mtu=%u",arq,selected);
                printf("READY %s mtu=%u local_offer=%u peer_offer=%u arq=%u\n", xdtls_suite(t->dtls),
                       selected, t->mtu_offer, t->peer_offer, arq); fflush(stdout);
            }
        } else if ((p[1] == DATA || p[1] == ARQ_DATA) && t->active && !t->cfg->probe) {
            int sequenced = p[1] == ARQ_DATA;
            if (sequenced != !!t->arq || (sequenced && n < 2)) {
                ++t->drops; ++t->drop_frame; continue;
            }
            unsigned char *ip = p+8+(sequenced ? 2 : 0);
            size_t ip_len = n-(sequenced ? 2 : 0);
            if (!xt_packet_valid(t->cfg, ip, ip_len, 1)) { ++t->drops; ++t->drop_ip; continue; }
            t->last_rx = t->now;
            if (sequenced) {
                t->arq->last_rx_data = t->now;
                int accepted = arq_store_packet(t, be16(p+8), ip, ip_len);
                if (accepted < 0) {
                    arq_log(t,"resync","trigger=data seq=%u high=%u",be16(p+8),(uint16_t)t->arq->high);
                    fputs("ARQ sequence outside receive window; resync\n", stderr); return 0;
                }
                continue;
            }
            if (xt_device_write(t->dev, ip, ip_len) > 0) {
                ++t->rx_packets; t->rx_bytes += ip_len;
                if (sequenced) arq_receive(t, be16(p+8), 1);
            }
            else {
                ++t->drops; ++t->drop_tun_write;
                if (sequenced) {
                    t->arq->rx[be16(p+8)%ARQ_WINDOW].gap=1;
                    arq_log(t,"delivery_failed","seq=%u reason=tun_write",be16(p+8));
                }
            }
        } else if ((p[1] == ARQ_NACK || p[1] == ARQ_NACK_PACKED) && t->active && t->arq) {
            uint16_t ids[ARQ_WINDOW];
            unsigned count=arq_nack_decode(p[1],p+8,n,ids);
            if (!count) { ++t->drops; ++t->drop_frame; continue; }
            t->last_rx = t->now;
            arq_log_batch(t,"nack_received",ids,count);
            for (unsigned j=0; j<count; ++j) { ++t->arq_requests; arq_request(t,ids[j]); }
        } else if (p[1]==ARQ_MARK_STATE && t->active && t->arq && n>=12 && n<=12+ARQ_NACK_BYTES) {
            uint32_t sent=be32(p+8), ack=be32(p+12), cutoff=be32(p+16);
            uint16_t ids[ARQ_WINDOW]; unsigned count=0;
            if (n>12) count=arq_nack_decode(ARQ_NACK_PACKED,p+20,n-12,ids);
            if ((n>12 && !count) || cutoff>sent || ack>t->arq->sent) {
                ++t->drops; ++t->drop_frame; continue;
            }
            if (sent>t->arq->high) {
                uint32_t logical;
                if (sent-t->arq->high>=ARQ_WINDOW || arq_advance(t,(uint16_t)sent,&logical,1)<0) {
                    arq_log(t,"resync","trigger=state_mark sent=%u high=%u",sent,t->arq->high);
                    return 0;
                }
            }
            t->last_rx=t->now;
            arq_ack(t,ack);
            if (!arq_expire_remote(t,cutoff)) return 0;
            if (count) {
                arq_log_batch(t,"nack_received",ids,count);
                for (unsigned j=0; j<count; ++j) { ++t->arq_requests; arq_request(t,ids[j]); }
            }
            arq_log(t,"mark_received","seq=%u high=%u unavailable_through=%u",sent,t->arq->high,cutoff);
        } else if (p[1] == ARQ_MARK && t->active && t->arq && (n == 2 || (n >= 6 && n <= 6+ARQ_NACK_BYTES))) {
            uint16_t ids[ARQ_WINDOW]; unsigned count=0;
            /* Validate the optional NACK before applying even the cumulative ACK. */
            if (n>6) {
                count=arq_nack_decode(ARQ_NACK_PACKED,p+14,n-6,ids);
                if (!count) { ++t->drops; ++t->drop_frame; continue; }
            }
            if (n>=6) arq_ack(t,be32(p+10));
            if (count) {
                arq_log_batch(t,"nack_received",ids,count);
                for (unsigned j=0; j<count; ++j) { ++t->arq_requests; arq_request(t,ids[j]); }
            }
            if (!be16(p+8) && !t->arq->high) { t->last_rx=t->now; continue; }
            uint32_t seq;
            t->last_rx = t->now;
            arq_log(t,"mark_received","seq=%u high=%u",be16(p+8),(uint16_t)t->arq->high);
            if (arq_advance(t, be16(p+8), &seq, 1) < 0) {
                arq_log(t,"resync","trigger=watermark seq=%u high=%u",be16(p+8),(uint16_t)t->arq->high);
                fputs("ARQ watermark outside receive window; resync\n", stderr); return 0;
            }
        } else if (p[1] == PING && t->active && n == 8) {
            t->last_rx = t->now; enqueue(t, PONG, p+8, n);
        } else if (p[1] == PONG && t->active && n == 8) {
            t->last_rx = t->now; t->pong = 1;
            arq_pong(t,(uint64_t)be32(p+8)<<32 | be32(p+12));
            if (t->cfg->probe) { puts("PROBE OK: authenticated bidirectional datagrams"); fflush(stdout); t->probe_ok = 1; }
        } else if (p[1] == CLOSE && !n) return 0;
        else { ++t->drops; ++t->drop_frame; }
    }
    return 1;
}
static void reset(Tunnel *t) {
    if (!t->cfg->server) t->session_retry_at = t->now + 1000;
    if (t->arq) {
        arq_timer_cancel(t,"session_clear");
        arq_log(t,"session_clear","missing=%u queued=%u",t->arq->missing,t->count);
    }
    xdtls_close(t->dtls); xdtls_destroy(t->dtls); t->dtls = NULL;
    /* Also cancel a wakeup armed by the best-effort close_notify. */
    (void)writable_interest(t, 0);
    t->count = t->head = 0; t->active = t->pong = 0;
    t->mtu_offer = t->peer_offer = t->mtu_selected = 0;
    t->peer_arq = 0; free(t->arq); t->arq = NULL;
    if (t->cfg->mtu != XT_MTU) {
        char error[256];
        if (t->dev && !xt_device_set_mtu(t->dev, XT_MTU, error)) {
            fprintf(stderr, "MTU reset: %s\n", error); t->failed = 1;
        }
        t->cfg->mtu = XT_MTU;
    }
}
static void print_arq_stats(Tunnel *t) {
    printf("ARQ_STATS enabled=%d nack_packets=%llu requested=%llu retransmits=%llu "
           "gap_filled=%llu duplicates=%llu expired=%llu cache_miss=%llu limited=%llu",
           t->arq != NULL, (unsigned long long)t->arq_nacks, (unsigned long long)t->arq_requests,
           (unsigned long long)t->arq_retransmits, (unsigned long long)t->arq_recovered,
           (unsigned long long)t->arq_duplicates, (unsigned long long)t->arq_expired,
           (unsigned long long)t->arq_cache_miss, (unsigned long long)t->arq_limited);
    printf(" expired_ttl=%llu expired_window=%llu cache_absent=%llu cache_expired=%llu "
           "deferred=%llu deferred_queued=%llu deferred_expired=%llu defer_wait_max_ms=%llu "
           "cooldown_skip=%llu queue_skip=%llu retry_limit_skip=%llu "
           "pending=%u rtt_ms=%u cooldown_ms=%u repair_budget_enabled=0",
           (unsigned long long)t->arq_expired_ttl,(unsigned long long)t->arq_expired_window,
           (unsigned long long)t->arq_cache_absent,(unsigned long long)t->arq_cache_ttl,
           (unsigned long long)t->arq_deferred,(unsigned long long)t->arq_deferred_queued,
           (unsigned long long)t->arq_deferred_expired,(unsigned long long)t->arq_defer_wait_max,
           (unsigned long long)t->arq_cooldown_skip,(unsigned long long)t->arq_queue_skip,
           (unsigned long long)t->arq_retry_skip,t->arq ? t->arq->pending : 0,
           t->arq ? t->arq->srtt : 0,t->arq ? arq_cooldown(t->arq) : 0);
    printf(" defer_wait_sum_ms=%llu defer_wait_0_10_ms=%llu defer_wait_11_50_ms=%llu "
           "defer_wait_51_100_ms=%llu defer_wait_101_250_ms=%llu "
           "defer_wait_251_500_ms=%llu defer_wait_gt500_ms=%llu "
           "order_buffered=%u order_waits=%llu order_skips=%llu order_wait_ms=%u cache_ttl_ms=%u expired_remote=%llu arq_window=%u\n",
           (unsigned long long)t->arq_defer_wait_sum,
           (unsigned long long)t->arq_defer_wait_bins[0],(unsigned long long)t->arq_defer_wait_bins[1],
           (unsigned long long)t->arq_defer_wait_bins[2],(unsigned long long)t->arq_defer_wait_bins[3],
           (unsigned long long)t->arq_defer_wait_bins[4],(unsigned long long)t->arq_defer_wait_bins[5],
           t->arq ? t->arq->buffered : 0,
           (unsigned long long)t->arq_order_waits,(unsigned long long)t->arq_order_skips,ARQ_ORDER_WAIT,ARQ_CACHE_TTL,(unsigned long long)t->arq_expired_remote,ARQ_WINDOW);
    printf("ARQ_DELIVERY packets=%llu wait_sum_ms=%llu wait_max_ms=%llu "
           "wait_0_ms=%llu wait_1_10_ms=%llu wait_11_50_ms=%llu wait_51_100_ms=%llu "
           "wait_101_250_ms=%llu wait_gt250_ms=%llu adaptive_feedback=%u reorder_grace_ms=%u initial_feedback_ms=%u\n",
           (unsigned long long)t->arq_delivery_count,(unsigned long long)t->arq_delivery_wait_sum,
           (unsigned long long)t->arq_delivery_wait_max,
           (unsigned long long)t->arq_delivery_wait_bins[0],(unsigned long long)t->arq_delivery_wait_bins[1],
           (unsigned long long)t->arq_delivery_wait_bins[2],(unsigned long long)t->arq_delivery_wait_bins[3],
           (unsigned long long)t->arq_delivery_wait_bins[4],(unsigned long long)t->arq_delivery_wait_bins[5],
           ARQ_ADAPTIVE_FEEDBACK,t->arq ? arq_reorder_grace(t->arq) : ARQ_REORDER,
           t->arq ? arq_initial_feedback(t->arq) : ARQ_INITIAL);
}
static void print_session_stats(Tunnel *t, uint64_t device_drops) {
    printf("STATS tx_packets=%llu rx_packets=%llu tx_bytes=%llu rx_bytes=%llu drops=%llu "
        "drop_peer=%llu drop_dtls_input=%llu drop_tx_queue=%llu drop_frame=%llu "
        "drop_ip=%llu drop_tun_write=%llu drop_device=%llu\n",
        (unsigned long long)t->tx_packets, (unsigned long long)t->rx_packets,
        (unsigned long long)t->tx_bytes, (unsigned long long)t->rx_bytes,
        (unsigned long long)(t->drops + device_drops),
        (unsigned long long)t->drop_peer, (unsigned long long)t->drop_dtls_input,
        (unsigned long long)t->drop_tx_queue, (unsigned long long)t->drop_frame,
        (unsigned long long)t->drop_ip, (unsigned long long)t->drop_tun_write,
        (unsigned long long)device_drops);
}
static void print_live_stats(Tunnel *t, uint64_t start) {
    xUdpStats udp = {0};
    xudp_get_stats(t->udp, &udp);
    XtDeviceStats dev = xt_device_stats(t->dev);
    printf("LIVE_STATS unix=%lld elapsed_ms=%llu active=%d "
           "udp_tx=%llu udp_rx=%llu udp_tx_bytes=%llu udp_rx_bytes=%llu "
           "udp_send_block=%llu udp_send_err=%llu udp_recv_err=%llu "
           "tun_tx_bytes=%llu tun_rx_bytes=%llu dtls_drop=%llu txq_drop=%llu "
           "peer_drop=%llu frame_drop=%llu ip_drop=%llu tun_write_drop=%llu "
           "win_oversize=%llu win_ring_full=%llu win_write_err=%llu "
           "dtls_write_pending=%d dtls_rx_used=%u dtls_rx_space=%u "
           "udp_read_paused=%d udp_write_waiting=%d udp_read_events=%llu udp_write_events=%llu "
           "udp_read_pauses=%llu udp_read_resumes=%llu udp_read_event_age_ms=%lld "
           "udp_write_event_age_ms=%lld udp_recv_calls=%llu udp_recv_budget_yields=%llu\n",
           (long long)time(NULL), (unsigned long long)(t->now - start), t->active,
           (unsigned long long)udp.datagrams_sent, (unsigned long long)udp.datagrams_received,
           (unsigned long long)udp.bytes_sent, (unsigned long long)udp.bytes_received,
           (unsigned long long)udp.send_would_block, (unsigned long long)udp.send_errors,
           (unsigned long long)udp.receive_errors,
           (unsigned long long)t->rx_bytes, (unsigned long long)t->tx_bytes,
           (unsigned long long)t->drop_dtls_input, (unsigned long long)t->drop_tx_queue,
           (unsigned long long)t->drop_peer, (unsigned long long)t->drop_frame,
           (unsigned long long)t->drop_ip, (unsigned long long)t->drop_tun_write,
           (unsigned long long)dev.oversize,
           (unsigned long long)dev.write_ring_full, (unsigned long long)dev.write_error,
           xdtls_write_pending(t->dtls), t->dtls ? XDTLS_RX_SLOTS-xdtls_input_space(t->dtls) : 0,
           xdtls_input_space(t->dtls), udp.read_paused, udp.write_waiting,
           (unsigned long long)udp.read_events, (unsigned long long)udp.write_events,
           (unsigned long long)udp.read_pauses, (unsigned long long)udp.read_resumes,
           (long long)udp.read_event_age_ms, (long long)udp.write_event_age_ms,
           (unsigned long long)udp.receive_calls, (unsigned long long)udp.budget_yields);
    print_arq_stats(t); fflush(stdout);
}
#ifndef _WIN32
static int run_hook(const char *name, const char *command, int stop_on_error) {
    if (!*command) return 1;
    char script[2056];
    snprintf(script, sizeof(script), "%s%s", stop_on_error ? "set -e\n" : "", command);
    int status = system(script);
    if (status != 0) fprintf(stderr, "%s failed (wait status %d)\n", name, status);
    return status == 0;
}
#endif
/* Returns the size the kernel actually granted, or 0 if it could not be read.
 * Best effort: buffer sizing is a performance choice, not a correctness one. */
static int udp_buffer_size(SOCKET_T fd, int option, int request) {
    int value = request;
#ifdef _WIN32
    int len = sizeof(value);
#else
    socklen_t len = sizeof(value);
#endif
    if (setsockopt(fd, SOL_SOCKET, option, (const char*)&value, sizeof(value)) != 0) return 0;
    if (getsockopt(fd, SOL_SOCKET, option, (char*)&value, &len) != 0) return 0;
    return value;
}
static void session_step(Tunnel *t) {
    const XtConfig *cfg = t->cfg;
    if (!t->dtls && !cfg->server && t->now >= t->session_retry_at) new_session(t);
    if (t->dtls) {
        int step = xdtls_step(t->dtls, t->now);
        if (step < 0 || t->now-t->last_rx > (t->active ? 60000u : 15000u) ||
            t->now-t->born >= (uint64_t)cfg->session_seconds*1000 || t->records >= (1u<<24)) {
            fprintf(stderr, "session reset: error=%d\n", xdtls_last_error(t->dtls));
            reset(t);
        } else if (step == 1) {
            if (!t->mtu_offer) {
                size_t payload = xdtls_max_payload(t->dtls);
                t->mtu_offer = xt_mtu_offer(payload >= 2 && cfg->arq ? payload-2 : payload, cfg->mtu_limit);
                printf("MTU_OFFER dtls_payload=%zu header=%d ceiling=%u offer=%u\n",
                       payload, XT_HEADER+(cfg->arq ? 2 : 0), cfg->mtu_limit, t->mtu_offer); fflush(stdout);
                if (!t->mtu_offer) {
                    fputs("DTLS payload too small for inner MTU\n", stderr);
                    reset(t);
                    return;
                }
            }
            if (!t->active && (!t->listener || t->peer_offer) && t->now-t->last_ready >= 1000) queue_ready(t);
            /* Complete only the pending write before RX; submitting a new
             * write here could block RX again even after recovery. */
            if ((xdtls_write_pending(t->dtls) && !flush(t, 1)) || !receive_messages(t)) { reset(t); }
            else {
                ping_tick(t);
            }
        }
    }
}

static unsigned read_adapter(Tunnel *slots, unsigned count) {
    unsigned char packet[65536];
    unsigned total = 0;
    while (total < XT_READ_BUDGET && (count > 1 || slots->count < XT_QUEUE-4)) {
        int n = xt_device_read(slots->dev, packet, sizeof(packet));
        if (n < 0) { slots->failed = 1; break; }
        if (!n) break;
        ++total;
        Tunnel *target = NULL;
        for (unsigned i = 0; i < count; ++i) {
            Tunnel *peer = &slots[i];
            if (!peer->active) continue;
            if (count == 1 || (n >= 20 && peer->cfg->peer_address == be32(packet+16))) {
                target = peer;
                break;
            }
        }
        if (target && xt_packet_valid(target->cfg, packet, (size_t)n, 0))
            enqueue(target, DATA, packet, (size_t)n);
        else { ++slots->drops; ++slots->drop_ip; }
    }
    return total;
}

int xt_run(const XtConfig *cfg) {
    XtConfig effective = *cfg; effective.mtu = XT_MTU;
    cfg = &effective;
    /* One shared interface needs a stable MTU across connects and resets. */
    unsigned count = cfg->server && cfg->peer_count > 1 ? cfg->peer_count : 1;
    if (count > 1) effective.mtu_limit = XT_MTU;
    Tunnel *t = calloc(count, sizeof(*t));
    XtConfig *configs = calloc(count, sizeof(*configs));
    if (!t || !configs) { free(t); free(configs); return 1; }
    Listener listener = {cfg, t, count, 0, 0};
    for (unsigned i = 0; i < count; ++i) {
        configs[i] = effective;
        t[i].cfg = &configs[i];
        if (count > 1) t[i].listener = &listener;
    }
    t->now = xt_now();
    uint64_t start = t->now;
    uint64_t stats_period = (uint64_t)cfg->stats_interval * 1000;
    if (cfg->managed && cfg->client_log && !stats_period) stats_period = 1000;
    uint64_t next_stats = start + stats_period;
    uint64_t next_gui_stats = start + 1000;
    char error[256]; int rc = 1;
    int tun_watched = 0;
#ifndef _WIN32
    int hooks_started = 0;
#endif
    xt_install_signals();
    xt_time_begin();
    if (socket_init() || xpoll_init()) goto done;
    xUdpConfig udp_cfg = {0}; udp_cfg.max_datagram = XDTLS_MAX_RECORD;
    /* Never drain more records per poll than an empty DTLS queue can hold. */
    udp_cfg.recv_budget = XDTLS_RX_SLOTS;
    udp_cfg.on_datagram = udp_receive; udp_cfg.on_error = udp_error; udp_cfg.userdata = t;
    t->udp = xudp_bind(cfg->bind_ip, cfg->bind_port, &udp_cfg, error);
    if (!t->udp) { fprintf(stderr, "UDP bind: %s\n", error); goto done; }
    int rcvbuf = udp_buffer_size(xudp_fd(t->udp), SO_RCVBUF, XT_UDP_BUFFER);
    int sndbuf = udp_buffer_size(xudp_fd(t->udp), SO_SNDBUF, XT_UDP_BUFFER);
    if (!cfg->server && xudp_address(cfg->remote_ip, (int)cfg->port, &t->peer)) goto done;
    if (!cfg->probe) {
        t->dev = xt_device_open(cfg, error);
        if (!t->dev) { fprintf(stderr, "virtual adapter: %s\n", error); goto done; }
#ifndef _WIN32
        if (cfg->server) {
            hooks_started = 1;
            if (!run_hook("PostUp", cfg->post_up, 1)) goto done;
        }
#endif
    }
    for (unsigned i = 1; i < count; ++i) {
        t[i].udp = t->udp;
        t[i].dev = t->dev;
    }
    xUdpAddress bound; xudp_sockname(t->udp, &bound);
    printf("LISTEN %s:%u mode=%s%s udp_rcvbuf=%d udp_sndbuf=%d\n", bound.ip, bound.port,
           cfg->server ? "server" : "client", cfg->probe ? " probe" : "", rcvbuf, sndbuf); fflush(stdout);
    while (!xt_stop && !t->failed) {
        unsigned packets_read = 0;
#ifdef _WIN32
        if (cfg->managed && !PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE), NULL, 0, NULL, NULL, NULL)) {
            xt_stop = 1;
            break;
        }
#elif defined(__APPLE__)
        if (cfg->managed) {
            struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
            int ready;
            do ready = poll(&input, 1, 0); while (ready < 0 && errno == EINTR);
            if (ready > 0 && (input.revents & (POLLHUP | POLLERR | POLLNVAL))) {
                xt_stop = 1;
                break;
            }
            if (ready > 0 && (input.revents & POLLIN)) {
                char discard[64];
                ssize_t n;
                do n = read(STDIN_FILENO, discard, sizeof(discard)); while (n < 0 && errno == EINTR);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    xt_stop = 1;
                    break;
                }
            }
        }
#endif
        t->now = xt_now();
        if (cfg->run_seconds && t->now-start >= (uint64_t)cfg->run_seconds*1000) { rc = cfg->probe && !t->probe_ok ? 1 : 0; break; }
        int can_read_tun = 0;
        for (unsigned i = 0; i < count; ++i) {
            Tunnel *peer = &t[i];
            peer->now = t->now;
            session_step(peer);
            if (peer->failed) t->failed = 1;
            if (peer->probe_ok) t->probe_ok = 1;
            if (peer->active && peer->dev && peer->count < XT_QUEUE-4) can_read_tun = 1;
        }
        if (can_read_tun && !t->failed) packets_read = read_adapter(t, count);
        for (unsigned i = 0; i < count; ++i) {
            Tunnel *peer = &t[i];
            if (peer->dtls && xdtls_ready(peer->dtls) &&
                ((peer->active && !arq_tick(peer)) || !flush(peer, XT_QUEUE))) reset(peer);
            if (peer->failed) t->failed = 1;
        }
        if (cfg->managed && t->now >= next_gui_stats) {
            printf("GUI_TRAFFIC elapsed_ms=%llu up=%llu down=%llu\n",
                   (unsigned long long)(t->now - start),
                   (unsigned long long)t->tx_bytes, (unsigned long long)t->rx_bytes);
            fflush(stdout);
            next_gui_stats = t->now + 1000;
        }
        if (stats_period && t->now >= next_stats) {
            for (unsigned i = 0; i < count; ++i) {
                if (count > 1) printf("SLOT %u ", i);
                print_live_stats(&t[i], start);
            }
            next_stats = t->now + stats_period;
        }
        if (cfg->probe && !cfg->server && t->probe_ok) { rc = 0; break; }
        /* Like the TUN backlog, leave UDP backlog upstream until there is
         * room. Reset sessions must also restore the listener. */
        if ((count > 1 || !t->dtls || xdtls_input_space(t->dtls)) && xudp_resume_read(t->udp) != XUDP_OK) {
            fputs("cannot resume UDP reads\n", stderr);
            t->failed = 1;
            break;
        }
        /* Read TUN in the main loop. Poll only needs to wake it, and
         * watching a readable TUN while backpressured would spin. */
        if (can_read_tun && !tun_watched) {
            if (xpoll_add_event(xt_device_fd(t->dev), XPOLL_READABLE, NULL, NULL, NULL, NULL)) {
                fputs("cannot watch TUN readiness\n", stderr);
                t->failed = 1;
                break;
            }
            tun_watched = 1;
        } else if (!can_read_tun && tun_watched) {
            xpoll_del_event(xt_device_fd(t->dev), XPOLL_READABLE);
            tun_watched = 0;
        }
        xpoll_poll(can_read_tun && packets_read == XT_READ_BUDGET ? 0 : 5);
    }
    if (xt_stop) rc = 0;
    if (t->failed) rc = 1;
done:
    ;
    XtDeviceStats dev = xt_device_stats(t->dev);
    uint64_t device_drops = dev.oversize;
    for (unsigned i = 0; i < count; ++i) {
        if (count > 1) printf("SLOT %u ", i);
        print_session_stats(&t[i], i ? 0 : device_drops);
        if (count > 1) print_arq_stats(&t[i]);
    }
    xUdpStats udp_stats = {0};
    if (t->udp) xudp_get_stats(t->udp, &udp_stats);
    printf("UDP_STATS rx_datagrams=%llu tx_datagrams=%llu rx_oversize=%llu "
        "receive_errors=%llu send_errors=%llu send_would_block=%llu\n",
        (unsigned long long)udp_stats.datagrams_received, (unsigned long long)udp_stats.datagrams_sent,
        (unsigned long long)udp_stats.dropped_oversize, (unsigned long long)udp_stats.receive_errors,
        (unsigned long long)udp_stats.send_errors, (unsigned long long)udp_stats.send_would_block);
    if (count == 1) print_arq_stats(t);
    for (unsigned i = 0; i < count; ++i) {
        Tunnel *peer = &t[i];
        if (xdtls_ready(peer->dtls) && peer->active && !peer->count) {
            enqueue(peer, CLOSE, NULL, 0); (void)flush(peer, XT_QUEUE);
        }
        reset(peer);
    }
    if (tun_watched) xpoll_del_event(xt_device_fd(t->dev), XPOLL_READABLE);
#ifndef _WIN32
    if (hooks_started && !run_hook("PostDown", cfg->post_down, 0)) rc = 1;
#endif
    free(configs); xt_device_close(t->dev); xudp_destroy(t->udp); xpoll_uninit(); socket_cleanup();
    xt_time_end();
    free(t); return rc;
}
