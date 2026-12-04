/* DS-WiFi-Probe: finds out, on a real Wii, whether its DS wireless mode (WD) can
 * be a Wi-Fi network a Nintendo DS joins for Nintendo WFC, while the Wii stays
 * online through a USB LAN adapter. It only reports; it shares nothing yet.
 * Everything shown is also written to sd:/ds-wifi-probe.txt.
 * The WD bring-up follows PictoChat-Client's DS Room (based on PiictoChat and
 * libWD by Abdelali221). GPLv3, like libWD. */
#include <stdarg.h>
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

bool disable_ahbprot(void);  /* source/ahbprot.c */

#define WEP_KEY "abcde"   /* WEP40: 5 characters */
#define STACK 0x8000

static FILE *logf;
static int chan = 1;  /* a channel WD allows for DS mode; PictoChat's room A is on 1 */
static int op = 5;  /* op=N: chip operation mode in wl; 5 sends plain access point beacons, 1 (WD's) adds Nintendo's DS tag */
static int nopatch = 1, notx;  /* patch: patch WD's data check (not needed in mode 0); notx: send no test frames */
static s32 udp = -1;  /* log=IP:PORT also sends every line there over UDP, for runs started with wiiload */
static struct sockaddr_in logto;
static mutex_t io_lock = LWP_MUTEX_NULL;  /* libogc's network calls aren't safe from two threads at once */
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
    if (logf) { fputs(line, logf); fflush(logf); }
    if (udp >= 0) net_sendto(udp, line, strlen(line), 0, (struct sockaddr *)&logto, 8);  /* IOS wants 8, not sizeof */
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
#ifdef AUTOTEST  /* for Dolphin: pick WEP after 2 s, quit 15 s later */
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
    if (!h || !h->h_addr_list || !h->h_addr_list[0]) { say("  Internet %s: DNS lookup FAILED\n", when); return; }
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
    if (n <= 0) { say("  Internet %s: no reply\n", when); return; }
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
        if (len < 0) { usleep(1000); continue; }
        frames++;
        if (frames <= 30) {  /* the first ones are what matter; don't flood the screen */
            say("FRAME #%d, %d bytes\n", frames, (int)len);
            hex("   ", recv_buf, len < 64 ? len : 64);
        }
    }
    return arg;
}

/* In mode 0 WD passes everything the chip reports (indications, data frames included) whole to
 * RecvNotification (0x8001), not to RecvFrame. Log what arrives. */
