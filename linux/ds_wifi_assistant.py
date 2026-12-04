#!/usr/bin/env python3
"""DS-WiFi-Assistant: share this Linux machine's internet over a WEP hotspot a Nintendo DS can join.

    sudo python3 ds_wifi_assistant.py            # asks for name/key, Ctrl+C stops and restores everything
    sudo python3 ds_wifi_assistant.py --ssid MyDS --key abcde12345678
    python3 ds_wifi_assistant.py --selftest

Needs: hostapd (with WEP support), dnsmasq, iptables, iproute2, and a Wi-Fi card that can do AP mode.
The Wi-Fi card used for the hotspot must NOT be the one giving you internet (use Ethernet or a 2nd USB Wi-Fi).
"""
import argparse
import ipaddress
import os
import random
import shutil
import signal
import string
import subprocess
import sys
import tempfile

SUBNET = "192.168.77"
YAWFC_DNS = "95.217.72.119"  # YAWFC: points DS online games at working servers
TOOLS = ["hostapd", "dnsmasq", "iptables", "ip"]


def wep_key(key):
    """hostapd wep_key0 value. DS accepts 5/13/16 ASCII chars or 10/26/32 hex digits (64/128/152-bit)."""
    if len(key) in (10, 26, 32) and all(c in string.hexdigits for c in key):
        return key
    if len(key) in (5, 13, 16) and all(c in string.printable[:94] and c != '"' for c in key):
        return '"%s"' % key
    raise ValueError("WEP key must be 5, 13 or 16 characters (no \") or 10, 26 or 32 hex digits")


def check_ssid(ssid):
    if not 1 <= len(ssid.encode()) <= 32 or any(c in ssid for c in "\r\n"):
        raise ValueError("Network name must be 1-32 characters")
    return ssid


def hostapd_conf(iface, ssid, key, channel):
    return "\n".join([
        "interface=" + iface,
        "driver=nl80211",
        "ssid=" + ssid,
        "hw_mode=g",  # 2.4 GHz with 802.11b rates, which is all the DS speaks
        "channel=%d" % channel,
        "auth_algs=3",
        "wmm_enabled=0",  # the DS predates WMM; known-working DS hotspots turn it off
        "wpa=0",
        "wep_default_key=0",
        "wep_key0=" + wep_key(key),
        "",
    ])


def dnsmasq_conf(iface, dns):
    return "\n".join([
        "interface=" + iface,
        "bind-interfaces",
        "dhcp-range=%s.10,%s.100,12h" % (SUBNET, SUBNET),
        "dhcp-option=6," + dns,
        "",
    ])


def run(*cmd, check=True):
    return subprocess.run(cmd, check=check, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          universal_newlines=True).stdout


def wifi_interfaces():
    return sorted(n for n in os.listdir("/sys/class/net") if os.path.isdir("/sys/class/net/%s/wireless" % n))


def internet_interface():
    words = run("ip", "route", "show", "default").split()
    return words[words.index("dev") + 1] if "dev" in words else None


def ask(prompt, default):
    answer = input("%s [%s]: " % (prompt, default)).strip()
    return answer or default


