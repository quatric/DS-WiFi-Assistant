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
#include "wd.h"

#define WEP_KEY "abcde"   /* WEP40: 5 characters */
#define CHANNEL 7         /* a channel WD allows for DS mode (1, 7 or 13) */
#define STACK 0x8000

static FILE *logf;
static volatile int running;
static volatile int joins, leaves, frames;

static void say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    if (logf) { fputs(line, logf); fflush(logf); }
}

static void hex(const char *label, const u8 *p, int n)
{
    say("%s", label);
    for (int i = 0; i < n; i++) say("%02x%s", p[i], (i & 15) == 15 && i + 1 < n ? "\n   " : " ");
    say("\n");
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
static void internet_check(const char *when)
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
    beacon[0x14] = 0;  /* room A */
    beacon[0x15] = 1;  /* users */
    memcpy(beacon + 0x16, &unk1, 2);
}

int main(int argc, char **argv)
{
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
    else { say("  IP %s, gateway %s\n", ip, gw); internet_check("before hosting"); }

    say("\nPress A: WEP network (key %s)    1 / Y: open network    HOME: quit\n", WEP_KEY);
    u32 b = 0;
    while (!(b = buttons())) VIDEO_WaitVSync();
    if (b & 4) goto out;
    int wep = (b & 1) != 0;

    say("\n2. Taking the wireless chip\n");
    u32 kdout = 0;
    s32 kd = IOS_Open("/dev/net/kd/request", 0);  /* WiiConnect24 would keep the chip busy */
    if (kd >= 0) { IOS_Ioctl(kd, 1, NULL, 0, &kdout, 4); IOS_Close(kd); }
    int lock = -1;
    for (int i = 0; i < 6 && lock < 0; i++) { lock = NCD_LockWirelessDriver(); if (lock < 0) usleep(100000); }
    say("  NCD lock: %d\n", lock);

    say("\n3. Which WD modes open (1 = DS, 3 = AOSS scan; the rest are unknown)\n  ");
    for (int m = 0; m <= 6; m++) {
        s32 fd = IOS_Open("/dev/net/wd/command", 0x10000 | m);
        say("mode %d: %d   ", m, (int)fd);
        if (fd >= 0) IOS_Close(fd);
        usleep(200000);
    }
    say("\n");

    say("\n4. DS host mode, %s, channel %d\n", wep ? "WEP40 key " WEP_KEY : "open", CHANNEL);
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
        conf.mpParent.channel = CHANNEL;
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
        "  - PictoChat: Chat Room A should be listed (proves the Wii is broadcasting).\n"
        "  - Nintendo WFC Settings > Connection 1 > Search for an Access Point:\n"
        "    is there a network? What's it called? Pick it%s and Test Connection.\n"
        "  JOINED / FRAME lines below are what we're looking for. HOME quits.\n\n",
        wep ? " (WEP key " WEP_KEY ")" : "");
    u64 last = gettime();
    while (!(buttons() & 4)) {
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
