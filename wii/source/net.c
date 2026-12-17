/* DS-WiFi-Assistant for Wii: the network a DS joins. The Wii's wireless chip runs as an open access point
 * named DS-Online (WD mode 0, chip commands through WD_CallWL), and this file is a small router for it:
 * the Wii is 192.168.88.1 and hands out .2 to .5 by DHCP, answers ARP and DNS, and relays the DS's TCP
 * and UDP through the Wii's own (wired) connection. How this was worked out: wii/probe/README.md. */
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <unistd.h>
#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include "wd.h"
#include "net.h"

#define STACK 0x8000
mutex_t io_lock = LWP_MUTEX_NULL; /* libogc's network calls aren't safe from two threads at once */
static volatile int running;
volatile net_status net_st;
static u8 recv_buf[0x800] __attribute__((aligned(32)));
static u8 recv_stack[STACK];
static u16 chan = 1;

#define DNS_UP "95.217.72.119"
static s32 wdfd = -1;
static u8 apmac[6];
static const u8 ap_ip[4] = {192, 168, 88, 1};
static u8 leases[4][6]; /* MAC addresses given 192.168.88.2 to .5 */
static const u8 bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, bcast_ip[4] = {255, 255, 255, 255};
static u8 txbuf[1664] __attribute__((aligned(32)));
static mutex_t tx_lock = LWP_MUTEX_NULL;

/* MA-Data.Request (0x0100): a flags word (0), then the Ethernet frame, at least 60 bytes. */
static void ds_send(const u8 *eth, int len)
{
    int n = len < 60 ? 60 : len;
    n += n & 1;
    if (18 + n > (int)sizeof txbuf) return;
    LWP_MutexLock(tx_lock);
    memset(txbuf, 0, 18 + n);
    txbuf[12] = 0x01;
    txbuf[14] = (2 + n) / 2 >> 8;
    txbuf[15] = (2 + n) / 2;
    memcpy(txbuf + 18, eth, len);
    ioctlv v = {txbuf, (18 + n + 31) & ~31};
    IOS_Ioctlv(wdfd, IOCTLV_WD_CALL_WL, 0, 1, &v);
    LWP_MutexUnlock(tx_lock);
}

