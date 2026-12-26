# DS-WiFi-Assistant

Get your Nintendo DS online by sharing your computer's internet over a Wi-Fi network the DS can join.
The DS only supports open networks and WEP, which modern phones and computers no longer offer, so this
app makes one for you.

| Computer | Network it makes | Needs |
|---|---|---|
| **Mac** | Open (no password) | Internet over Ethernet or an iPhone USB cable |
| **Linux / Raspberry Pi** | WEP (password) | Internet over Ethernet, or a second Wi-Fi adapter |
| Windows | Coming soon | |
| **Wii** | Open (no password) | The Wii LAN Adapter (wired internet) |

## Other devices
The network isn't tied to the DS: it's an ordinary hotspot, so any device that can join an open (Mac, Wii) or WEP
(Linux) network can use it, such as a DSi, a 3DS, or an older phone or laptop. Nothing filters by device, and up to 91
devices get an address. Newer phones and computers often hide or refuse open and WEP networks. If a device can't
see it, that's the device, not the app.

## Mac

Runs on OS X 10.9 Mavericks and later, on Intel and Apple Silicon Macs.

1. Download **DS-WiFi-Assistant-macOS.zip** from the [latest release](../../releases/latest) and open it.
2. Drag **DS-WiFi-Assistant** into your Applications folder and open it.
   - If macOS says it can't check the app: open **System Settings > Privacy & Security**, scroll down,
     click **Open Anyway** next to DS-WiFi-Assistant, and confirm. You only do this once.
3. Plug in Ethernet (or your iPhone with a USB cable and turn on Personal Hotspot).
4. Click **Start Hotspot** and enter your Mac password.
5. On the DS: **Nintendo WFC Settings > Connection 1 > Search for an Access Point**, pick **DS-Online**.
6. Click **Stop Hotspot** (or quit the app) when you're done. Your Mac's Wi-Fi reconnects by itself.

Notes:
- The network is open while it's on, so anyone nearby can use it. Turn it off when you're done playing.
- Devices get YAWFC's DNS server (95.217.72.119) so DS online games reach working servers.
  It's filled in for you; to use a different service, change the **DNS server** box before starting.
- This uses a part of macOS that Apple doesn't document, so a future macOS update could break it.
  Older versions of OS X may not have it; the app tells you if yours doesn't.
- When a new version is out, the app offers to update itself when it opens.

## Linux / Raspberry Pi

1. Install the tools it uses (Raspberry Pi OS, Debian, Ubuntu):
   ```bash
   sudo apt install hostapd dnsmasq iptables python3-gi gir1.2-gtk-3.0
   ```
2. Download **ds_wifi_assistant.py** from the [latest release](../../releases/latest) and open it:
   ```bash
   python3 ~/Downloads/ds_wifi_assistant.py
   ```
3. Plug in Ethernet, click **Start Hotspot** and enter your password.
4. On the DS: **Nintendo WFC Settings > Connection 1 > Search for an Access Point**, pick **DS-Online** and type
   the WEP key shown in the window. The app remembers the name and key, so you only type it on the DS once.
5. Click **Stop Hotspot** (or close the window) when you're done. Your network settings go back to how they were.

No desktop (for example a Raspberry Pi over SSH)? Run `sudo python3 ds_wifi_assistant.py`, press Enter to accept
the suggested name and key, and press Ctrl+C to stop.

Notes:
- The Wi-Fi adapter that runs the network can't also be your internet connection: use Ethernet or a second (USB) Wi-Fi adapter.
- Devices get YAWFC's DNS server (95.217.72.119); change the **DNS server** box (or use `--dns`) for a different one.
- hostapd needs WEP support built in. Raspberry Pi OS and Debian have it; if hostapd fails with a WEP error, your distro's build doesn't.
- When a new version is out, the window offers to update itself when it opens.

## Wii

The Wii's own Wi-Fi makes the network for the DS, so the Wii itself needs a wired connection: the
**Wii LAN Adapter** (or a compatible USB Ethernet adapter). It can't share a Wi-Fi connection.

1. Plug the LAN adapter into the Wii and set it up in **Wii Settings > Internet > Connection Settings** (Wired Connection),
   then make that connection the selected one. If the Wii is set to a Wi-Fi connection, the DS gets error 51200;
   the app tells you to switch.
2. Download **DS-WiFi-Assistant-Wii.zip** from the [latest release](../../releases/latest) and unzip it to the root of
   your SD card (or USB drive), so you have `apps/DS-WiFi-Assistant/boot.dol`.
3. Open **DS-WiFi-Assistant** from the Homebrew Channel. It shows the steps for the DS on screen.
4. On the DS: **Nintendo WFC Settings > Nintendo Wi-Fi Connection Settings**, pick an empty connection, then
   **Manual Setup**:
   - **SSID**: `DS-Online`
   - **WEP Key**: leave blank
   - **IP Address** and **DNS**: Auto-obtain
   
   Save, and let the DS run the connection test.
5. Leave the app running while you play. Press **HOME** on the Wii Remote to turn the network off.

Notes:
- The DS gets YAWFC's server (95.217.72.119) for Nintendo WFC, so online games reach working servers.
- When a new version is out, the app offers to update itself when it opens.

## Crash reports
If the Mac app or the Linux script crashes, an anonymous report goes to the developer's [Sentry](https://sentry.io) so the
crash can be fixed: what went wrong and where in the program, the version, and the name and version of the operating system
and the type of computer. It never includes your network name, WEP key, addresses, user name or anything you typed, and
nothing is sent when nothing crashed. Sentry's servers note the country and city a report came from; the address itself is
not stored.
- **Mac**: the app leaves a few lines in the temporary folder when it crashes, and sends them the next time it opens, with the
  `curl` that comes with macOS (so it works on OS X 10.9 and later, and does nothing on a Mac that can't reach Sentry).
- **Linux**: the script reports an unexpected error as it stops. It uses only Python's standard library.
- **Wii**: sends nothing.

To switch it off, set the environment variable `DO_NOT_TRACK=1` (or `NO_CRASH_REPORT=1`) before opening the app (on a Mac, `launchctl setenv DO_NOT_TRACK 1` in Terminal
does it for apps opened from the Finder), or run the Linux script with `--no-crash-report`. The code is `mac/crashreport.h` and the top of `linux/ds_wifi_assistant.py`.

## Command line (Mac)

The app runs a small command-line tool you can also use directly:

```bash
sudo /Applications/DS-WiFi-Assistant.app/Contents/Resources/ds-wifi-assistant --ssid MyDS --channel 1 --dns 1.2.3.4
```

## Building

- Mac: `./mac/build.sh` (needs Xcode Command Line Tools: `xcode-select --install`).
- Wii: `git submodule update --init`, then `make -C wii package` (needs devkitPro with devkitPPC and libogc2).
  [wii/probe](wii/probe) has the research tool and notes on how the Wii's DS wireless mode was made to work.
- Releases are built by GitHub Actions when a `v*` tag is pushed.
- Linux test (no Wi-Fi hardware needed): `./testbed/linux/run.sh` boots a small Debian VM with simulated
  Wi-Fi radios, starts the WEP hotspot, joins it as a pretend DS, and checks DHCP, YAWFC DNS, internet and cleanup, for both
  the terminal version and the window (it clicks the buttons on a virtual screen).
  Needs QEMU (`brew install qemu`) on an Apple Silicon Mac; downloads Debian (433 MB) the first time.

---

More open-source projects from [quatric software](https://quatricsoftware.com/).