def main():
    p = argparse.ArgumentParser(description="Share internet with a Nintendo DS over a WEP hotspot (Linux).")
    p.add_argument("--ssid", help="network name")
    p.add_argument("--key", help="WEP key: 5/13/16 characters or 10/26/32 hex digits")
    p.add_argument("--wifi", help="Wi-Fi interface to host the hotspot on (default: auto)")
    p.add_argument("--internet", help="interface that has internet (default: auto)")
    p.add_argument("--dns", default=YAWFC_DNS, type=lambda v: str(ipaddress.IPv4Address(v)), help="DNS server devices get (default: YAWFC, %(default)s)")
    p.add_argument("--channel", type=int, default=6, choices=range(1, 12), metavar="1-11")
    p.add_argument("--selftest", action="store_true", help="run built-in checks and exit")
    a = p.parse_args()
    if a.selftest:
        return selftest()

    if os.geteuid() != 0:
        sys.exit("Please run with sudo.")
    missing = [t for t in TOOLS if not shutil.which(t)]
    if missing:
        sys.exit("Missing tools: %s\nDebian/Ubuntu/Raspberry Pi OS: sudo apt install hostapd dnsmasq iptables"
                 % ", ".join(missing))

    upstream = a.internet or internet_interface()
    radios = [w for w in wifi_interfaces() if w != upstream]
    iface = a.wifi or (radios[0] if radios else None)
    if not upstream:
        sys.exit("No internet connection found. Connect via Ethernet (or pass --internet).")
    if not iface or iface == upstream:
        sys.exit("Need a Wi-Fi card that isn't the one giving you internet.\n"
                 "Use Ethernet for internet, or plug in a USB Wi-Fi adapter for the hotspot.")

    try:
        ssid = check_ssid(a.ssid or ask("Network name", "DS-Online"))
        key = a.key or ask("WEP key (5/13 chars or 10/26 hex)",
                           "".join(random.choice(string.ascii_lowercase + string.digits) for _ in range(13)))
        wep_key(key)
    except ValueError as e:
        sys.exit(str(e))

    tmp = tempfile.mkdtemp(prefix="ds-wifi-")
    with open(os.path.join(tmp, "hostapd.conf"), "w") as f:
        f.write(hostapd_conf(iface, ssid, key, a.channel))
    with open(os.path.join(tmp, "dnsmasq.conf"), "w") as f:
        f.write(dnsmasq_conf(iface, a.dns))

    nat = [
        ["-t", "nat", "POSTROUTING", "-o", upstream, "-j", "MASQUERADE"],
        ["FORWARD", "-i", iface, "-o", upstream, "-j", "ACCEPT"],
        ["FORWARD", "-i", upstream, "-o", iface, "-m", "state", "--state", "RELATED,ESTABLISHED", "-j", "ACCEPT"],
    ]

    def iptables(action, rule):
        table = rule[:2] if rule[0] == "-t" else []
        rest = rule[2:] if table else rule
        return run("iptables", *(table + [action] + rest), check=False)

    old_forward = open("/proc/sys/net/ipv4/ip_forward").read().strip()
    nm = shutil.which("nmcli")
    procs = []
    signal.signal(signal.SIGTERM, signal.default_int_handler)  # docker stop / systemd / kill: clean up like Ctrl+C
    try:
        if nm:
            run(nm, "device", "set", iface, "managed", "no", check=False)
        run("ip", "link", "set", iface, "down")
        run("ip", "addr", "flush", "dev", iface)
        run("ip", "addr", "add", SUBNET + ".1/24", "dev", iface)
        run("ip", "link", "set", iface, "up")
        with open("/proc/sys/net/ipv4/ip_forward", "w") as f:
            f.write("1")
        for rule in nat:
            iptables("-A", rule)

        procs.append(subprocess.Popen(["dnsmasq", "-k", "-C", os.path.join(tmp, "dnsmasq.conf")]))
        print("\nStarting hotspot '%s' on %s, sharing internet from %s..." % (ssid, iface, upstream))
        print("On the DS: Nintendo WFC Settings > Connection > Search for an Access Point > %s > key: %s"
              % (ssid, key))
        print("Press Ctrl+C to stop.\n")
        hostapd = subprocess.Popen(["hostapd", os.path.join(tmp, "hostapd.conf")],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        procs.append(hostapd)
        for line in hostapd.stdout:
            print("  " + line.rstrip())
            if "AP-STA-CONNECTED" in line:
                print("  >> A device joined!")
        if hostapd.wait() != 0:
            print("\nhostapd stopped with an error. If it mentions WEP, your hostapd was built without WEP\n"
                  "support (CONFIG_WEP). Raspberry Pi OS / Debian builds have it; some distros don't.")
    except KeyboardInterrupt:
        pass
    except subprocess.CalledProcessError as e:
        print("Command failed: %s\n%s" % (" ".join(e.cmd), e.output))
    finally:
        print("\nStopping and restoring network settings...")
        for proc in procs:
            proc.terminate()
            proc.wait()
        for rule in nat:
            iptables("-D", rule)
        with open("/proc/sys/net/ipv4/ip_forward", "w") as f:
            f.write(old_forward)
        run("ip", "addr", "flush", "dev", iface, check=False)
        if nm:
            run(nm, "device", "set", iface, "managed", "yes", check=False)
        shutil.rmtree(tmp, ignore_errors=True)


def selftest():
    assert wep_key("abcde") == '"abcde"'
    assert wep_key("abcdefghijklm") == '"abcdefghijklm"'
    assert wep_key("0123456789") == "0123456789"
    assert wep_key("0123456789ABCDEF0123456789") == "0123456789ABCDEF0123456789"
    for bad in ["", "abcd", "abcdef", 'ab"de', "012345678g", "x" * 17, "abc\nd"]:
        try:
            wep_key(bad)
            raise AssertionError("accepted bad key %r" % bad)
        except ValueError:
            pass
    for bad in ["", "x" * 33, "a\nb"]:
        try:
            check_ssid(bad)
            raise AssertionError("accepted bad ssid %r" % bad)
        except ValueError:
            pass
    conf = hostapd_conf("wlan1", "DS", "abcde", 6)
    assert "wep_key0=\"abcde\"" in conf and "wpa=0" in conf and "channel=6" in conf
    dconf = dnsmasq_conf("wlan1", YAWFC_DNS)
    assert "dhcp-range=192.168.77.10" in dconf and "dhcp-option=6,95.217.72.119" in dconf
    assert "wmm_enabled=0" in conf
    print("selftest ok")


if __name__ == "__main__":
    main()
