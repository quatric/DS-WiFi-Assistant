/* DS-WiFi-Probe: finds out, on a real Wii, whether its DS wireless mode (WD) can
 * be a Wi-Fi network a Nintendo DS joins for Nintendo WFC, while the Wii stays
 * online through a USB LAN adapter. It only reports; it shares nothing yet.
 * Everything shown is also written to sd:/ds-wifi-probe.txt.
 * The WD bring-up follows PictoChat-Client's DS Room (based on PiictoChat and
 * libWD by Abdelali221). GPLv3, like libWD. */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gccore.h>
#include <network.h>
#include <fat.h>
#include <wiiuse/wpad.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/machine/processor.h>
#include "wd.h"

bool disable_ahbprot(void); /* source/ahbprot.c */

#define WEP_KEY "abcde" /* WEP40: 5 characters */
#define STACK   0x8000

static FILE *logf;
static int chan = 1; /* a channel WD allows for DS mode; PictoChat's room A is on 1 */
static int op =
    5; /* op=N: chip operation mode in wl; 5 sends plain access point beacons, 1 (WD's) adds Nintendo's DS tag */
static int nopatch = 1, notx; /* patch: patch WD's data check (not needed in mode 0); notx: send no test frames */
static s32 udp = -1;          /* log=IP:PORT also sends every line there over UDP, for runs started with wiiload */
static struct sockaddr_in logto;
static mutex_t io_lock = LWP_MUTEX_NULL; /* libogc's network calls aren't safe from two threads at once */
static volatile int running;
static volatile int joins, leaves, frames;

static void say(const char *fmt, ...)
{
    char line[512];
    LWP_MutexLock(io_lock);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    if (logf) {
        fputs(line, logf);
        fflush(logf);
    }
    if (udp >= 0) net_sendto(udp, line, strlen(line), 0, (struct sockaddr *)&logto, 8); /* IOS wants 8, not sizeof */
    LWP_MutexUnlock(io_lock);
}

static void hex(const char *label, const u8 *p, int n)
{
    char line[512];
    int k = snprintf(line, sizeof line, "%s", label);
    for (int i = 0; i < n && k < (int)sizeof line - 8; i++)
        k += snprintf(line + k, sizeof line - k, "%02x%s", p[i], (i & 15) == 15 && i + 1 < n ? "\n   " : " ");
    say("%s\n", line);
}

static u32 buttons(void)
{
#ifdef AUTOTEST /* for Dolphin: pick WEP after 2 s, quit 15 s later */
    static u64 t0;
    if (!t0) t0 = gettime();
    u32 s = ticks_to_secs(gettime() - t0);
    return s == 2 ? 1 : s >= 17 ? 4 : 0;
#endif
    WPAD_ScanPads();
    PAD_ScanPads();
    u32 w = WPAD_ButtonsDown(0), g = PAD_ButtonsDown(0), b = 0;
    if ((w & WPAD_BUTTON_A) || (g & PAD_BUTTON_A)) b |= 1;
    if ((w & WPAD_BUTTON_1) || (g & PAD_BUTTON_Y)) b |= 2;
    if ((w & WPAD_BUTTON_HOME) || (g & PAD_BUTTON_START)) b |= 4;
    return b;
}

/* One HTTP request over the Wii's normal network (the LAN adapter, if that's the
 * connection picked in Wii Settings). Prints the status line or why it failed. */
static void internet_check_locked(const char *when);
static void internet_check(const char *when)
{
    LWP_MutexLock(io_lock);
    internet_check_locked(when);
    LWP_MutexUnlock(io_lock);
}

static void internet_check_locked(const char *when)
{
    struct hostent *h = net_gethostbyname("conntest.nintendowifi.net");
    if (!h || !h->h_addr_list || !h->h_addr_list[0]) {
        say("  Internet %s: DNS lookup FAILED\n", when);
        return;
    }
    s32 s = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    memcpy(&a.sin_addr, h->h_addr_list[0], 4);
    if (s < 0 || net_connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        say("  Internet %s: connect FAILED\n", when);
        if (s >= 0) net_close(s);
        return;
    }
    const char *req = "GET / HTTP/1.0\r\nHost: conntest.nintendowifi.net\r\n\r\n";
    net_send(s, req, strlen(req), 0);
    char buf[128] = "";
    s32 n = net_recv(s, buf, sizeof buf - 1, 0);
    net_close(s);
    if (n <= 0) {
        say("  Internet %s: no reply\n", when);
        return;
    }
    buf[n] = 0;
    char *eol = strpbrk(buf, "\r\n");
    if (eol) *eol = 0;
    say("  Internet %s: OK (%s)\n", when, buf);
}

static u8 recv_buf[0x800] __attribute__((aligned(32)));
static u8 note[0x94] __attribute__((aligned(32)));
static u8 recv_stack[STACK], note_stack[STACK];

static void *recv_main(void *arg)
{
    while (running) {
        s32 len = WD_ReceiveFrame(recv_buf, sizeof recv_buf);
        if (!running) break;
        if (len < 0) {
            usleep(1000);
            continue;
        }
        frames++;
        if (frames <= 30) { /* the first ones are what matter; don't flood the screen */
            say("FRAME #%d, %d bytes\n", frames, (int)len);
            hex("   ", recv_buf, len < 64 ? len : 64);
        }
    }
    return arg;
}

