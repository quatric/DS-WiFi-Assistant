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

## Findings so far (one Wii, IOS58, Broadcom WL 4.30.47.3, captured with a Mac in monitor mode)

- The Internet keeps working through the LAN adapter while the wireless chip is in DS mode.
- DS mode (WD mode 1) accepts WEP40 and goes on the air with WEP set, but its beacons have **no network
  name (SSID) at all**, only Nintendo's DS tag. DS local play finds them; Nintendo WFC's access point
  search can't list them, and a DS sees nothing there.
- Modes 0 to 6 all open. Mode 0 won't go on the air. Modes 3 and 4 act as a client: they send probe
  requests for the station-side network name. Modes 2, 5 and 6 go on the air but send nothing useful.
  None of them is an access point with a name.
- `WD_SendFrame` is refused (0x80008002) in modes 1 to 5, so the app can't send its own named beacon.

So the Wii's stock wireless driver can't be a WFC network by the normal route.

## What IOS58's WD module does underneath (read from its code)

- WD (`00000056.app` in IOS58) drives the wireless chip through `/dev/wl0` (`00000063.app`). Each command
  is one `IOS_Ioctl(wl0, 2, buf, size)`: 12 zero bytes, a 16-bit command, the parameter count in
  halfwords, the parameters, then room for the reply (command, halfword count, result, data).
- The commands are numbered like the DS's own wireless firmware: `0x0000` reset, `0x0002` scan,
  `0x0003` join, `0x0009` start as host, `0x0100` send data, `0x0200`-`0x024d` set a parameter,
  `0x0280`-`0x02cd` read one, `0x0302`-`0x0309` device control (idle, class 1, restart, version).
- In DS mode, WD hard-codes **beacon frame type 1** (`0x0209`) and fills the 32-byte SSID of the start
  command (`0x0009`) with the DS game and session IDs. That's why the beacons carry no name.
- `WD_CallWL` (`0x100c`) is a raw pass-through to `/dev/wl0`, but WD only allows it while it's open in
  **mode 0**. (Libraries that call `0x100b` "MeasureChannel" are right; that one is a channel measurement.)
- WD only passes a received data frame (`MA-DATA.Indicate`) up to the app in **mode 3** (station). In
  mode 0 it drops them, so a DS's traffic can't reach the app yet without patching WD (possible from a
  homebrew app with AHBPROT access, not tried yet).

## Named access point: works (probe 0.5.1, channel 1)

Through `WD_CallWL` in mode 0 the chip accepts every setting (result 0), and with beacon frame type 0
and WD's own start values it goes on the air as an ordinary open access point. A Mac in monitor mode saw
about 8 beacons a second: SSID `DS-Online`, ESS, short preamble, 1 and 2 Mbit/s, channel 1, plus
Nintendo's vendor element. Start with no game info and DTIM 1 is refused (result 4). With a 32-byte
name field the SSID goes out padded with zeros, so the probe now tries a 9-byte name first.

A DS joins it (probe 0.5.2, 2-minute run): its access point search got probe responses for `DS-Online`,
it authenticated (open system), was associated by the chip itself (AID 1, successful), then sent DHCP
requests. Nothing answered them, because WD drops data frames in mode 0.

The DS doesn't list `DS-Online` in its access point search, though it receives and acknowledges the
Wii's probe responses. The join above came from a connection already saved as `DS-Online`. Suspect:
the Nintendo vendor element in the beacon, which WL adds from the start command's game info; a start
without game info is refused (result 4).

