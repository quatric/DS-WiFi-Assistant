# DS-WiFi-Probe (Wii)

A test, not the finished app. It answers whether a Wii can be the Wi-Fi network a Nintendo DS
uses for Nintendo WFC, while the Wii itself stays online through a USB LAN adapter.

It puts the Wii's wireless chip in its DS mode (WD, the same mode PictoChat-Client's DS Room uses)
as a WEP or open network, and shows what happens when a DS looks for it and joins.

## What you need

- A Wii with the Homebrew Channel
- The Wii LAN Adapter (or another USB Ethernet adapter the Wii supports), with a wired connection
  set up and selected in **Wii Settings > Internet > Connection Settings**
- A Nintendo DS, DS Lite or DSi with a game that has **Nintendo WFC Settings**
  (Mario Kart DS, for example)

## Running it

1. Extract **DS-WiFi-Probe.zip** to the root of the SD card and open **DS-WiFi-Probe** from the Homebrew Channel.
2. Press **A** for a WEP network (key `abcde`), or **1** (**Y** on a GameCube controller) for an open one.
3. On the DS:
   - Open **PictoChat**: if **Chat Room A** is listed, the Wii is broadcasting. Leave PictoChat.
   - Open the game's **Nintendo WFC Settings > Connection 1 > Search for an Access Point**.
     Note whether a network shows up and what it's called. Pick it, type `abcde` if asked, and let it test.
4. Press **HOME** to quit. Run it again with the other choice (WEP or open) if you like.

Everything on screen is saved to `ds-wifi-probe.txt` on the SD card. Send that file back, plus
what the DS showed (any network names, error codes such as 51099).

## What the results mean

- **Internet while hosting: OK**: the LAN adapter keeps working while the wireless chip is in DS mode.
- **config mask ... privacy mode 1**: the Wii accepted the WEP setting.
- **JOINED**: a DS connected to the Wii's network.
- **FRAME**: the Wii's app can see what the DS sends. If the DS joins and FRAME lines show up when it
  runs its connection test, a full DS hotspot app on the Wii is very likely possible.
- **mode N: (a number 0 or higher)**: that unknown WD mode exists, worth a closer look.

## Building

`make` (needs devkitPro with devkitPPC and libogc2) makes `DS-WiFi-Probe.zip`.
`make test` builds `build/test/probe.elf`, which presses the buttons by itself for a run in Dolphin.
Dolphin doesn't emulate the DS side or the WD settings, so only a real Wii answers the questions above.

The WD code (`source/wd.c`, `source/wd.h`) is libWD by Abdelali221 (GPLv3), so this probe is GPLv3 too.