/* A small network for the DS while the wl test is on the air: the Wii is 192.168.88.1, the DS gets .2
 * by DHCP, and its DNS questions go on to YAWFC's DNS server through the Wii's own connection. */
#define DNS_UP "95.217.72.119"
static s32 wdfd = -1;
static u8 apmac[6];
static const u8 ap_ip[4] = {192, 168, 88, 1}, ds_ip[4] = {192, 168, 88, 2};
static const u8 bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, bcast_ip[4] = {255, 255, 255, 255};
static u8 txbuf[1664] __attribute__((aligned(32)));
static mutex_t tx_lock = LWP_MUTEX_NULL;
static int ip_logged;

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
    if (type != 1 && type != 3) {
        say("  DHCP message type %d ignored\n", type);
        return;
    }
    u8 r[300] = {2, 1, 6};
    memcpy(r + 4, b + 4, 4);    /* transaction ID */
    memcpy(r + 10, b + 10, 2);  /* flags */
    memcpy(r + 16, ds_ip, 4);   /* your address */
    memcpy(r + 20, ap_ip, 4);   /* server */
    memcpy(r + 28, b + 28, 16); /* client hardware address */
    u8 *o = r + 236;
    static const u8 opts[] = {99, 130, 83,  99,  53,  1, 0, 54, 4,   192, 168, 88, 1, 51, 4,   0,   1,  0x51, 0x80,
                              1,  4,   255, 255, 255, 0, 3, 4,  192, 168, 88,  1,  6, 4,  192, 168, 88, 1,    255};
    memcpy(o, opts, sizeof opts);
    o[6] = type == 1 ? 2 : 5; /* offer or ack */
    ds_udp(bcast, ap_ip, 67, bcast_ip, 68, r, sizeof r);
    say("  DHCP %s: 192.168.88.2 for %02x:%02x:%02x:%02x:%02x:%02x\n",
        type == 1 ? "discover, sent offer" : "request, sent ack", b[28], b[29], b[30], b[31], b[32], b[33]);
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
    say("  ARP: told %d.%d.%d.%d the Wii is at 192.168.88.1\n", a[14], a[15], a[16], a[17]);
}

/* The question's name, and the first IPv4 address in the answer, for the log. */
static void dns_describe(const u8 *m, int n, char *name, int nsz, char *addr)
{
    int i = 12, k = 0;
    name[0] = addr[0] = 0;
    while (i < n && m[i] && k < nsz - 2) {
        int l = m[i++];
        if (k) name[k++] = '.';
        for (int j = 0; j < l && i < n && k < nsz - 1; j++)
            name[k++] = m[i++];
    }
    name[k] = 0;
    i += 5; /* end of name, type, class */
    int an = n >= 8 ? m[6] << 8 | m[7] : 0;
    for (int a = 0; a < an && i + 12 <= n; a++) {
        if ((m[i] & 0xc0) == 0xc0)
            i += 2;
        else {
            while (i < n && m[i])
                i += m[i] + 1;
            i++;
        }
        if (i + 10 > n) break;
        int type = m[i] << 8 | m[i + 1], rdlen = m[i + 8] << 8 | m[i + 9];
        i += 10;
        if (type == 1 && rdlen == 4 && i + 4 <= n) {
            sprintf(addr, "%d.%d.%d.%d", m[i], m[i + 1], m[i + 2], m[i + 3]);
            return;
        }
        i += rdlen;
    }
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
    char name[96], addr[16];
    dns_describe(q, n, name, sizeof name, addr);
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

static void tcp_free(struct conn *c, const char *why)
{
    LWP_MutexLock(io_lock);
    if (c->sock >= 0) net_close(c->sock);
    LWP_MutexUnlock(io_lock);
    say("  TCP %d.%d.%d.%d:%d closed (%s)\n", c->dip[0], c->dip[1], c->dip[2], c->dip[3], c->dport, why);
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
        if (c) tcp_free(c, "reset by the DS");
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
        say("  TCP %d.%d.%d.%d:%d from the DS: %s (%d)\n", ip[16], ip[17], ip[18], ip[19], dp,
            r < 0 ? "can't connect" : "connected", (int)r);
        if (r < 0) {
            tcp_out(c, RST | ACK, 0, NULL, 0);
            tcp_free(c, "no connection");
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
    if (c->fin_in && c->fin_out && c->snd_una == c->snd_nxt) tcp_free(c, "done");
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
        say("  UDP %d.%d.%d.%d:%d from the DS: relaying\n", ip[16], ip[17], ip[18], ip[19], dp);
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
                tcp_free(c, "done");
            else if (now - c->last_act > 60000) {
                tcp_out(c, RST | ACK, c->snd_nxt, NULL, 0);
                tcp_free(c, "idle");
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
    if (type != 0x0800 || len < 34) {
        if (ip_logged++ < 40) say("  frame type %04x from the DS (%d bytes)\n", type, len);
        return;
    }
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
    if (ip_logged++ < 40)
        say("  IP from the DS: %s to %d.%d.%d.%d port %d (%d bytes%s)\n",
            proto == 6    ? "TCP"
            : proto == 17 ? "UDP"
            : proto == 1  ? "ICMP"
                          : "other",
            ip[16], ip[17], ip[18], ip[19], dp, tot, proto == 6 && (ip[hl + 13] & 2) ? ", connection request" : "");
}

/* In mode 0 WD passes everything the chip reports (indications, data frames included) whole to
 * RecvNotification (0x8001), not to RecvFrame. Log what arrives. */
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
            static int dumped;
            if (dumped++ < 12) hex("  data: ", recv_buf + 12, 112 < len + 6 ? 112 : len + 6);
            /* The driver hands over the message rounded down to a multiple of 4 bytes: a frame's last 1 to 3 bytes
             * can be missing (zeros). ds_input gets the length and how much of it is real. */
            if (len > (int)sizeof recv_buf - 18) len = sizeof recv_buf - 18;
            ds_input(recv_buf + 18, len, ((18 + len) & ~3) - 18);
            continue;
        }
        frames++;
        if (frames <= 60) {
            say("FRAME #%d (indication %02x%02x), ioctl %d\n", frames, recv_buf[12], recv_buf[13], (int)r);
            hex("   ", recv_buf, 96);
        }
    }
    return arg;
}