static u16 csum(const u8 *p, int n)
{
    u32 s = 0;
    for (int i = 0; i + 1 < n; i += 2)
        s += p[i] << 8 | p[i + 1];
    if (n & 1) s += p[n - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return ~s;
}

/* A UDP datagram to the DS (UDP checksum 0: none, allowed in IPv4). */
static void ds_udp(const u8 *dmac, const u8 *sip, u16 sport, const u8 *dip, u16 dport, const u8 *data, int dlen)
{
    u8 f[1600];
    int tot = 28 + dlen;
    if (14 + tot > (int)sizeof f) return;
    memcpy(f, dmac, 6);
    memcpy(f + 6, apmac, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    u8 *ip = f + 14;
    memset(ip, 0, 28);
    ip[0] = 0x45;
    ip[2] = tot >> 8;
    ip[3] = tot;
    ip[8] = 64;
    ip[9] = 17;
    memcpy(ip + 12, sip, 4);
    memcpy(ip + 16, dip, 4);
    u16 c = csum(ip, 20);
    ip[10] = c >> 8;
    ip[11] = c;
    u8 *u = ip + 20;
    u[0] = sport >> 8;
    u[1] = sport;
    u[2] = dport >> 8;
    u[3] = dport;
    u[4] = (8 + dlen) >> 8;
    u[5] = 8 + dlen;
    memcpy(u + 8, data, dlen);
    ds_send(f, 14 + tot);
}

static void ds_dhcp(const u8 *b, int n)
{
    if (n < 240 || b[0] != 1) return;
    int type = 0;
    for (int i = 240; i + 2 < n && b[i] != 255; i += b[i] ? 2 + b[i + 1] : 1)
        if (b[i] == 53) type = b[i + 2];
    if (type != 1 && type != 3) return;
    int k = 0;
    while (k < 4 && memcmp(leases[k], b + 28, 6) &&
           (leases[k][0] | leases[k][1] | leases[k][2] | leases[k][3] | leases[k][4] | leases[k][5]))
        k++;
    if (k == 4) return; /* four DS systems at most */
    memcpy(leases[k], b + 28, 6);
    u8 r[300] = {2, 1, 6};
    memcpy(r + 4, b + 4, 4);   /* transaction ID */
    memcpy(r + 10, b + 10, 2); /* flags */
    memcpy(r + 16, ap_ip, 3);
    r[19] = 2 + k;              /* your address */
    memcpy(r + 20, ap_ip, 4);   /* server */
    memcpy(r + 28, b + 28, 16); /* client hardware address */
    u8 *o = r + 236;
    static const u8 opts[] = {99, 130, 83,  99,  53,  1, 0, 54, 4,   192, 168, 88, 1, 51, 4,   0,   1,  0x51, 0x80,
                              1,  4,   255, 255, 255, 0, 3, 4,  192, 168, 88,  1,  6, 4,  192, 168, 88, 1,    255};
    memcpy(o, opts, sizeof opts);
    o[6] = type == 1 ? 2 : 5; /* offer or ack */
    ds_udp(bcast, ap_ip, 67, bcast_ip, 68, r, sizeof r);
    if (type == 3) net_st.addressed = 1;
}

static void ds_arp(const u8 *e, int len)
{
    const u8 *a = e + 14;
    if (len < 42 || a[7] != 1 || memcmp(a + 24, ap_ip, 4)) return; /* only requests for the Wii's address */
    u8 f[42] = {0};
    memcpy(f, e + 6, 6);
    memcpy(f + 6, apmac, 6);
    f[12] = 0x08;
    f[13] = 0x06;
    static const u8 hdr[] = {0, 1, 8, 0, 6, 4, 0, 2};
    memcpy(f + 14, hdr, 8);
    memcpy(f + 22, apmac, 6);
    memcpy(f + 28, ap_ip, 4);
    memcpy(f + 32, a + 8, 6);
    memcpy(f + 38, a + 14, 4);
    ds_send(f, sizeof f);
}

/* The question's name. */
static void dns_name(const u8 *m, int n, char *name, int nsz)
{
    int i = 12, k = 0;
    while (i < n && m[i] && k < nsz - 2) {
        int l = m[i++];
        if (k) name[k++] = '.';
        for (int j = 0; j < l && i < n && k < nsz - 1; j++)
            name[k++] = m[i++];
    }
    name[k] = 0;
}

/* Names YAWFC's DNS sends to its server, answered here: the Wii's own network may refuse DNS to outside
 * servers (it did on the test network). Everything else goes to the Wii's own DNS. */
static const char *const wfc_names[] = {"nintendowifi.net", "nintendo.net", "gamespy.com"};

static int ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcasecmp(s + a - b, suffix) && (a == b || s[a - b - 1] == '.');
}

static void ds_dns(const u8 *smac, const u8 *server, const u8 *sip, u16 sport, const u8 *q, int n)
{
    static u8 ans[600];
    char name[96];
    dns_name(q, n, name, sizeof name);
    int qend = 12;
    while (qend < n && q[qend])
        qend += q[qend] + 1;
    qend += 5;
    if (n < 17 || qend > n || qend + 16 > (int)sizeof ans) return;
    int qtype = q[qend - 4] << 8 | q[qend - 3];
    if (!qtype) qtype = 1; /* cut off by the driver (see ind_main); the DS only asks for addresses */
    u32 a = 0;
    int wfc = 0;
    for (unsigned i = 0; i < sizeof wfc_names / sizeof *wfc_names; i++)
        wfc |= ends_with(name, wfc_names[i]);
    if (wfc)
        inet_aton(DNS_UP, (struct in_addr *)&a);
    else if (qtype == 1) {
        LWP_MutexLock(io_lock);
        struct hostent *h = net_gethostbyname(name);
        if (h && h->h_addr_list && h->h_addr_list[0]) memcpy(&a, h->h_addr_list[0], 4);
        LWP_MutexUnlock(io_lock);
    }
    memcpy(ans, q, qend);
    if (!q[qend - 3]) {
        ans[qend - 3] = 1;
        ans[qend - 1] = 1;
    } /* type A, class IN */
    ans[2] = 0x81 | (q[2] & 0x01);
    ans[3] = 0x80; /* answer, recursion available */
    ans[6] = ans[8] = ans[9] = ans[10] = ans[11] = 0;
    int len = qend;
    if (qtype == 1 && a) {
        static const u8 rr[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
        memcpy(ans + len, rr, sizeof rr);
        memcpy(ans + len + 12, &a, 4);
        len += 16;
        ans[7] = 1;
    } else {
        ans[7] = 0;
        if (qtype == 1) ans[3] = 0x83; /* no such name */
    }
    ds_udp(smac, server, 53, sip, sport, ans, len);
}

/* TCP from the DS, relayed through the Wii's own connection: the Wii ends the DS's connection itself and
 * opens one of its own to the same address and port. One small TCP for a few connections at once.
 * shortcut: no window scaling or selective acks, 8 KB in flight each; enough for WFC's HTTP and GameSpy. */
#define NCONN 8
enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
struct conn {
    int used, sock, est, fin_in, fin_out, srv_closed;
    u8 dsmac[6], dsip[4], dip[4];
    u16 sport, dport, mss, wnd;
    u32 snd_una, snd_nxt, rcv_nxt;
    u32 last_tx, last_act; /* ms */
    int blen;
    u8 buf[8192]; /* sent to the DS, not acknowledged yet, from snd_una */
};
static struct conn conns[NCONN];
static mutex_t tcp_lock = LWP_MUTEX_NULL;
static u8 tcp_stack[STACK];

static u32 now_ms(void)
{
    return ticks_to_millisecs(gettime());
}
static u32 get32(const u8 *p)
{
    return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static void put32(u8 *p, u32 v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static void tcp_out(struct conn *c, u8 flags, u32 seq, const u8 *data, int len)
{
    u8 f[1600];
    int hl = flags & SYN ? 24 : 20, tot = 20 + hl + len;
    if (14 + tot > (int)sizeof f) return;
    memcpy(f, c->dsmac, 6);
    memcpy(f + 6, apmac, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    u8 *ip = f + 14, *t = ip + 20;
    memset(ip, 0, 20 + hl);
    ip[0] = 0x45;
    ip[2] = tot >> 8;
    ip[3] = tot;
    ip[8] = 64;
    ip[9] = 6;
    memcpy(ip + 12, c->dip, 4);
    memcpy(ip + 16, c->dsip, 4);
    u16 x = csum(ip, 20);
    ip[10] = x >> 8;
    ip[11] = x;
    t[0] = c->dport >> 8;
    t[1] = c->dport;
    t[2] = c->sport >> 8;
    t[3] = c->sport;
    put32(t + 4, seq);
    put32(t + 8, c->rcv_nxt);
    t[12] = hl / 4 << 4;
    t[13] = flags;
    t[14] = 0x20; /* window 8192 */
    if (flags & SYN) {
        t[20] = 2;
        t[21] = 4;
        t[22] = 1360 >> 8;
        t[23] = 1360 & 0xff;
    }
    memcpy(t + hl, data, len);
    u8 ph[12 + 1460 + 24]; /* pseudo header, then the segment, for the checksum */
    memcpy(ph, ip + 12, 8);
    ph[8] = 0;
    ph[9] = 6;
    ph[10] = (hl + len) >> 8;
    ph[11] = hl + len;
    memcpy(ph + 12, t, hl + len);
    x = csum(ph, 12 + hl + len);
    t[16] = x >> 8;
    t[17] = x;
    ds_send(f, 14 + tot);
}

static void tcp_free(struct conn *c)
{
    LWP_MutexLock(io_lock);
    if (c->sock >= 0) net_close(c->sock);
    LWP_MutexUnlock(io_lock);
    c->used = 0;
}

static void ds_tcp(const u8 *e, const u8 *ip, int hl, int tot, int real)
{
    const u8 *t = ip + hl;
    if (tot < hl + 20) return;
    int thl = (t[12] >> 4) * 4, fl = t[13], dlen = tot - hl - thl;
    if (thl < 20 || dlen < 0) return;
    u16 sp = t[0] << 8 | t[1], dp = t[2] << 8 | t[3];
    u32 seq = get32(t + 4), ack = get32(t + 8);
    const u8 *data = t + thl;
    /* Keep only the real part, and leave the DS a remainder whose resent frame is a multiple of 4 bytes long
     * (so it arrives whole). shortcut: a lone 1-3 byte segment never gets through; fine for WFC's traffic. */
    int whole = dlen;
    if (real < tot) {
        int good = real - hl - thl, rest = dlen - (good > 0 ? good : 0);
        while ((32 + hl + thl + rest) & 3)
            rest++;
        dlen = dlen - rest > 0 ? dlen - rest : 0;
    }
    LWP_MutexLock(tcp_lock);
    struct conn *c = NULL, *spare = NULL;
    for (int i = 0; i < NCONN; i++) {
        if (conns[i].used && conns[i].sport == sp && conns[i].dport == dp && !memcmp(conns[i].dip, ip + 16, 4))
            c = &conns[i];
        else if (!conns[i].used && !spare)
            spare = &conns[i];
    }
    if (fl & RST) {
        if (c) tcp_free(c);
        goto out;
    }
    if (fl & SYN) {
        if (c) {
            tcp_out(c, SYN | ACK, c->snd_una - 1, NULL, 0);
            goto out;
        } /* our SYN-ACK got lost */
        if (!spare) goto out;
        c = spare;
        memset(c, 0, offsetof(struct conn, buf));
        c->used = 1;
        c->sock = -1;
        memcpy(c->dsmac, e + 6, 6);
        memcpy(c->dsip, ip + 12, 4);
        memcpy(c->dip, ip + 16, 4);
        c->sport = sp;
        c->dport = dp;
        c->mss = 536;
        c->wnd = t[14] << 8 | t[15];
        for (int i = 20; i + 1 < thl && t[i]; i += t[i] == 1 ? 1 : (t[i + 1] ? t[i + 1] : thl))
            if (t[i] == 2 && i + 3 < thl) c->mss = t[i + 2] << 8 | t[i + 3];
        if (c->mss > 1360) c->mss = 1360;
        c->rcv_nxt = seq + 1;
        u32 iss = gettick();
        c->snd_una = c->snd_nxt = iss + 1;
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dp);
        memcpy(&sa.sin_addr, ip + 16, 4);
        LWP_MutexLock(io_lock);
        c->sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        s32 r = c->sock >= 0 ? net_connect(c->sock, (struct sockaddr *)&sa, 8) : -1;
        LWP_MutexUnlock(io_lock);
        if (r >= 0) {
            net_st.online = 1;
            net_st.last_ms = now_ms();
        }
        if (r < 0) {
            tcp_out(c, RST | ACK, 0, NULL, 0);
            tcp_free(c);
            goto out;
        }
        c->last_act = c->last_tx = now_ms();
        tcp_out(c, SYN | ACK, iss, NULL, 0);
        goto out;
    }
    if (!c) goto out;
    c->last_act = now_ms();
    if (fl & ACK) {
        if (ack == c->snd_una || (s32)(ack - c->snd_una) > 0) c->est = 1;
        s32 n = ack - c->snd_una;
        if (n > 0 && n <= (s32)(c->snd_nxt - c->snd_una)) {
            int b = n > c->blen ? c->blen : n;
            memmove(c->buf, c->buf + b, c->blen - b);
            c->blen -= b;
            c->snd_una = ack;
        }
        c->wnd = t[14] << 8 | t[15];
    }
    if (dlen > 0) {
        if (seq == c->rcv_nxt) {
            LWP_MutexLock(io_lock);
            int sent = 0;
            while (sent < dlen) {
                s32 r = net_send(c->sock, data + sent, dlen - sent, 0);
                if (r <= 0) break;
                sent += r;
            }
            LWP_MutexUnlock(io_lock);
            c->rcv_nxt += dlen;
        }
        tcp_out(c, ACK, c->snd_nxt, NULL, 0);
    } else if (whole > 0)
        tcp_out(c, ACK, c->snd_nxt, NULL, 0); /* nothing real: ask for it again */
    if ((fl & FIN) && dlen == whole && seq + dlen == c->rcv_nxt && !c->fin_in) {
        c->rcv_nxt++;
        c->fin_in = 1;
        LWP_MutexLock(io_lock);
        net_shutdown(c->sock, 1);
        LWP_MutexUnlock(io_lock);
        tcp_out(c, ACK, c->snd_nxt, NULL, 0);
    }
    if (c->fin_in && c->fin_out && c->snd_una == c->snd_nxt) tcp_free(c);
out:
    LWP_MutexUnlock(tcp_lock);
}

/* UDP from the DS (GameSpy's availability check, matchmaking), relayed through a Wii socket per DS port
 * and destination; replies go back to the DS from that destination.
 * shortcut: replies only come from the address the DS sent to, no NAT for other peers yet. */
#define NUDP 16
struct ufl {
    int used, sock;
    u8 dsmac[6], dsip[4], dip[4];
    u16 sport, dport;
    u32 last;
};
static struct ufl ufls[NUDP];

static void ds_udp_out(const u8 *e, const u8 *ip, u16 sp, u16 dp, const u8 *d, int n)
{
    LWP_MutexLock(tcp_lock);
    struct ufl *f = NULL, *spare = NULL, *oldest = &ufls[0];
    for (int i = 0; i < NUDP; i++) {
        if (ufls[i].used && ufls[i].sport == sp && ufls[i].dport == dp && !memcmp(ufls[i].dip, ip + 16, 4))
            f = &ufls[i];
        else if (!ufls[i].used && !spare)
            spare = &ufls[i];
        if (ufls[i].last < oldest->last) oldest = &ufls[i];
    }
    if (!f) {
        f = spare ? spare : oldest;
        LWP_MutexLock(io_lock);
        if (f->used && f->sock >= 0) net_close(f->sock);
        memset(f, 0, sizeof *f);
        f->sock = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
        LWP_MutexUnlock(io_lock);
        f->used = 1;
        memcpy(f->dsmac, e + 6, 6);
        memcpy(f->dsip, ip + 12, 4);
        memcpy(f->dip, ip + 16, 4);
        f->sport = sp;
        f->dport = dp;
    }
    f->last = now_ms();
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(dp);
    memcpy(&to.sin_addr, ip + 16, 4);
    LWP_MutexLock(io_lock);
    if (f->sock >= 0) net_sendto(f->sock, d, n, 0, (struct sockaddr *)&to, 8);
    LWP_MutexUnlock(io_lock);
    LWP_MutexUnlock(tcp_lock);
}

/* Called from tcp_main with tcp_lock held: pass replies back, drop flows idle for 2 minutes. */
static void udp_poll(u32 now)
{
    static u8 b[1472];
    for (int i = 0; i < NUDP; i++) {
        struct ufl *f = &ufls[i];
        if (!f->used) continue;
        s32 r = 0;
        LWP_MutexLock(io_lock);
        struct pollsd p = {f->sock, POLLIN, 0};
        if (f->sock >= 0 && net_poll(&p, 1, 0) > 0) r = net_recv(f->sock, b, sizeof b, 0);
        if (now - f->last > 120000) {
            net_close(f->sock);
            f->used = 0;
        }
        LWP_MutexUnlock(io_lock);
        if (r > 0) {
            ds_udp(f->dsmac, f->dip, f->dport, f->dsip, f->sport, b, r);
            f->last = now;
        }
    }
}

/* Server to DS: new data, our FIN once the server closes, resends, idle timeout. */
static void *tcp_main(void *arg)
{
    while (running) {
        LWP_MutexLock(tcp_lock);
        u32 now = now_ms();
        for (int i = 0; i < NCONN; i++) {
            struct conn *c = &conns[i];
            if (!c->used) continue;
            int inflight = c->snd_nxt - c->snd_una;
            int room = (int)sizeof c->buf - c->blen;
            if (c->wnd - inflight < room) room = c->wnd - inflight;
            if (room > c->mss) room = c->mss;
            if (c->est && !c->srv_closed && room > 0) {
                s32 r = 0;
                LWP_MutexLock(io_lock);
                struct pollsd p = {c->sock, POLLIN, 0};
                if (net_poll(&p, 1, 0) > 0) {
                    r = net_recv(c->sock, c->buf + c->blen, room, 0);
                    if (r <= 0) c->srv_closed = 1;
                }
                LWP_MutexUnlock(io_lock);
                if (r > 0) {
                    tcp_out(c, PSH | ACK, c->snd_nxt, c->buf + c->blen, r);
                    c->blen += r;
                    c->snd_nxt += r;
                    c->last_tx = c->last_act = now;
                }
            }
            if (c->srv_closed && !c->fin_out && !c->blen) {
                tcp_out(c, FIN | ACK, c->snd_nxt, NULL, 0);
                c->snd_nxt++;
                c->fin_out = 1;
                c->last_tx = now;
            }
            if (c->snd_una != c->snd_nxt && now - c->last_tx > 600) {
                if (c->blen)
                    tcp_out(c, PSH | ACK, c->snd_una, c->buf, c->blen < c->mss ? c->blen : c->mss);
                else if (c->fin_out)
                    tcp_out(c, FIN | ACK, c->snd_nxt - 1, NULL, 0);
                c->last_tx = now;
            }
            if (c->fin_in && c->fin_out && c->snd_una == c->snd_nxt)
                tcp_free(c);
            else if (now - c->last_act > 60000) {
                tcp_out(c, RST | ACK, c->snd_nxt, NULL, 0);
                tcp_free(c);
            }
        }
        udp_poll(now);
        LWP_MutexUnlock(tcp_lock);
        usleep(5000);
    }
    return arg;
}

/* An Ethernet frame from the DS. */
static void ds_input(const u8 *e, int len, int real)
{
    if (len < 14) return;
    int type = e[12] << 8 | e[13];
    if (type == 0x0806) {
        ds_arp(e, len);
        return;
    }
    if (type != 0x0800 || len < 34) return;
    const u8 *ip = e + 14;
    int hl = (ip[0] & 15) * 4, tot = ip[2] << 8 | ip[3], proto = ip[9];
    if (tot > len - 14) tot = len - 14;
    int sp = 0, dp = 0;
    if ((proto == 17 || proto == 6) && tot >= hl + 8) {
        sp = ip[hl] << 8 | ip[hl + 1];
        dp = ip[hl + 2] << 8 | ip[hl + 3];
    }
    if (proto == 17 && dp == 67) {
        ds_dhcp(ip + hl + 8, tot - hl - 8);
        return;
    }
    if (proto == 17 && dp == 53) {
        ds_dns(e + 6, ip + 16, ip + 12, sp, ip + hl + 8, tot - hl - 8);
        return;
    } /* to any server: a DS set up by hand asks YAWFC directly */
    if (proto == 6 && memcmp(ip + 16, ap_ip, 4)) {
        ds_tcp(e, ip, hl, tot, real - 14);
        return;
    }
    /* shortcut: a UDP datagram missing its last bytes (see ind_main) is passed on as cut */
    if (proto == 17 && memcmp(ip + 16, ap_ip, 4) && tot >= hl + 8) {
        ds_udp_out(e, ip, sp, dp, ip + hl + 8, tot - hl - 8);
        return;
    }
}

/* In mode 0 WD passes everything the chip reports (indications, data frames included) whole to
 * RecvNotification (0x8001), not to RecvFrame. */
static void *ind_main(void *arg)
{
    while (running) {
        s32 r = WD_RecvNotification(recv_buf, sizeof recv_buf);
        if (!running) break;
        if (r < 0) {
            usleep(1000);
            continue;
        }
        if (recv_buf[12] == 0x00 && recv_buf[13] == 0x8c) continue; /* one per beacon sent */
        if (recv_buf[12] == 0x01 && recv_buf[13] == 0x80) { /* MA-Data.Indication: length, flags word, Ethernet frame */
            int len = recv_buf[14] << 8 | recv_buf[15];
            /* The driver hands over the message rounded down to a multiple of 4 bytes: a frame's last 1 to 3 bytes
             * can be missing (zeros). ds_input gets the length and how much of it is real. */
            if (len > (int)sizeof recv_buf - 18) len = sizeof recv_buf - 18;
            ds_input(recv_buf + 18, len, ((18 + len) & ~3) - 18);
            continue;
        }
        if (recv_buf[12] == 0x00 && recv_buf[13] == 0x86) net_st.joined = 1; /* a client joined */
    }
    return arg;
}

/* Raw commands to the wireless chip through WD_CallWL (ioctlv 0x100c). IOS58's WD copies the buffer to
 * /dev/wl0 (ioctl 2) and back, but only while WD is open in mode 0. Layout, read from IOS58's WD module:
 * 12 zero bytes, command, parameter count in halfwords, parameters; then the reply right after it:
 * command, halfword count, result (0 = OK), data. Command numbers are listed in the README. */
static u8 wl[512] __attribute__((aligned(32)));
static u8 *wl_call(s32 fd, u16 cmd, const void *par, int parlen, int replen)
{
    int req = 16 + parlen;
    memset(wl, 0, sizeof wl);
    wl[12] = cmd >> 8;
    wl[13] = cmd;
    wl[15] = parlen / 2;
    if (parlen) memcpy(wl + 16, par, parlen);
    u8 *rep = wl + req;
    if (replen) {
        rep[0] = cmd >> 8;
        rep[1] = cmd;
        rep[3] = (replen - 3) / 2;
        rep[5] = 3;
    } /* as WD fills it in */
    ioctlv v = {wl, (req + replen + 31) & ~31};
    s32 r = IOS_Ioctlv(fd, IOCTLV_WD_CALL_WL, 0, 1, &v);
    return r < 0 ? NULL : rep;
}

/* WD's host setup by hand, with a name instead of the DS IDs. */
static void wl_setup(s32 fd, const u8 *mac, u16 op, u16 type)
{
    u16 setup[][4] = {
        /* command, parameter count, parameters: WD's host setup, with a name instead of the DS IDs */
        {0x0302, 0},         /* DEV Idle */
        {0x0204, 1, op},     /* operation mode (WD: 1, DS host) */
        {0x0205, 2, 3, 1},   /* rate, as WD */
        {0x0202, 2, 7, 4},   /* retry limits, as WD */
        {0x020e, 1, 1},      /* short preamble, as WD */
        {0x0209, 1, type},   /* beacon frame type (WD uses 1, whose beacons have no name) */
        {0x020a, 1, 1},      /* answer probe requests */
        {0x020c, 1, 0xff00}, /* active zone, as WD */
        {0x0212, 1, 4},      /* up to 4 clients */
        {0x0206, 1, 0},      /* WEP off */
        {0x020f, 1, 0},      /* open system authentication */
        {0x0303, 0},         /* DEV Class1 */
        {0x0216, 1, 0},      /* interference mode off, as WD */
    };
    wl_call(fd, 0x0201, (void *)mac, 6, 6); /* MAC address back as read, as WD sets it first */
    u8 mask[32] = {0}; /* SSID mask: compare the whole name (WD compares only the 8 bytes of DS IDs) */
    wl_call(fd, 0x020d, mask, sizeof mask, 6);
    for (unsigned i = 0; i < sizeof setup / sizeof *setup; i++)
        wl_call(fd, setup[i][0], &setup[i][2], setup[i][1] * 2, 6);
}


static lwp_t ind_thread, tcp_thread;
static s32 wdfd_open = -1;

/* Puts DS-Online on the air on the given channel. 0 on success. */
int net_start(int channel)
{
    chan = channel;
    memset((void *)&net_st, 0, sizeof net_st);
    memset(leases, 0, sizeof leases);
    LWP_MutexInit(&io_lock, true);
    LWP_MutexInit(&tx_lock, false);
    LWP_MutexInit(&tcp_lock, false);
    s32 fd = WD_Init(0); /* mode 0: the only one that allows raw chip commands */
    if (fd < 0) return -1;
    wdfd = wdfd_open = fd;
    u8 *r;
    if ((r = wl_call(fd, 0x0281, NULL, 0, 12))) memcpy(apmac, r + 6, 6); /* MAC address */
    wl_setup(fd, apmac, 5, 0); /* operation mode 5: plain access point beacons; type 0: with the name */
    /* Start.request: SSID length, SSID[32], beacon period, DTIM, channel, basic rates, rates (1 and 2 Mbit/s),
     * game info length, game info (the chip wants 16 bytes; they don't show in mode 5's beacons) */
    u8 p[62] = {0, 9, 'D', 'S', '-', 'O', 'n', 'l', 'i', 'n', 'e'};
    u16 tail[] = {100, 2, chan, 3, 3, 16};
    memcpy(p + 34, tail, sizeof tail);
    r = wl_call(fd, 0x0009, p, sizeof p, 6);
    if (!r || r[4] || r[5]) {
        net_stop();
        return -2;
    }
    running = 1;
    LWP_CreateThread(&ind_thread, ind_main, NULL, recv_stack, STACK, 0x50);
    LWP_CreateThread(&tcp_thread, tcp_main, NULL, tcp_stack, STACK, 0x48);
    return 0;
}

void net_stop(void)
{
    if (wdfd_open < 0) return;
    running = 0;
    usleep(20000); /* let tcp_main see running = 0 */
    for (int i = 0; i < NCONN; i++)
        if (conns[i].used) tcp_free(&conns[i]);
    for (int i = 0; i < NUDP; i++)
        if (ufls[i].used) {
            net_close(ufls[i].sock);
            ufls[i].used = 0;
        }
    u16 zero = 0;
    wl_call(wdfd_open, 0x0302, NULL, 0, 6);  /* DEV Idle */
    wl_call(wdfd_open, 0x0000, &zero, 2, 6); /* MLME Reset */
    WD_Deinit();                             /* also ends the pending RecvNotification, so ind_main exits */
    wdfd_open = -1;
}