static void *ind_main(void *arg)
{
    while (running) {
        s32 r = WD_RecvNotification(recv_buf, sizeof recv_buf);
        if (!running) break;
        if (r < 0) { usleep(1000); continue; }
        if (recv_buf[12] == 0x00 && recv_buf[13] == 0x8c) continue;  /* one per beacon sent */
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
        if (ret != 0) { usleep(1000); continue; }
        s32 type;
        memcpy(&type, note, 4);
        u8 *m = note + 8;
        u16 aid = note[0xE] << 8 | note[0xF];
        if (type == 0) joins++; else if (type == 1) leaves++;
        say("%s: %02x:%02x:%02x:%02x:%02x:%02x (aid %u, type %d)\n", type == 0 ? "JOINED" : type == 1 ? "LEFT" : "NOTICE",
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
    u16 unk0 = 0x0801, status = 0x4823 /* pseudo parent: nobody in the room yet */, unk1 = 0x0400, rid = gettick() & 0xFFFF;
    memset(beacon, 0, sizeof beacon);
    memcpy(beacon + 0, &header, 4);
    memcpy(beacon + 0xA, &unk0, 2);
    memcpy(beacon + 0xC, &id_2, 4);
    memcpy(beacon + 0x10, &status, 2);
    memcpy(beacon + 0x12, &rid, 2);
    beacon[0x14] = chan == 1 ? 0 : chan == 7 ? 1 : 2;  /* PictoChat: room A on 1, B on 7, C on 13 */
    beacon[0x15] = 1;  /* users */
    memcpy(beacon + 0x16, &unk1, 2);
}

/* For each WD mode: read its settings, give it a network name (the only name field WD has is the
 * station side's), put it on the air for 6 s and say when, so a capture can be lined up with it. */
static void sweep_modes(int wep)
{
    for (int m = 0; m <= 6; m++) {
        say("\n== mode %d\n", m);
        s32 r = WD_Init(m);
        if (r < 0) { say("  open failed (%d)\n", (int)r); continue; }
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
        u64 m1 __attribute__((aligned(32))) = 0x0003007F00150000ULL;  /* host fields + station name, length, privacy */
        u64 m2 __attribute__((aligned(32))) = 0x0003007F00000000ULL;  /* host fields only, as PictoChat */
        s32 sr = WD_SetConfig(&c, m1);
        say("  set config with name: %d\n", (int)sr);
        if (sr < 0) say("  set config without name: %d\n", (int)WD_SetConfig(&c, m2));
        if (m == 1) WD_ChangeBeacon((u16)(ticks_to_microsecs(gettick()) / 64), beacon, sizeof beacon);
        say("  set link state: %d\n", (int)WD_SetLinkState(1));
        for (int i = 0; i < 1000 && WD_GetLinkState() == 0; i++) usleep(1000);
        say("  ON AIR at %u ms, link state %d\n", (unsigned)ticks_to_millisecs(gettime()), WD_GetLinkState());
        sleep(6);
        WD_SetLinkState(0);
        for (int i = 0; i < 1000 && WD_GetLinkState() == 1; i++) usleep(1000);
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
    static const u8 tail[] = { 0x01, 4, 0x82, 0x84, 0x8b, 0x96, 0x03, 1, 0 };
    int n = 0;
    memset(frame, 0, sizeof frame);
    frame[n++] = 0x80; frame[n++] = 0;          /* beacon */
    n += 2;                                     /* duration */
    memset(frame + n, 0xff, 6); n += 6;         /* to everyone */
    memcpy(frame + n, mac, 6); n += 6;          /* from the Wii */
    memcpy(frame + n, mac, 6); n += 6;          /* network id = the Wii's MAC, like its DS beacons */
    n += 2;                                     /* sequence */
    n += 8;                                     /* timestamp */
    frame[n++] = 0x64; frame[n++] = 0;          /* every 100 TU (little endian on air) */
    frame[n++] = wep ? 0x31 : 0x21; frame[n++] = 0;  /* ESS, short preamble, + privacy for WEP */
    frame[n++] = 0; frame[n++] = 9; memcpy(frame + n, "DS-Online", 9); n += 9;
    memcpy(frame + n, tail, sizeof tail); n += sizeof tail;
    frame[n - 1] = chan;
    return n;
}

static void send_test(int wep, int secs, int mode)
{
    s32 r = WD_Init(mode);
    if (r < 0) { say("  WD_Init failed (%d)\n", (int)r); return; }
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
    for (int i = 0; i < 1000 && WD_GetLinkState() == 0; i++) usleep(1000);
    say("  DS host on air, link state %d\n", WD_GetLinkState());
    running = 1;
    lwp_t rt, nt;
    LWP_CreateThread(&rt, recv_main, NULL, recv_stack, STACK, 0x50);
    LWP_CreateThread(&nt, note_main, NULL, note_stack, STACK, 0x50);
    int n = make_named_beacon(info.MAC, wep);
    /* 1: the whole 802.11 frame   2: without the 24-byte header   3: header without the 2-byte frame control */
    struct { const char *name; int off; } v[] = { { "whole frame", 0 }, { "body only", 24 }, { "no frame control", 2 } };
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
    wl[12] = cmd >> 8; wl[13] = cmd;
    wl[15] = parlen / 2;
    if (parlen) memcpy(wl + 16, par, parlen);
    u8 *rep = wl + req;
    if (replen) { rep[0] = cmd >> 8; rep[1] = cmd; rep[3] = (replen - 3) / 2; rep[5] = 3; }  /* as WD fills it in */
    ioctlv v = { wl, (req + replen + 31) & ~31 };
    s32 r = IOS_Ioctlv(fd, IOCTLV_WD_CALL_WL, 0, 1, &v);
    say("  WL %04x: ioctl %d, result %02x%02x\n", cmd, (int)r, rep[4], rep[5]);
    return r < 0 ? NULL : rep;
}

/* IOS58's WD passes a received data frame (MA-DATA.Indicate) up only in mode 3: after "cmp mode, #3" it
 * has "beq" to its data handler (0x13eb1338 in its ELF). Turning that into "b" sends the frames to the
 * app's WD_ReceiveFrame in mode 0 too. Writing IOS memory needs AHBPROT off (meta.xml's ahb_access, or
 * Aeplet's /dev/sha exploit in ahbprot.c when started another way) and MEM2 protection lifted. The code
 * is found by its instructions in IOS's part of MEM2, not by address, and only that word is changed. */
static vu32 *wd_check;
static int patch_wd(int on)
{
    static const u32 sig[] = { 0xe35c0d06, 0x1affffd0, 0xebfffb45, 0xe5903000, 0xe3530003, 0x0a000224 };
    const u32 orig = sig[5], patched = 0xea000224;
    if (read32(0x0d800064) != 0xFFFFFFFF && !disable_ahbprot()) { say("  AHBPROT is on and couldn't be turned off: can't patch WD\n"); return 0; }
    u16 prot = read16(0x0d8b420a);
    write16(0x0d8b420a, 0);  /* MEM2 protection off */
    if (!wd_check) {
        say("  MEM2 protection %04x -> %04x; at 0x13eb1338: %08x\n", prot, read16(0x0d8b420a), (unsigned)*(vu32 *)0xD3EB1338);
        for (vu32 *w = (vu32 *)0xD3400000; w < (vu32 *)0xD4000000 - 6 && !wd_check; w++)
            if (w[0] == sig[0] && w[1] == sig[1] && w[2] == sig[2] && w[3] == sig[3] && w[4] == sig[4]
                && (w[5] == orig || w[5] == patched)) wd_check = w + 5;
        if (!wd_check) { say("  WD's data check not found in 0x13400000-0x14000000: can't patch\n"); return 0; }
        say("  WD's data check found at %08x\n", (unsigned)((u32)wd_check & 0x1fffffff));
    }
    u32 want = on ? patched : orig;
    if (*wd_check != want) *wd_check = want;
    say("  WD data check %s: now %08x\n", on ? "patched" : "restored", (unsigned)*wd_check);
    return *wd_check == want;
}

/* WD's host setup by hand, with a name instead of the DS IDs. */
static void wl_setup(s32 fd, const u8 *mac, u16 op, u16 type)
{
    u16 setup[][4] = {  /* command, parameter count, parameters: WD's host setup, with a name instead of the DS IDs */
        { 0x0302, 0 },             /* DEV Idle */
        { 0x0204, 1, op },         /* operation mode (WD: 1, DS host) */
        { 0x0205, 2, 3, 1 },       /* rate, as WD */
        { 0x0202, 2, 7, 4 },       /* retry limits, as WD */
        { 0x020e, 1, 1 },          /* short preamble, as WD */
        { 0x0209, 1, type },       /* beacon frame type (WD uses 1, whose beacons have no name) */
        { 0x020a, 1, 1 },          /* answer probe requests */
        { 0x020c, 1, 0xff00 },     /* active zone, as WD */
        { 0x0212, 1, 4 },          /* up to 4 clients */
        { 0x0206, 1, 0 },          /* WEP off */
        { 0x020f, 1, 0 },          /* open system authentication */
        { 0x0303, 0 },             /* DEV Class1 */
        { 0x0216, 1, 0 },          /* interference mode off, as WD */
    };
    wl_call(fd, 0x0201, (void *)mac, 6, 6);  /* MAC address back as read, as WD sets it first */
    u8 mask[32] = { 0 };  /* SSID mask: compare the whole name (WD compares only the 8 bytes of DS IDs) */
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
    s32 fd = WD_Init(0);  /* mode 0 */
    if (fd < 0) { say("  open in mode 0 failed (%d)\n", (int)fd); return; }
    u8 *r;
    if ((r = wl_call(fd, 0x0306, NULL, 0, 134))) hex("  version: ", r, 134);
    u8 mac[6] = { 0 };
    if ((r = wl_call(fd, 0x0281, NULL, 0, 12))) { hex("  MAC: ", r, 12); memcpy(mac, r + 6, 6); }
    if ((r = wl_call(fd, 0x0280, NULL, 0, 72))) hex("  all parameters: ", r, 72);
    u16 zero = 0;
    wl_setup(fd, mac, op, 0);
    /* Start.request: SSID length, SSID[32], beacon period, DTIM, channel, basic rates, rates, game info
     * length, game info. Tried in order until one is accepted. */
    struct { const char *what; u16 len, dtim, gameinfo, type; } v[] = {
        { "C: 9-byte name, DTIM 2, 16 bytes game info", 9, 2, 16, 0 },
        { "B: as WD (32-byte name field, DTIM 2, 16 bytes game info)", 32, 2, 16, 0 },  /* on air in 0.5.1 */
        { "A: 9-byte name, DTIM 1, no game info", 9, 1, 0, 0 },  /* result 4 in 0.5.0 and 0.5.1 */
        { "D: as B with WD's beacon frame type 1", 32, 2, 16, 1 },
    };
    int ok = -1;
    for (unsigned i = 0; i < sizeof v / sizeof *v && ok < 0; i++) {
        say("  start %s\n", v[i].what);
        wl_call(fd, 0x0209, &v[i].type, 2, 6);
        u8 p[62] = { 0 };
        p[1] = v[i].len;
        memcpy(p + 2, "DS-Online", 9);
        u16 tail[] = { 100, v[i].dtim, chan, 3, 3, v[i].gameinfo };  /* rates: 1 and 2 Mbit/s */
        memcpy(p + 34, tail, sizeof tail);
        if ((r = wl_call(fd, 0x0009, p, 46 + v[i].gameinfo, 6)) && !r[4] && !r[5]) ok = i;
    }
    if (ok < 0) { say("  no start variant was accepted\n"); secs = 0; }
    if ((r = wl_call(fd, 0x02c1, NULL, 0, 40))) hex("  SSID now: ", r, 40);
    if ((r = wl_call(fd, 0x0289, NULL, 0, 8))) hex("  beacon frame type now: ", r, 8);
    say("  ON AIR at %u ms as DS-Online on channel %d (operation mode %d) for %d s: look for it on the DS now\n",
        (unsigned)ticks_to_millisecs(gettime()), chan, op, secs);
    running = 1;
    lwp_t rt;
    if (secs) LWP_CreateThread(&rt, ind_main, NULL, recv_stack, STACK, 0x50);
    /* Once a second, send a broadcast test frame through MA-Data.Request (0x0100): a flags word (0), then
     * an Ethernet frame, which WD pads to 60 bytes. EtherType 0x88b5 is the one set aside for tests. */
    u8 eth[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    memcpy(eth + 6, mac, 6);
    eth[12] = 0x88; eth[13] = 0xb5;
    for (int t = 0; t < secs; t++) {
        u8 par[2 + sizeof eth] = { 0 };
        snprintf((char *)eth + 14, sizeof eth - 14, "DS-WiFi-Probe TX test %d", t);
        memcpy(par + 2, eth, sizeof eth);
        if (notx) ;
        else if (t < 3) wl_call(fd, 0x0100, par, sizeof par, 0);
        else {  /* quietly after the first few */
            memset(wl, 0, 16); wl[12] = 0x01; wl[15] = sizeof par / 2; memcpy(wl + 16, par, sizeof par);
            ioctlv v = { wl, (16 + sizeof par + 31) & ~31 };
            IOS_Ioctlv(fd, IOCTLV_WD_CALL_WL, 0, 1, &v);
        }
        sleep(1);
    }
    running = 0;
    say("  %d messages from the chip (WD %s)\n", frames, patched ? "patched" : "not patched");
    wl_call(fd, 0x0302, NULL, 0, 6);   /* DEV Idle */
    wl_call(fd, 0x0000, &zero, 2, 6);  /* MLME Reset */
    say("  off at %u ms\n", (unsigned)ticks_to_millisecs(gettime()));
    WD_Deinit();  /* also ends a pending WD_ReceiveFrame */
    if (patched) patch_wd(0);
}

/* The beacons carry Nintendo's DS tag (vendor element 00:09:bf), which may be why a DS won't use the
 * network as an access point. Start the network with each operation mode, beacon frame type and game info
 * length, 3 seconds each, named Tmtg (mode, type, game info length) so a capture shows which drop the tag. */
static void wl_sweep(void)
{
    s32 fd = WD_Init(0);
    if (fd < 0) { say("  open in mode 0 failed (%d)\n", (int)fd); return; }
    u8 mac[6] = { 0 }, *r;
    if ((r = wl_call(fd, 0x0281, NULL, 0, 12))) memcpy(mac, r + 6, 6);
    static const u16 ops[] = { 1, 0, 2, 4, 5 }, types[] = { 0, 2, 3 }, infos[] = { 16, 8, 2, 0 };
    for (unsigned o = 0; o < sizeof ops / 2; o++)
        for (unsigned t = 0; t < sizeof types / 2; t++)
            for (unsigned g = 0; g < sizeof infos / 2; g++) {
                char name[16];
                snprintf(name, sizeof name, "T%u%u%02u", ops[o], types[t], infos[g]);
                wl_setup(fd, mac, ops[o], types[t]);
                u8 p[62] = { 0 };
                p[1] = strlen(name);
                memcpy(p + 2, name, p[1]);
                u16 tail[] = { 100, 2, chan, 3, 3, infos[g] };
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
#ifdef AUTOTEST_ARGS  /* Dolphin can't pass arguments */
    char *targs[] = { AUTOTEST_ARGS };
    argv = targs;
    argc = sizeof targs / sizeof *targs;
#endif
    int wep = 0, secs = 0, scripted = 0, modes = 0, sendtest = 0, wltest = 0, wlsweep = 0;
    char logip[16] = "";
    int logport = 0;
    /* from 0: wiiload sends only the arguments, with no program name in front */
    for (int i = 0; i < argc; i++) {
        int known = 1;
        if (!strcmp(argv[i], "wep")) wep = 1;
        else if (!strcmp(argv[i], "modes")) modes = 1;
        else if (!strcmp(argv[i], "send")) sendtest = 1;
        else if (!strcmp(argv[i], "sendmodes")) sendtest = 2;
        else if (!strcmp(argv[i], "wl")) wltest = 1;
        else if (!strcmp(argv[i], "wlsweep")) wlsweep = 1;
        else if (!strcmp(argv[i], "patch")) nopatch = 0;
        else if (!strcmp(argv[i], "notx")) notx = 1;
        else if (!strncmp(argv[i], "op=", 3)) op = atoi(argv[i] + 3);
        else if (!strcmp(argv[i], "open")) wep = 0;
        else if (!strncmp(argv[i], "ch=", 3)) chan = atoi(argv[i] + 3);
        else if (!strncmp(argv[i], "secs=", 5)) secs = atoi(argv[i] + 5);
        else if (!strncmp(argv[i], "log=", 4)) sscanf(argv[i] + 4, "%15[0-9.]:%d", logip, &logport);
        else known = 0;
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
    SYS_STDIO_Report(true);  /* stdout also goes to Dolphin's log */
#endif
    if (fatInitDefault()) logf = fopen("sd:/ds-wifi-probe.txt", "w");

    say("DS-WiFi-Probe %s (IOS%d v%d)\n\n", APP_VERSION, IOS_GetVersion(), IOS_GetRevision());
    say("1. Internet through the Wii's own connection (pick the LAN adapter in Wii Settings)\n");
    char ip[16] = "", mask[16] = "", gw[16] = "";
    s32 r = -1;
    for (int i = 0; i < 3 && r < 0; i++) r = if_config(ip, mask, gw, true);
    if (r < 0) say("  No connection (%d). The rest still runs.\n", (int)r);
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
        while (!(b = buttons())) VIDEO_WaitVSync();
        if (b & 4) goto out;
        wep = (b & 1) != 0;
    }

    say("\n2. Taking the wireless chip\n");
    u32 kdout = 0;
    s32 kd = IOS_Open("/dev/net/kd/request", 0);  /* WiiConnect24 would keep the chip busy */
    if (kd >= 0) { IOS_Ioctl(kd, 1, NULL, 0, &kdout, 4); IOS_Close(kd); }
    int lock = -1;
    for (int i = 0; i < 6 && lock < 0; i++) { lock = NCD_LockWirelessDriver(); if (lock < 0) usleep(100000); }
    say("  NCD lock: %d\n", lock);

    if (sendtest) {
        if (sendtest > 1)  /* sendmodes: a short try in every mode that goes on the air */
            for (int md = 1; md <= 6; md++) { say("\n== send in mode %d\n", md); send_test(wep, 3, md); usleep(500000); }
        else send_test(wep, secs ? secs : 20, DSCommunications);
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
    if (r < 0) { say("  WD_Init FAILED (%d)\n", (int)r); goto wait_quit; }
    WDInfo info __attribute__((aligned(32)));
    memset(&info, 0, sizeof info);
    WD_GetInfo(&info);
    say("  Wii MAC %02x:%02x:%02x:%02x:%02x:%02x, channels %04x, DS channels %04x, country %.3s\n",
        info.MAC[0], info.MAC[1], info.MAC[2], info.MAC[3], info.MAC[4], info.MAC[5],
        info.EnableChannelsMask, info.NTRallowedChannelsMask, info.CountryCode);
    say("  %.79s\n", info.version);

    /* PictoChat's mask sets the host fields; widen it until WEP reads back as set,
     * since which bit carries the privacy settings isn't documented. */
    static const u64 masks[] = { 0x0003007F00000000ULL, 0x0007007F00000000ULL, 0x000F007F00000000ULL,
                                 0x00FF00FF00000000ULL, 0xFFFFFFFF00000000ULL };
    WD_Config conf __attribute__((aligned(32))), back __attribute__((aligned(32)));
    for (unsigned i = 0; i < sizeof masks / sizeof *masks; i++) {
        memset(&conf, 0, sizeof conf);
        conf.mpParent.connectionTimeout = 4;
        conf.mpParent.beaconPeriod = 0xC8;
        conf.mpParent.maxNodes = 0xF;
        conf.mpParent.authAlgorithm = 0;  /* open system: what the DS uses with WEP */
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
        say("  config mask %08x: set %d, read %d, channel %u, auth %u, privacy mode %u\n",
            (unsigned)(masks[i] >> 32), (int)sr, (int)gr, back.mpParent.channel,
            back.mpParent.authAlgorithm, back.mpParent.mpParent_privacy.mode);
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
    for (int i = 0; i < 500 && WD_GetLinkState() == 0; i++) usleep(1000);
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
        if (ticks_to_millisecs(gettime() - refreshed) >= 200) {  /* like PictoChat's DS Room */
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
    while (!(buttons() & 4)) VIDEO_WaitVSync();
out:
    if (logf) fclose(logf);
    return 0;
}