static void *note_main(void *arg)
{
    while (running) {
        memset(note, 0, sizeof note);
        s32 ret = WD_RecvNotification(note, sizeof note);
        if (!running) break;
        if (ret != 0) {
            usleep(1000);
            continue;
        }
        s32 type;
        memcpy(&type, note, 4);
        u8 *m = note + 8;
        u16 aid = note[0xE] << 8 | note[0xF];
        if (type == 0)
            joins++;
        else if (type == 1)
            leaves++;
        say("%s: %02x:%02x:%02x:%02x:%02x:%02x (aid %u, type %d)\n",
            type == 0   ? "JOINED"
            : type == 1 ? "LEFT"
                        : "NOTICE",
            m[0], m[1], m[2], m[3], m[4], m[5], aid, (int)type);
        hex("   ", note, 0x30);
    }
    return arg;
}

/* PictoChat-Client's DS Room beacon for Chat Room A: if PictoChat on a DS lists
 * room A, the Wii is on the air. */
static u8 beacon[0x20] __attribute__((aligned(32)));
static void make_beacon(void)
{
    u32 header = 0x01000108, id_2 = 0xc000c000;
    u16 unk0 = 0x0801, status = 0x4823 /* pseudo parent: nobody in the room yet */, unk1 = 0x0400,
        rid = gettick() & 0xFFFF;
    memset(beacon, 0, sizeof beacon);
    memcpy(beacon + 0, &header, 4);
    memcpy(beacon + 0xA, &unk0, 2);
    memcpy(beacon + 0xC, &id_2, 4);
    memcpy(beacon + 0x10, &status, 2);
    memcpy(beacon + 0x12, &rid, 2);
    beacon[0x14] = chan == 1 ? 0 : chan == 7 ? 1 : 2; /* PictoChat: room A on 1, B on 7, C on 13 */
    beacon[0x15] = 1;                                 /* users */
    memcpy(beacon + 0x16, &unk1, 2);
}

/* For each WD mode: read its settings, give it a network name (the only name field WD has is the
 * station side's), put it on the air for 6 s and say when, so a capture can be lined up with it. */
static void sweep_modes(int wep)
{
    for (int m = 0; m <= 6; m++) {
        say("\n== mode %d\n", m);
        s32 r = WD_Init(m);
        if (r < 0) {
            say("  open failed (%d)\n", (int)r);
            continue;
        }
        WD_Config c __attribute__((aligned(32)));
        memset(&c, 0, sizeof c);
        u64 all __attribute__((aligned(32))) = 0xFFFFFFFFFFFFFFFFULL;
        say("  get config: %d\n", (int)WD_GetConfig(&c, all));
        hex("   ", (u8 *)&c, sizeof c);
        memset(&c, 0, sizeof c);
        memcpy(c.essSta.ssid, "DS-Online", 9);
        c.essSta.ssidLength = 9;
        c.mpParent.connectionTimeout = 4;
        c.mpParent.beaconPeriod = 0xC8;
        c.mpParent.maxNodes = 0xF;
        c.mpParent.channel = chan;
        if (wep) {
            c.essSta.essSta_privacy.mode = c.mpParent.mpParent_privacy.mode = 1;
            memcpy(c.essSta.essSta_privacy.wep40.key[0], WEP_KEY, 5);
            memcpy(c.mpParent.mpParent_privacy.wep40.key[0], WEP_KEY, 5);
        }
        u64 m1 __attribute__((aligned(32))) = 0x0003007F00150000ULL; /* host fields + station name, length, privacy */
        u64 m2 __attribute__((aligned(32))) = 0x0003007F00000000ULL; /* host fields only, as PictoChat */
        s32 sr = WD_SetConfig(&c, m1);
        say("  set config with name: %d\n", (int)sr);
        if (sr < 0) say("  set config without name: %d\n", (int)WD_SetConfig(&c, m2));
        if (m == 1) WD_ChangeBeacon((u16)(ticks_to_microsecs(gettick()) / 64), beacon, sizeof beacon);
        say("  set link state: %d\n", (int)WD_SetLinkState(1));
        for (int i = 0; i < 1000 && WD_GetLinkState() == 0; i++)
            usleep(1000);
        say("  ON AIR at %u ms, link state %d\n", (unsigned)ticks_to_millisecs(gettime()), WD_GetLinkState());
        sleep(6);
        WD_SetLinkState(0);
        for (int i = 0; i < 1000 && WD_GetLinkState() == 1; i++)
            usleep(1000);
        say("  off at %u ms\n", (unsigned)ticks_to_millisecs(gettime()));
        WD_Deinit();
        usleep(500000);
    }
}