Probe 0.6 patches WD in memory so data frames reach `WD_ReceiveFrame` in mode 0 (one instruction,
found by searching IOS's part of MEM2, restored afterwards). This needs AHBPROT off: `ahb_access` in
meta.xml, or `source/ahbprot.c` (Aeplet's /dev/sha exploit, MIT). On IOS58 the patch applies.

Sending works (probe 0.6.3): `0x0100` (MA-Data.Request) takes a flags word (0) and an Ethernet frame
(destination, source, EtherType, payload; WD pads it to 60 bytes). The `wl` test sends one broadcast test
frame a second (EtherType 0x88b5), and they go out as ordinary data frames from the access point.

A Mac sees the network in a scan but won't join it (CoreWLAN error -3900), with or without the WD patch,
so it can't stand in for a DS.

Why the DS stopped joining: in operation mode 1 (`0x0204`, WD's DS host mode) the beacons carry
Nintendo's DS tag (vendor element `00:09:bf`), and a DS then treats the network as DS local play, not
as an access point (no signal bars, error 51301). Probe responses carry no tag, which is how the DS
joined once. The `wlsweep` option starts the network with each operation mode, beacon frame type and game
info length: **operation mode 5** with beacon frame type 0 sends plain access point beacons (name, ESS,
no Nintendo tag); mode 4 is ad hoc (IBSS); types 2 and 3 drop the name. Start with no game info is
refused (result 4) in every mode.

In operation mode 5 the DS joins at once (probe 0.7): open authentication, association (AID 1), then DHCP.

Receiving works (probe 0.7, no patch needed): in WD mode 0, WD hands everything the chip reports to
**RecvNotification** (`0x8001`), whole, not to RecvFrame. The buffer holds the WL indication: 12 zero
bytes, the indication code, its length in halfwords, then the data. Seen while a DS joins: `0086`
(a client joined: its MAC, AID, the SSID), `0191`, `0190`, `008c` (one per beacon sent) and `0180`,
received data: a flags word, then the Ethernet frame (destination, source, EtherType, payload), the same
form `0x0100` sends. The DS's DHCP Discover arrived this way. So the Wii can carry a DS's traffic both ways.

**Nintendo WFC connection test passes through the Wii (probe 0.8).** While `wl` is on the air the probe is
a small router for the DS: the Wii is 192.168.88.1 and hands the DS 192.168.88.2 by DHCP, answers ARP, and
answers DNS itself (WFC and GameSpy names with YAWFC's server, 95.217.72.119, as YAWFC's DNS does;
other names through the Wii's own DNS, since the test network refused DNS to outside servers). TCP from the
DS is relayed through the Wii's own connection: the probe ends the DS's connection and opens its own to
the same address and port. The DS's connection test got `HTTP/1.0 200 OK` with `X-Organization: Nintendo`
from YAWFC.

One driver quirk: the Wi-Fi driver (`00000063.app`) hands over each message rounded down to a multiple of
4 bytes, so the last 1 to 3 bytes of a received frame can be missing (zeros); they aren't in WD's buffer
either. TCP copes: the probe acknowledges only the intact part, leaving a remainder whose resent frame is a
multiple of 4 long. A cut DNS question gets its type and class (A, IN) back.

DNS sent to any server is answered the same way, so a DS whose connection has its DNS set by hand (to
YAWFC's 95.217.72.119, say) works too; that case gave 52101 before probe 0.8.1.

In a game (probe 0.8), the DS got through the Nintendo login (`nas.nintendowifi.net`, HTTPS on 443),
GameSpy presence (`gpcm`, TCP 29900) and on to `gamestats2` over HTTP. Its UDP to the GameSpy master server
(port 27900) wasn't relayed in 0.8; probe 0.8.1 relays UDP through a Wii socket per DS port and
destination (replies only from that destination, so no peer-to-peer NAT yet). Not tested in a game yet.

Next: a game session over UDP, then a proper app.

## Test options (for wiiload)

`open` / `wep`, `ch=1|7|13`, `secs=N` (quit after N seconds), `log=IP:PORT` (copy every line over UDP),
`patch` (patch WD in `wl`: its data check and copy length; not needed, see above), `op=N` (operation mode for `wl`, default 5), `wlsweep` (start the network with each mode, beacon type and game info length, 3 s each), `notx` (send no test frames in `wl`), `modes` (try every WD mode), `send` / `sendmodes` (try sending a named beacon), `wl` (mode 0: set the chip
up by hand through `WD_CallWL` as an open network named `DS-Online` and route a DS's traffic, for `secs` seconds, default 30). For example:
`wiiload boot.dol modes wep ch=1 log=192.168.1.10:5555`

## Building

`make` (needs devkitPro with devkitPPC and libogc2) makes `DS-WiFi-Probe.zip`.
`make test` builds `build/test/probe.elf`, which presses the buttons by itself for a run in Dolphin.
Dolphin doesn't emulate the DS side or the WD settings, so only a real Wii answers the questions above.

The WD code (`source/wd.c`, `source/wd.h`) is libWD by Abdelali221 (GPLv3), so this probe is GPLv3 too.
