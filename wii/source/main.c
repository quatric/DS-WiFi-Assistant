/* DS-WiFi-Assistant for Wii: shares the Wii's wired Internet connection (Wii LAN Adapter) with a
 * Nintendo DS over an open Wi-Fi network named DS-Online, for Nintendo WFC replacement servers. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gccore.h>
#include <network.h>
#include <fat.h>
#include <wiiuse/wpad.h>
#include <input_wii.h>
#include <wiiupdate.h>
#include "wd.h"
#include "net.h"

#define CHANNEL 1

static u32 buttons(void)
{
    INPUT_Update();
    return INPUT_ButtonsDown();
}

static void at(int row, const char *fmt, ...)
{
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("\x1b[%d;0H%-70s", row, line); /* padded, so a shorter line covers a longer one */
}

/* The Wii's chosen connection in config.dat (3 slots of 2332 bytes after an 8-byte header; flags byte
   first: bit 7 = selected, bit 0 = wired). 1 if it's wireless, 0 if wired, -1 if unknown. A wireless
   connection takes the chip the DS network needs, and the DS gets 51200. */
static int uses_wifi(void)
{
    static u8 cfg[7008] __attribute__((aligned(32)));
    int r = -1;
    if (ISFS_Initialize() < 0) return -1;
    s32 fd = ISFS_Open("/shared2/sys/net/02/config.dat", ISFS_OPEN_READ);
    if (fd >= 0) {
        if (ISFS_Read(fd, cfg, 7004) == 7004)
            for (int i = 0; i < 3; i++) {
                u8 f = cfg[8 + i * 2332];
                if (f & 0x80) {
                    r = !(f & 1);
                    break;
                }
            }
        ISFS_Close(fd);
    }
    ISFS_Deinitialize();
    return r;
}

static void wait_home(void)
{
    at(26, "Press HOME to return to the Homebrew Channel.");
    while (!(buttons() & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME)))
        VIDEO_WaitVSync();
}

/* Crash reports go here, only if the user presses A after a crash */
#define CRASH_DSN "https://53965e09c55e2355f127b74e4671a95c@o107347.ingest.us.sentry.io/4512624645963776"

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
    if (rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();
    INPUT_Init();
    fatInitDefault();

    printf("\x1b[2J\x1b[2;0HDS-WiFi-Assistant for Wii %s\n\n", APP_VERSION);
    WIIUPDATE_SetAppPath(argc > 0 ? argv[0] : NULL);
    /* after a crash, ask whether to send the report; nothing is sent unless A is pressed */
    WIIUPDATE_CrashInit("DS-WiFi-Assistant", APP_VERSION, CRASH_DSN, NULL);
    WIIUPDATE_CrashConsole(buttons);
    WIIUPDATE_SetAssetName("Wii"); /* the release also carries the Mac and Linux versions */
    if (WIIUPDATE_CheckConsole("quatric", "DS-WiFi-Assistant", APP_VERSION, buttons) == WIIUPDATE_UPDATED) return 0;

    printf("\x1b[2J");
    at(2, "DS-WiFi-Assistant for Wii %s", APP_VERSION);
    if (uses_wifi() == 1) {
        at(4, "Your Wii is set to go online over Wi-Fi, but its Wi-Fi is needed");
        at(5, "for the DS network. Use a wired connection instead:");
        at(7, " 1. Plug the Wii LAN Adapter into a USB port on the back of the Wii.");
        at(8, " 2. Go to Wii Settings > Internet > Connection Settings.");
        at(9, " 3. Pick an empty connection, choose Wired Connection, and run the test.");
        at(10, " 4. Select that connection, then open this app again.");
        wait_home();
        return 0;
    }
    at(4, "Connecting to the Internet...");
    char ip[16] = "", mask[16] = "", gw[16] = "";
    s32 r = if_config(ip, mask, gw, true);
    if (r < 0) {
        at(4, "The Wii couldn't connect to the Internet.");
        at(6, "This needs a wired connection: plug in the Wii LAN Adapter, then set it up");
        at(7, "and pick it in Wii Settings > Internet > Connection Settings.");
        wait_home();
        return 0;
    }
    at(4, "Internet: connected (%s)", ip);

    /* The wireless chip has to be free for WD; NCD gives it up while this runs. */
    int lock = -1;
    for (int i = 0; i < 6 && lock < 0; i++) {
        lock = NCD_LockWirelessDriver();
        if (lock < 0) usleep(100000);
    }
    if (net_start(CHANNEL) < 0) {
        at(6, "The Wii's Wi-Fi couldn't start the network for the DS.");
        if (lock >= 0) NCD_UnlockWirelessDriver(lock);
        wait_home();
        return 0;
    }
    at(5, "Network for the DS: DS-Online (open, channel %d) is on", CHANNEL);

    at(8, "How to connect your DS (you only do this once):");
    at(10, " 1. In a DS game with Nintendo WFC, open Nintendo WFC Settings,");
    at(11, "    then Nintendo Wi-Fi Connection Settings.");
    at(12, " 2. Pick an empty connection and choose Manual Setup.");
    at(13, " 3. Access Point SSID: DS-Online      WEP Key: leave it blank");
    at(14, "    Leave Auto-obtain IP address and Auto-obtain DNS on Yes.");
    at(15, " 4. Save the settings. The DS tests the connection.");
    at(17, "Then play online as usual. Leave this running while you play.");
    at(24, "Press HOME to turn the network off and quit.");

    for (;;) {
        u32 b = buttons();
        if (b & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME)) break;
        const char *st = net_st.online      ? "Status: your DS is online"
                         : net_st.addressed ? "Status: your DS is connected, going online..."
                         : net_st.joined    ? "Status: your DS joined, getting an address..."
                                            : "Status: waiting for your DS...";
        at(20, "%s", st);
        VIDEO_WaitVSync();
    }

    at(20, "Turning the network off...");
    net_stop();
    if (lock >= 0) NCD_UnlockWirelessDriver(lock);
    return 0;
}