/* Mode 1 is up as DS host. Try WD_SendFrame with a hand-made beacon that has a network name, in a few
 * layouts, and say when each is sent: a capture shows which layout (if any) reaches the air. */
static u8 frame[256] __attribute__((aligned(32)));
static int make_named_beacon(const u8 *mac, int wep)
{
    static const u8 tail[] = {0x01, 4, 0x82, 0x84, 0x8b, 0x96, 0x03, 1, 0};
    int n = 0;
    memset(frame, 0, sizeof frame);
    frame[n++] = 0x80;
    frame[n++] = 0; /* beacon */
    n += 2;         /* duration */
    memset(frame + n, 0xff, 6);
    n += 6; /* to everyone */
    memcpy(frame + n, mac, 6);
    n += 6; /* from the Wii */
    memcpy(frame + n, mac, 6);
    n += 6; /* network id = the Wii's MAC, like its DS beacons */
    n += 2; /* sequence */
    n += 8; /* timestamp */
    frame[n++] = 0x64;
    frame[n++] = 0; /* every 100 TU (little endian on air) */
    frame[n++] = wep ? 0x31 : 0x21;
    frame[n++] = 0; /* ESS, short preamble, + privacy for WEP */
    frame[n++] = 0;
    frame[n++] = 9;
    memcpy(frame + n, "DS-Online", 9);
    n += 9;
    memcpy(frame + n, tail, sizeof tail);
    n += sizeof tail;
    frame[n - 1] = chan;
    return n;
}

static void send_test(int wep, int secs, int mode)
{
    s32 r = WD_Init(mode);
    if (r < 0) {
        say("  WD_Init failed (%d)\n", (int)r);
        return;
    }
    WDInfo info __attribute__((aligned(32)));
    memset(&info, 0, sizeof info);
    WD_GetInfo(&info);
    WD_Config c __attribute__((aligned(32)));
    memset(&c, 0, sizeof c);
    c.mpParent.connectionTimeout = 4;
    c.mpParent.beaconPeriod = 0xC8;
    c.mpParent.maxNodes = 0xF;
    c.mpParent.channel = chan;
    if (wep) {
        c.mpParent.mpParent_privacy.mode = 1;
        memcpy(c.mpParent.mpParent_privacy.wep40.key[0], WEP_KEY, 5);
    }
    u64 m __attribute__((aligned(32))) = 0x0003007F00000000ULL;
    say("  set config: %d\n", (int)WD_SetConfig(&c, m));
    make_beacon();
    WD_ChangeBeacon((u16)(ticks_to_microsecs(gettick()) / 64), beacon, sizeof beacon);
    WD_SetLinkState(1);
    for (int i = 0; i < 1000 && WD_GetLinkState() == 0; i++)
        usleep(1000);
    say("  DS host on air, link state %d\n", WD_GetLinkState());
    running = 1;
    lwp_t rt, nt;
    LWP_CreateThread(&rt, recv_main, NULL, recv_stack, STACK, 0x50);
    LWP_CreateThread(&nt, note_main, NULL, note_stack, STACK, 0x50);
    int n = make_named_beacon(info.MAC, wep);
    /* 1: the whole 802.11 frame   2: without the 24-byte header   3: header without the 2-byte frame control */
    struct {
        const char *name;
        int off;
    } v[] = {{"whole frame", 0}, {"body only", 24}, {"no frame control", 2}};
    for (int k = 0; k < 3; k++) {
        s32 first = 0;
        say("  layout %d (%s): sending 30 at %s\n", k + 1, v[k].name, "100 ms");
        for (int i = 0; i < 30; i++) {
            s32 rr = WD_SendFrame(frame + v[k].off, n - v[k].off);
            if (i == 0) first = rr;
            usleep(100000);
        }
        say("  layout %d returned %d\n", k + 1, (int)first);
        sleep(1);
    }
    say("  staying on air for %d s with layout 1 every 100 ms: look for DS-Online on the DS now\n", secs);
    u64 t0 = gettime();
    while (ticks_to_secs(gettime() - t0) < (u32)secs) {
        WD_SendFrame(frame, n);
        usleep(100000);
    }
    running = 0;
    WD_SetLinkState(0);
    say("  done: %d joined, %d frames\n", joins, frames);
    WD_Deinit();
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
    say("  WL %04x: ioctl %d, result %02x%02x\n", cmd, (int)r, rep[4], rep[5]);
    return r < 0 ? NULL : rep;
}

/* IOS58's WD passes a received data frame (MA-DATA.Indicate) up only in mode 3: after "cmp mode, #3" it
 * has "beq" to its data handler (0x13eb1338 in its ELF). Turning that into "b" sends the frames to the
 * app's WD_ReceiveFrame in mode 0 too. Writing IOS memory needs AHBPROT off (meta.xml's ahb_access, or
 * Aeplet's /dev/sha exploit in ahbprot.c when started another way) and MEM2 protection lifted. The code
 * is found by its instructions in IOS's part of MEM2, not by address, and only that word is changed. */
/* Patches to WD in IOS's part of MEM2, found by their surroundings. data check: pass received data up in
 * every mode (mode 3 only before; not needed in mode 0). copy +4: hand the app 4 bytes more than the
 * message's stored length, which comes rounded down to a multiple of 4 and cuts a data frame's tail. */
static struct {
    const char *what;
    u32 sig[6];
    u32 patched;
    vu32 *at;
} wd_patches[] = {
    {"data check", {0xe35c0d06, 0x1affffd0, 0xebfffb45, 0xe5903000, 0xe3530003, 0x0a000224}, 0xea000224},
    {"copy +4", {0xe5953004, 0xe1530000, 0xe1a02000, 0x3a000010, 0xe5950000, 0xe51b1024}, 0xe2802004},
};

static int patch_wd(int on)
{
    if (read32(0x0d800064) != 0xFFFFFFFF && !disable_ahbprot()) {
        say("  AHBPROT is on and couldn't be turned off: can't patch WD\n");
        return 0;
    }
    write16(0x0d8b420a, 0); /* MEM2 protection off */
    int ok = 1;
    for (unsigned k = 0; k < sizeof wd_patches / sizeof *wd_patches; k++) {
        typeof(wd_patches[0]) *p = &wd_patches[k];
        int at = k == 0 ? 5 : 2; /* which word of the signature changes */
        if (!p->at) {
            for (vu32 *w = (vu32 *)0xD3400000; w < (vu32 *)0xD4000000 - 6 && !p->at; w++) {
                int m = 1;
                for (int i = 0; i < 6 && m; i++)
                    m = w[i] == p->sig[i] || (i == at && w[i] == p->patched);
                if (m) p->at = w + at;
            }
            if (!p->at) {
                say("  WD %s not found: can't patch\n", p->what);
                ok = 0;
                continue;
            }
        }
        u32 want = on ? p->patched : p->sig[at];
        if (*p->at != want) *p->at = want;
        say("  WD %s at %08x %s: now %08x\n", p->what, (unsigned)((u32)p->at & 0x1fffffff), on ? "patched" : "restored",
            (unsigned)*p->at);
        ok &= *p->at == want;
    }
    return ok;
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

/* WD's DS host mode sends beacons with no network name (beacon frame type 1). Set the chip up by hand
 * instead, with beacon frame type 0 and a real name, and stay on the air for a capture or a DS search.
 * In mode 0 WD drops data frames from a DS (it only passes them up in mode 3), so this can show a named
 * network at best; it can't carry a DS's traffic yet. */
static void wl_test(int secs)
{
    int patched = nopatch ? 0 : patch_wd(1);
    s32 fd = WD_Init(0); /* mode 0 */
    if (fd < 0) {
        say("  open in mode 0 failed (%d)\n", (int)fd);
        return;
    }
    u8 *r;
    if ((r = wl_call(fd, 0x0306, NULL, 0, 134))) hex("  version: ", r, 134);
    u8 mac[6] = {0};
    if ((r = wl_call(fd, 0x0281, NULL, 0, 12))) {
        hex("  MAC: ", r, 12);
        memcpy(mac, r + 6, 6);
    }
    wdfd = fd;
    memcpy(apmac, mac, 6);
    LWP_MutexInit(&tx_lock, false);
    LWP_MutexInit(&tcp_lock, false);
    if ((r = wl_call(fd, 0x0280, NULL, 0, 72))) hex("  all parameters: ", r, 72);
    u16 zero = 0;
    wl_setup(fd, mac, op, 0);
    /* Start.request: SSID length, SSID[32], beacon period, DTIM, channel, basic rates, rates, game info
     * length, game info. Tried in order until one is accepted. */
    struct {
        const char *what;
        u16 len, dtim, gameinfo, type;
    } v[] = {
        {"C: 9-byte name, DTIM 2, 16 bytes game info", 9, 2, 16, 0},
        {"B: as WD (32-byte name field, DTIM 2, 16 bytes game info)", 32, 2, 16, 0}, /* on air in 0.5.1 */
        {"A: 9-byte name, DTIM 1, no game info", 9, 1, 0, 0},                        /* result 4 in 0.5.0 and 0.5.1 */
        {"D: as B with WD's beacon frame type 1", 32, 2, 16, 1},
    };
    int ok = -1;
    for (unsigned i = 0; i < sizeof v / sizeof *v && ok < 0; i++) {
        say("  start %s\n", v[i].what);
        wl_call(fd, 0x0209, &v[i].type, 2, 6);
        u8 p[62] = {0};
        p[1] = v[i].len;
        memcpy(p + 2, "DS-Online", 9);
        u16 tail[] = {100, v[i].dtim, chan, 3, 3, v[i].gameinfo}; /* rates: 1 and 2 Mbit/s */
        memcpy(p + 34, tail, sizeof tail);
        if ((r = wl_call(fd, 0x0009, p, 46 + v[i].gameinfo, 6)) && !r[4] && !r[5]) ok = i;
    }
    if (ok < 0) {
        say("  no start variant was accepted\n");
        secs = 0;
    }
    if ((r = wl_call(fd, 0x02c1, NULL, 0, 40))) hex("  SSID now: ", r, 40);
    if ((r = wl_call(fd, 0x0289, NULL, 0, 8))) hex("  beacon frame type now: ", r, 8);
    say("  ON AIR at %u ms as DS-Online on channel %d (operation mode %d) for %d s: look for it on the DS now\n",
        (unsigned)ticks_to_millisecs(gettime()), chan, op, secs);
    running = 1;
    lwp_t rt;
    if (secs) LWP_CreateThread(&rt, ind_main, NULL, recv_stack, STACK, 0x50);
    lwp_t tt;
    if (secs) LWP_CreateThread(&tt, tcp_main, NULL, tcp_stack, STACK, 0x48);
    /* Once a second, send a broadcast test frame through MA-Data.Request (0x0100): a flags word (0), then
     * an Ethernet frame, which WD pads to 60 bytes. EtherType 0x88b5 is the one set aside for tests. */
    u8 eth[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    memcpy(eth + 6, mac, 6);
    eth[12] = 0x88;
    eth[13] = 0xb5;
    for (int t = 0; t < secs; t++) {
        u8 par[2 + sizeof eth] = {0};
        snprintf((char *)eth + 14, sizeof eth - 14, "DS-WiFi-Probe TX test %d", t);
        memcpy(par + 2, eth, sizeof eth);
        if (notx)
            ;
        else if (t < 3)
            wl_call(fd, 0x0100, par, sizeof par, 0);
        else { /* quietly after the first few */
            memset(wl, 0, 16);
            wl[12] = 0x01;
            wl[15] = sizeof par / 2;
            memcpy(wl + 16, par, sizeof par);
            ioctlv v = {wl, (16 + sizeof par + 31) & ~31};
            IOS_Ioctlv(fd, IOCTLV_WD_CALL_WL, 0, 1, &v);
        }
        sleep(1);
    }
    running = 0;
    usleep(20000); /* let tcp_main see running = 0 */
    for (int i = 0; i < NCONN; i++)
        if (conns[i].used) tcp_free(&conns[i], "end of test");
    for (int i = 0; i < NUDP; i++)
        if (ufls[i].used) {
            net_close(ufls[i].sock);
            ufls[i].used = 0;
        }
    say("  %d messages from the chip (WD %s)\n", frames, patched ? "patched" : "not patched");
    wl_call(fd, 0x0302, NULL, 0, 6);  /* DEV Idle */
    wl_call(fd, 0x0000, &zero, 2, 6); /* MLME Reset */
    say("  off at %u ms\n", (unsigned)ticks_to_millisecs(gettime()));
    WD_Deinit(); /* also ends a pending WD_ReceiveFrame */
    if (patched) patch_wd(0);
}

/* The beacons carry Nintendo's DS tag (vendor element 00:09:bf), which may be why a DS won't use the
 * network as an access point. Start the network with each operation mode, beacon frame type and game info
 * length, 3 seconds each, named Tmtg (mode, type, game info length) so a capture shows which drop the tag. */
static void wl_sweep(void)
{
    s32 fd = WD_Init(0);
    if (fd < 0) {
        say("  open in mode 0 failed (%d)\n", (int)fd);
        return;
    }
    u8 mac[6] = {0}, *r;
    if ((r = wl_call(fd, 0x0281, NULL, 0, 12))) memcpy(mac, r + 6, 6);
    static const u16 ops[] = {1, 0, 2, 4, 5}, types[] = {0, 2, 3}, infos[] = {16, 8, 2, 0};
    for (unsigned o = 0; o < sizeof ops / 2; o++)
        for (unsigned t = 0; t < sizeof types / 2; t++)
            for (unsigned g = 0; g < sizeof infos / 2; g++) {
                char name[16];
                snprintf(name, sizeof name, "T%u%u%02u", ops[o], types[t], infos[g]);
                wl_setup(fd, mac, ops[o], types[t]);
                u8 p[62] = {0};
                p[1] = strlen(name);
                memcpy(p + 2, name, p[1]);
                u16 tail[] = {100, 2, chan, 3, 3, infos[g]};
                memcpy(p + 34, tail, sizeof tail);
                r = wl_call(fd, 0x0009, p, 46 + infos[g], 6);
                say("  %s: start result %02x%02x at %u ms\n", name, r ? r[4] : 0xff, r ? r[5] : 0xff,
                    (unsigned)ticks_to_millisecs(gettime()));
                if (r && !r[4] && !r[5]) sleep(3);
            }
    u16 zero = 0;
    wl_call(fd, 0x0302, NULL, 0, 6);
    wl_call(fd, 0x0000, &zero, 2, 6);
    WD_Deinit();
}

int main(int argc, char **argv)
{
    /* Options, e.g. from wiiload: open | wep, ch=1|7|13, secs=N (quit after N seconds), log=IP:PORT */
    LWP_MutexInit(&io_lock, true);
#ifdef AUTOTEST_ARGS /* Dolphin can't pass arguments */
    char *targs[] = {AUTOTEST_ARGS};
    argv = targs;
    argc = sizeof targs / sizeof *targs;
#endif
    int wep = 0, secs = 0, scripted = 0, modes = 0, sendtest = 0, wltest = 0, wlsweep = 0;
    char logip[16] = "";
    int logport = 0;
    /* from 0: wiiload sends only the arguments, with no program name in front */
    for (int i = 0; i < argc; i++) {
        int known = 1;
        if (!strcmp(argv[i], "wep"))
            wep = 1;
        else if (!strcmp(argv[i], "modes"))
            modes = 1;
        else if (!strcmp(argv[i], "send"))
            sendtest = 1;
        else if (!strcmp(argv[i], "sendmodes"))
            sendtest = 2;
        else if (!strcmp(argv[i], "wl"))
            wltest = 1;
        else if (!strcmp(argv[i], "wlsweep"))
            wlsweep = 1;
        else if (!strcmp(argv[i], "patch"))
            nopatch = 0;
        else if (!strcmp(argv[i], "notx"))
            notx = 1;
        else if (!strncmp(argv[i], "op=", 3))
            op = atoi(argv[i] + 3);
        else if (!strcmp(argv[i], "open"))
            wep = 0;
        else if (!strncmp(argv[i], "ch=", 3))
            chan = atoi(argv[i] + 3);
        else if (!strncmp(argv[i], "secs=", 5))
            secs = atoi(argv[i] + 5);
        else if (!strncmp(argv[i], "log=", 4))
            sscanf(argv[i] + 4, "%15[0-9.]:%d", logip, &logport);
        else
            known = 0;
        scripted |= known;
    }
    VIDEO_Init();
    GXRModeObj *rmode = VIDEO_GetPreferredMode(NULL);
    void *xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight, rmode->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    WPAD_Init();
    PAD_Init();
#ifdef AUTOTEST
    SYS_STDIO_Report(true); /* stdout also goes to Dolphin's log */
#endif
    if (fatInitDefault()) logf = fopen("sd:/ds-wifi-probe.txt", "w");

    say("DS-WiFi-Probe %s (IOS%d v%d)\n\n", APP_VERSION, IOS_GetVersion(), IOS_GetRevision());
    say("1. Internet through the Wii's own connection (pick the LAN adapter in Wii Settings)\n");
    char ip[16] = "", mask[16] = "", gw[16] = "";
    s32 r = -1;
    for (int i = 0; i < 3 && r < 0; i++)
        r = if_config(ip, mask, gw, true);
    if (r < 0)
        say("  No connection (%d). The rest still runs.\n", (int)r);
    else {
        if (logip[0] && logport > 0) {
            udp = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
            memset(&logto, 0, sizeof logto);
            logto.sin_family = AF_INET;
            logto.sin_port = htons(logport);
            inet_aton(logip, &logto.sin_addr);
            say("DS-WiFi-Probe %s: log copy to %s:%d\n", APP_VERSION, logip, logport);
        }
        say("  IP %s, gateway %s\n", ip, gw);
        internet_check("before hosting");
    }

    if (!scripted) {
        say("\nPress A: WEP network (key %s)    1 / Y: open network    HOME: quit\n", WEP_KEY);
        u32 b = 0;
        while (!(b = buttons()))
            VIDEO_WaitVSync();
        if (b & 4) goto out;
        wep = (b & 1) != 0;
    }

    say("\n2. Taking the wireless chip\n");
    u32 kdout = 0;
    s32 kd = IOS_Open("/dev/net/kd/request", 0); /* WiiConnect24 would keep the chip busy */
    if (kd >= 0) {
        IOS_Ioctl(kd, 1, NULL, 0, &kdout, 4);
        IOS_Close(kd);
    }
    int lock = -1;
    for (int i = 0; i < 6 && lock < 0; i++) {
        lock = NCD_LockWirelessDriver();
        if (lock < 0) usleep(100000);
    }
    say("  NCD lock: %d\n", lock);

    if (sendtest) {
        if (sendtest > 1) /* sendmodes: a short try in every mode that goes on the air */
            for (int md = 1; md <= 6; md++) {
                say("\n== send in mode %d\n", md);
                send_test(wep, 3, md);
                usleep(500000);
            }
        else
            send_test(wep, secs ? secs : 20, DSCommunications);
        if (lock >= 0) NCD_UnlockWirelessDriver(lock);
        say("\nSend test done.\n");
        goto out;
    }
    if (wlsweep) {
        wl_sweep();
        if (lock >= 0) NCD_UnlockWirelessDriver(lock);
        say("\nWL test done.\n");
        goto out;
    }
    if (wltest) {
        wl_test(secs ? secs : 30);
        if (lock >= 0) NCD_UnlockWirelessDriver(lock);
        say("\nWL test done.\n");
        goto out;
    }
    if (modes) {
        make_beacon();
        sweep_modes(wep);
        if (lock >= 0) NCD_UnlockWirelessDriver(lock);
        say("\nSweep done.\n");
        goto out;
    }

    say("\n3. Which WD modes open (1 = DS, 3 = AOSS scan; the rest are unknown)\n  ");
    for (int m = 0; m <= 6; m++) {
        s32 fd = IOS_Open("/dev/net/wd/command", 0x10000 | m);
        say("mode %d: %d   ", m, (int)fd);
        if (fd >= 0) IOS_Close(fd);
        usleep(200000);
    }
    say("\n");

    say("\n4. DS host mode, %s, channel %d\n", wep ? "WEP40 key " WEP_KEY : "open", chan);
    r = WD_Init(DSCommunications);
    if (r < 0) {
        say("  WD_Init FAILED (%d)\n", (int)r);
        goto wait_quit;
    }
    WDInfo info __attribute__((aligned(32)));
    memset(&info, 0, sizeof info);
    WD_GetInfo(&info);
    say("  Wii MAC %02x:%02x:%02x:%02x:%02x:%02x, channels %04x, DS channels %04x, country %.3s\n", info.MAC[0],
        info.MAC[1], info.MAC[2], info.MAC[3], info.MAC[4], info.MAC[5], info.EnableChannelsMask,
        info.NTRallowedChannelsMask, info.CountryCode);
    say("  %.79s\n", info.version);

    /* PictoChat's mask sets the host fields; widen it until WEP reads back as set,
     * since which bit carries the privacy settings isn't documented. */
    static const u64 masks[] = {0x0003007F00000000ULL, 0x0007007F00000000ULL, 0x000F007F00000000ULL,
                                0x00FF00FF00000000ULL, 0xFFFFFFFF00000000ULL};
    WD_Config conf __attribute__((aligned(32))), back __attribute__((aligned(32)));
    for (unsigned i = 0; i < sizeof masks / sizeof *masks; i++) {
        memset(&conf, 0, sizeof conf);
        conf.mpParent.connectionTimeout = 4;
        conf.mpParent.beaconPeriod = 0xC8;
        conf.mpParent.maxNodes = 0xF;
        conf.mpParent.authAlgorithm = 0; /* open system: what the DS uses with WEP */
        conf.mpParent.channel = chan;
        if (wep) {
            conf.mpParent.mpParent_privacy.mode = 1;
            conf.mpParent.mpParent_privacy.wep40.keyId = 0;
            memcpy(conf.mpParent.mpParent_privacy.wep40.key[0], WEP_KEY, 5);
        }
        u64 m __attribute__((aligned(32))) = masks[i];
        s32 sr = WD_SetConfig(&conf, m);
        memset(&back, 0, sizeof back);
        u64 all __attribute__((aligned(32))) = 0xFFFFFFFFFFFFFFFFULL;
        s32 gr = WD_GetConfig(&back, all);
        say("  config mask %08x: set %d, read %d, channel %u, auth %u, privacy mode %u\n", (unsigned)(masks[i] >> 32),
            (int)sr, (int)gr, back.mpParent.channel, back.mpParent.authAlgorithm, back.mpParent.mpParent_privacy.mode);
        if (sr >= 0 && (!wep || back.mpParent.mpParent_privacy.mode == 1)) break;
    }
    if (wep && back.mpParent.mpParent_privacy.mode != 1) say("  WEP did NOT stick; the network will be open.\n");

    running = 1;
    lwp_t rt, nt;
    LWP_CreateThread(&rt, recv_main, NULL, recv_stack, STACK, 0x50);
    LWP_CreateThread(&nt, note_main, NULL, note_stack, STACK, 0x50);
    make_beacon();
    WD_ChangeBeacon((u16)(ticks_to_microsecs(gettick()) / 64), beacon, sizeof beacon);
    WD_SetLinkState(1);
    for (int i = 0; i < 500 && WD_GetLinkState() == 0; i++)
        usleep(1000);
    say("  link state: %d (1 = on the air)\n", WD_GetLinkState());
    if (r >= 0 && ip[0]) internet_check("while hosting");

    say("\n5. Now on the DS:\n"
        "  - PictoChat: Chat Room %c should be listed (proves the Wii is broadcasting).\n"
        "  - Nintendo WFC Settings > Connection 1 > Search for an Access Point:\n"
        "    is there a network? What's it called? Pick it%s and Test Connection.\n"
        "  JOINED / FRAME lines below are what we're looking for. HOME quits.\n\n",
        'A' + beacon[0x14], wep ? " (WEP key " WEP_KEY ")" : "");
    u64 start = gettime(), last = start, refreshed = start;
    while (!(buttons() & 4) && !(secs && ticks_to_secs(gettime() - start) >= (u32)secs)) {
        if (ticks_to_millisecs(gettime() - refreshed) >= 200) { /* like PictoChat's DS Room */
            refreshed = gettime();
            WD_ChangeBeacon((u16)(ticks_to_microsecs(gettick()) / 64), beacon, sizeof beacon);
        }
        if (ticks_to_secs(gettime() - last) >= 30) {
            last = gettime();
            say("  ...%d joined, %d left, %d frames so far\n", joins, leaves, frames);
        }
        VIDEO_WaitVSync();
    }
    running = 0;
    WD_SetLinkState(0);
    say("\nDone: %d joined, %d left, %d frames. Log: sd:/ds-wifi-probe.txt\n", joins, leaves, frames);
    WD_Deinit();
    if (lock >= 0) NCD_UnlockWirelessDriver(lock);
    goto out;

wait_quit:
    say("\nHOME quits.\n");
    while (!(buttons() & 4))
        VIDEO_WaitVSync();
out:
    if (logf) fclose(logf);
    return 0;
}
