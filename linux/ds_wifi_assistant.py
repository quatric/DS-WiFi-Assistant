#!/usr/bin/env python3
"""DS-WiFi-Assistant: share this Linux machine's internet over a WEP hotspot a Nintendo DS can join.

    sudo python3 ds_wifi_assistant.py            # asks for name/key, Ctrl+C stops and restores everything
    sudo python3 ds_wifi_assistant.py --ssid MyDS --key abcde12345678
    python3 ds_wifi_assistant.py --selftest

Needs: hostapd (with WEP support), dnsmasq, iptables, iproute2, and a Wi-Fi card that can do AP mode.
The Wi-Fi card used for the hotspot must NOT be the one giving you internet (use Ethernet or a 2nd USB Wi-Fi).
"""

import argparse
import errno
import ipaddress
import os
import random
import re
import shutil
import signal
import string
import subprocess
import sys
import tempfile
import threading
import time

VERSION = "1.2.0"  # keep in step with mac/build.sh; CI checks both against the release tag
REPO = "https://github.com/quatric/DS-WiFi-Assistant"
SUBNET = "192.168.77"
YAWFC_DNS = "95.217.72.119"  # YAWFC: points DS online games at working servers
TOOLS = ["hostapd", "dnsmasq", "iptables", "ip"]


# ---- Crash reports -----------------------------------------------------------------------------------------------
# If the script stops on an error nobody planned for, an anonymous report goes to the developer's Sentry: the error, where
# in the script it happened, the script's version, and the name and version of the operating system and Python. Never the
# network name, key, addresses or your user name. It uses only the standard library, can't make the script fail, and gives
# up after a few seconds. --no-crash-report, DO_NOT_TRACK=1 or NO_CRASH_REPORT=1 turns it off.
SENTRY_DSN = "https://fc27249bbbb578247ae831a8e4125d2c@o107347.ingest.us.sentry.io/4512606801559552"
_hidden = []
_reported = []


def hide(*values):
    """Words that must never leave this computer (the network name and key); reports have them removed."""
    _hidden.extend(v for v in values if isinstance(v, str) and len(v) >= 3)


def scrub(text):
    for v in sorted(_hidden, key=len, reverse=True):
        text = text.replace(v, "***")
    text = re.sub(r"(/home|/Users)/[^/\s:'\"]+", r"\1/~", text)
    text = re.sub(r"\b\d{1,3}(?:\.\d{1,3}){3}\b", "x.x.x.x", text)
    text = re.sub(r"(?i)\b[0-9a-f]{2}(?::[0-9a-f]{2}){5}\b", "xx:xx:xx:xx:xx:xx", text)
    return text[:500]


def crash_event(exc_type, exc, tb):
    import platform
    import time
    import traceback
    import uuid

    mine = os.path.abspath(__file__)
    frames = []
    for fname, line, func, _text in traceback.extract_tb(tb)[-40:]:  # oldest call first, as Sentry wants it
        inapp = os.path.abspath(fname) == mine
        frames.append({"filename": os.path.basename(fname), "function": func, "lineno": line, "in_app": inapp})
    return {
        "event_id": uuid.uuid4().hex,
        "timestamp": time.time(),
        "platform": "python",
        "level": "fatal",
        "release": "DS-WiFi-Assistant@" + VERSION,
        "environment": "production",
        "tags": {"component": "linux"},
        "contexts": {
            "os": {"name": platform.system(), "version": platform.release()},
            "runtime": {"name": "CPython", "version": platform.python_version()},
            "device": {"arch": platform.machine()},
        },
        "sdk": {
            "name": "ds-wifi-assistant.stdlib",
            "version": VERSION,
            "settings": {"infer_ip": "never"},
        },  # no IP address
        "exception": {
            "values": [
                {
                    "type": exc_type.__name__,
                    "value": scrub(str(exc)),
                    "module": exc_type.__module__,
                    "mechanism": {"type": "excepthook", "handled": False},
                    "stacktrace": {"frames": frames},
                }
            ]
        },
    }


def envelope(event):
    import json
    import time

    body = json.dumps(event).encode("utf-8")
    head = {"event_id": event["event_id"], "sent_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    return (
        (json.dumps(head) + "\n" + json.dumps({"type": "event", "length": len(body)}) + "\n").encode("utf-8")
        + body
        + b"\n"
    )


def opted_out():
    return "--no-crash-report" in sys.argv or any(
        os.environ.get(v) not in (None, "", "0") for v in ("DO_NOT_TRACK", "NO_CRASH_REPORT")
    )


def send_report(event):
    import urllib.request

    key, rest = SENTRY_DSN[len("https://") :].split("@", 1)
    host, project = rest.split("/", 1)
    auth = "Sentry sentry_version=7, sentry_client=ds-wifi-assistant/%s, sentry_key=%s" % (VERSION, key)
    req = urllib.request.Request(
        "https://%s/api/%s/envelope/" % (host, project),
        data=envelope(event),
        headers={
            "Content-Type": "application/x-sentry-envelope",
            "X-Sentry-Auth": auth,
            "User-Agent": "ds-wifi-assistant/" + VERSION,
        },
    )
    urllib.request.urlopen(req, timeout=4).read()


def report_crash(exc_type, exc, tb):
    try:
        if len(_reported) >= 3 or opted_out():
            return
        if issubclass(exc_type, (KeyboardInterrupt, SystemExit, BrokenPipeError, EOFError)):
            return  # the user stopping it, or a closed pipe: not a bug
        if isinstance(exc, OSError) and getattr(exc, "errno", None) in (errno.EPIPE, errno.EIO):
            return
        _reported.append(1)
        send_report(crash_event(exc_type, exc, tb))
    except BaseException:
        pass  # a report that can't be sent (offline, old TLS, anything) must never become a second failure


def install_crash_reports():
    if opted_out():
        return
    previous = sys.excepthook

    def hook(exc_type, exc, tb):
        previous(exc_type, exc, tb)
        report_crash(exc_type, exc, tb)

    sys.excepthook = hook
    if hasattr(threading, "excepthook"):  # Python 3.8 and later
        previous_thread = threading.excepthook

        def thread_hook(args):
            previous_thread(args)
            report_crash(args.exc_type, args.exc_value, args.exc_traceback)

        threading.excepthook = thread_hook


def wep_key(key):
    """hostapd wep_key0 value. DS accepts 5/13/16 ASCII chars or 10/26/32 hex digits (64/128/152-bit)."""
    if len(key) in (10, 26, 32) and all(c in string.hexdigits for c in key):
        return key
    if len(key) in (5, 13, 16) and all(c in string.printable[:94] and c != '"' for c in key):
        return '"%s"' % key
    raise ValueError('WEP key must be 5, 13 or 16 characters (no ") or 10, 26 or 32 hex digits')


def check_ssid(ssid):
    if not 1 <= len(ssid.encode()) <= 32 or any(c in ssid for c in "\r\n"):
        raise ValueError("Network name must be 1-32 characters")
    return ssid


def hostapd_conf(iface, ssid, key, channel):
    return "\n".join(
        [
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
        ]
    )


def dnsmasq_conf(iface, dns):
    return "\n".join(
        [
            "interface=" + iface,
            "bind-interfaces",
            "port=0",  # DHCP only (devices get their DNS from option 6), so a system dnsmasq/resolver on port 53 can't clash
            "dhcp-range=%s.10,%s.100,12h" % (SUBNET, SUBNET),
            "dhcp-option=6," + dns,
            "",
        ]
    )


def run(*cmd, check=True):
    return subprocess.run(
        cmd, check=check, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True
    ).stdout


def wifi_interfaces():
    return sorted(n for n in os.listdir("/sys/class/net") if os.path.isdir("/sys/class/net/%s/wireless" % n))


def internet_interface():
    words = run("ip", "route", "show", "default").split()
    return words[words.index("dev") + 1] if "dev" in words else None


def random_key():
    return "".join(random.choice(string.ascii_lowercase + string.digits) for _ in range(13))


def version_tuple(tag):
    """(1, 0, 1) for "v1.0.1" or "1.0.1"; None for anything else."""
    m = re.fullmatch(r"v?(\d+(?:\.\d+)*)", (tag or "").strip())
    return tuple(int(x) for x in m.group(1).split(".")) if m else None


def tag_from_url(url):
    """The tag GitHub's /releases/latest redirected to. Only plain version tags pass, so it's safe in a URL."""
    m = re.search(r"/releases/tag/([^/?#\s]+)$", url or "")
    return m.group(1) if m and version_tuple(m.group(1)) else None


def ask(prompt, default):
    answer = input("%s [%s]: " % (prompt, default)).strip()
    return answer or default


def main():
    p = argparse.ArgumentParser(description="Share internet with a Nintendo DS over a WEP hotspot (Linux).")
    p.add_argument("--ssid", help="network name")
    p.add_argument("--key", help="WEP key: 5/13/16 characters or 10/26/32 hex digits")
    p.add_argument("--wifi", help="Wi-Fi interface to host the hotspot on (default: auto)")
    p.add_argument("--internet", help="interface that has internet (default: auto)")
    p.add_argument(
        "--dns",
        default=YAWFC_DNS,
        type=lambda v: str(ipaddress.IPv4Address(v)),
        help="DNS server devices get (default: YAWFC, %(default)s)",
    )
    p.add_argument("--channel", type=int, default=6, choices=range(1, 12), metavar="1-11")
    p.add_argument("--selftest", action="store_true", help="run built-in checks and exit")
    p.add_argument("--no-crash-report", action="store_true", help="never send a crash report (also: DO_NOT_TRACK=1)")
    p.add_argument("--gui", action="store_true", help="open the window (default when run without sudo on a desktop)")
    p.add_argument("--stop-on-eof", action="store_true", help=argparse.SUPPRESS)  # used by the window
    a = p.parse_args()
    hide(a.ssid, a.key)
    if a.selftest:
        return selftest()
    if a.gui or (
        len(sys.argv) == 1 and os.geteuid() != 0 and (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))
    ):
        return gui()

    if os.geteuid() != 0:
        sys.exit("Please run with sudo.")
    missing = [t for t in TOOLS if not shutil.which(t)]
    if missing:
        sys.exit(
            "Missing tools: %s\nDebian/Ubuntu/Raspberry Pi OS: sudo apt install hostapd dnsmasq iptables"
            % ", ".join(missing)
        )

    upstream = a.internet or internet_interface()
    radios = [w for w in wifi_interfaces() if w != upstream]
    iface = a.wifi or (radios[0] if radios else None)
    if not upstream:
        sys.exit("No internet connection found. Connect via Ethernet (or pass --internet).")
    if not iface or iface == upstream:
        sys.exit(
            "Need a Wi-Fi card that isn't the one giving you internet.\n"
            "Use Ethernet for internet, or plug in a USB Wi-Fi adapter for the hotspot."
        )

    try:
        ssid = check_ssid(a.ssid or ask("Network name", "DS-Online"))
        key = a.key or ask("WEP key (5/13 chars or 10/26 hex)", random_key())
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
        ["INPUT", "-i", iface, "-p", "udp", "--dport", "67", "-j", "ACCEPT"],  # DHCP; ufw/firewalld drop it otherwise
    ]

    def iptables(action, rule):
        table = rule[:2] if rule[0] == "-t" else []
        rest = rule[2:] if table else rule
        return run("iptables", *(table + [action] + rest), check=False)

    old_forward = open("/proc/sys/net/ipv4/ip_forward").read().strip()
    nm = shutil.which("nmcli")
    procs = []
    signal.signal(signal.SIGTERM, signal.default_int_handler)  # docker stop / systemd / kill: clean up like Ctrl+C
    if a.stop_on_eof:  # the window closes our stdin on Stop, and the OS closes it if the window dies
        threading.Thread(target=lambda: (sys.stdin.read(), os.kill(os.getpid(), signal.SIGTERM)), daemon=True).start()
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
            iptables("-I", rule)  # insert at the top: appended rules land behind ufw's and Docker's default DROP

        dnsmasq = subprocess.Popen(["dnsmasq", "-k", "-C", os.path.join(tmp, "dnsmasq.conf")])
        procs.append(dnsmasq)
        time.sleep(0.7)
        if dnsmasq.poll() is not None:
            raise RuntimeError(
                "dnsmasq (the DHCP server) exited right away, so devices couldn't get an address. "
                "See its message above; another DHCP server on this computer may be in the way."
            )
        print("\nStarting hotspot '%s' on %s, sharing internet from %s..." % (ssid, iface, upstream))
        print("On the DS: Nintendo WFC Settings > Connection > Search for an Access Point > %s > key: %s" % (ssid, key))
        print("Press Ctrl+C to stop.\n")
        hostapd = subprocess.Popen(
            ["hostapd", os.path.join(tmp, "hostapd.conf")],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            universal_newlines=True,
        )
        procs.append(hostapd)
        for line in hostapd.stdout:
            print("  " + line.rstrip())
            if "AP-STA-CONNECTED" in line:
                print("  >> A device joined!")
        if hostapd.wait() != 0:
            print(
                "\nhostapd stopped with an error. If it mentions WEP, your hostapd was built without WEP\n"
                "support (CONFIG_WEP). Raspberry Pi OS / Debian builds have it; some distros don't."
            )
    except KeyboardInterrupt:
        pass
    except RuntimeError as e:
        print("\n%s" % e)
    except subprocess.CalledProcessError as e:
        print("Command failed: %s\n%s" % (" ".join(e.cmd), e.output))
    finally:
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
        try:
            print("\nHotspot stopped. Network settings restored.")
        except OSError:  # the window that was reading our output is gone
            pass


def gui():
    try:
        import gi

        gi.require_version("Gtk", "3.0")
        from gi.repository import GLib, Gtk
    except (ImportError, ValueError):
        sys.exit(
            "The window needs GTK: sudo apt install python3-gi gir1.2-gtk-3.0\n"
            "Or use the terminal version: sudo python3 " + sys.argv[0]
        )
    import json

    cfg_path = os.path.join(
        os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"), "ds-wifi-assistant.json"
    )
    try:
        with open(cfg_path) as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        cfg = {}
    cfg = {"ssid": "DS-Online", "key": random_key(), "dns": YAWFC_DNS, "channel": 6, **cfg}
    hide(str(cfg["ssid"]), str(cfg["key"]))

    win = Gtk.Window(title="DS-WiFi-Assistant")
    win.set_default_size(480, 420)
    win.set_border_width(12)
    grid = Gtk.Grid(column_spacing=8, row_spacing=6)
    entries = {}
    for row, (label, name) in enumerate([("Network name", "ssid"), ("WEP key", "key"), ("DNS server", "dns")]):
        grid.attach(Gtk.Label(label=label, xalign=1), 0, row, 1, 1)
        entries[name] = Gtk.Entry(text=str(cfg[name]), hexpand=True)
        grid.attach(entries[name], 1, row, 1, 1)
    channel = Gtk.SpinButton.new_with_range(1, 11, 1)
    channel.set_value(cfg["channel"])
    grid.attach(Gtk.Label(label="Channel", xalign=1), 0, 3, 1, 1)
    grid.attach(channel, 1, 3, 1, 1)
    inputs = list(entries.values()) + [channel]
    hint = Gtk.Label(
        xalign=0,
        wrap=True,
        label="WEP key: 5 or 13 characters, or 10 or 26 hex digits. "
        "DNS: YAWFC, so DS online games reach working servers.",
    )
    button = Gtk.Button(label="Start Hotspot")
    status = Gtk.Label(
        xalign=0,
        wrap=True,
        selectable=True,
        label="Connect this computer to the internet with Ethernet, then click Start.",
    )
    log = Gtk.TextView(editable=False, monospace=True, wrap_mode=Gtk.WrapMode.WORD_CHAR)
    scroll = Gtk.ScrolledWindow(vexpand=True)
    scroll.add(log)
    end_mark = log.get_buffer().create_mark(None, log.get_buffer().get_end_iter(), False)
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
    for w in (grid, hint, button, status, scroll):
        box.pack_start(w, w is scroll, w is scroll, 0)
    win.add(box)
    state = {"proc": None}

    def append(line):
        buf = log.get_buffer()
        buf.insert(buf.get_end_iter(), line)
        log.scroll_mark_onscreen(end_mark)
        if "AP-ENABLED" in line:
            status.set_text(
                "Hotspot is on. On the DS: Nintendo WFC Settings > Connection > Search for an "
                "Access Point > %s, key: %s" % (cfg["ssid"], cfg["key"])
            )
        elif "A device joined" in line:
            status.set_text(status.get_text().split("\n")[0] + "\nA device joined!")

    def finished(code):
        state["proc"] = None
        button.set_label("Start Hotspot")
        button.set_sensitive(True)
        button.grab_focus()  # greying it out during Stop moved keyboard focus away
        for w in inputs:
            w.set_sensitive(True)
        status.set_text(
            {0: "Hotspot off.", 126: "Cancelled.", 127: "Cancelled."}.get(
                code, "The hotspot stopped with an error; see the details below."
            )
        )

    def reader(proc):
        for line in proc.stdout:
            GLib.idle_add(append, line)
        GLib.idle_add(finished, proc.wait())

    def start():
        values = {n: e.get_text().strip() for n, e in entries.items()}
        try:
            check_ssid(values["ssid"])
            wep_key(values["key"])
            ipaddress.IPv4Address(values["dns"])
        except ValueError as e:
            status.set_text(str(e))
            return
        cfg.update(values, channel=channel.get_value_as_int())
        hide(cfg["ssid"], cfg["key"])
        try:
            os.makedirs(os.path.dirname(cfg_path), exist_ok=True)
            with open(cfg_path, "w") as f:
                json.dump(cfg, f)
        except OSError:
            pass  # not saving settings isn't worth stopping for
        cmd = [
            sys.executable,
            "-u",
            os.path.abspath(__file__),
            "--stop-on-eof",
            "--ssid",
            cfg["ssid"],
            "--key",
            cfg["key"],
            "--dns",
            cfg["dns"],
            "--channel",
            str(cfg["channel"]),
        ]
        if opted_out():
            cmd.append("--no-crash-report")  # pkexec and sudo drop the environment, so say it on the command line
        if os.geteuid() != 0:
            cmd.insert(0, "pkexec")  # shows the desktop's password prompt
        try:
            proc = subprocess.Popen(
                cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True
            )
        except FileNotFoundError:
            status.set_text("pkexec is missing. Install it (sudo apt install pkexec) or run this with sudo.")
            return
        state["proc"] = proc
        log.get_buffer().set_text("")
        button.set_label("Stop Hotspot")
        for w in inputs:
            w.set_sensitive(False)
        status.set_text("Starting... enter your password if asked.")
        threading.Thread(target=reader, args=(proc,), daemon=True).start()

    def stop():
        proc = state["proc"]
        if proc:
            button.set_sensitive(False)
            status.set_text("Stopping...")
            try:
                proc.stdin.close()
            except OSError:
                pass
        return proc

    def on_close(*_):
        proc = stop()
        if proc:
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                pass
        Gtk.main_quit()

    def check_update():
        import urllib.request

        try:
            with urllib.request.urlopen(REPO + "/releases/latest", timeout=15) as r:
                tag = tag_from_url(r.geturl())
        except Exception:
            return  # offline or GitHub unreachable: say nothing
        if tag and version_tuple(tag) > version_tuple(VERSION):
            GLib.idle_add(offer_update, tag)

    def offer_update(tag):
        if state["proc"]:  # never interrupt a running hotspot; ask once it's off
            GLib.timeout_add_seconds(5, offer_update, tag)
            return False
        script = os.path.abspath(__file__)
        writable = os.access(script, os.W_OK) and os.access(os.path.dirname(script), os.W_OK)
        d = Gtk.MessageDialog(
            transient_for=win,
            modal=True,
            message_type=Gtk.MessageType.QUESTION,
            buttons=Gtk.ButtonsType.YES_NO,
            text="Update available",
        )
        d.format_secondary_text(
            "DS-WiFi-Assistant %s is out (you have v%s).\n\n%s"
            % (
                tag,
                VERSION,
                "Update now? The window restarts when it's done." if writable else "Open the download page?",
            )
        )
        yes = d.run() == Gtk.ResponseType.YES
        d.destroy()
        if yes and writable:
            install_update(tag, script)
        elif yes:
            import webbrowser

            webbrowser.open(REPO + "/releases/tag/" + tag)
        return False

    def install_update(tag, script):
        import urllib.request

        status.set_text("Downloading the update...")
        button.set_sensitive(False)

        def work():
            tmp = None
            try:
                url = "%s/releases/download/%s/ds_wifi_assistant.py" % (REPO, tag)
                with urllib.request.urlopen(url, timeout=60) as r:
                    data = r.read()
                compile(data, "ds_wifi_assistant.py", "exec")  # a cut-off download must not replace this file
                fd, tmp = tempfile.mkstemp(dir=os.path.dirname(script))
                with os.fdopen(fd, "wb") as f:
                    f.write(data)
                os.chmod(tmp, os.stat(script).st_mode & 0o777)
                os.replace(tmp, script)
            except Exception as e:
                if tmp and os.path.exists(tmp):
                    os.remove(tmp)
                GLib.idle_add(update_failed, tag, str(e))
                return
            GLib.idle_add(lambda: os.execv(sys.executable, [sys.executable, script] + sys.argv[1:]))

        threading.Thread(target=work, daemon=True).start()

    def update_failed(tag, why):
        button.set_sensitive(True)
        status.set_text("The update didn't work (%s). Get it from %s/releases/tag/%s" % (why, REPO, tag))

    button.connect("clicked", lambda _: stop() if state["proc"] else start())
    win.connect("destroy", on_close)
    win.show_all()
    button.grab_focus()
    if not os.environ.get("DS_WIFI_ASSISTANT_NO_UPDATE_CHECK"):
        threading.Thread(target=check_update, daemon=True).start()
    Gtk.main()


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
    assert 'wep_key0="abcde"' in conf and "wpa=0" in conf and "channel=6" in conf
    dconf = dnsmasq_conf("wlan1", YAWFC_DNS)
    assert "dhcp-range=192.168.77.10" in dconf and "dhcp-option=6,95.217.72.119" in dconf
    assert "wmm_enabled=0" in conf and "port=0" in dconf
    assert version_tuple("v1.0.10") > version_tuple("1.0.9") and version_tuple("latest") is None
    assert tag_from_url(REPO + "/releases/tag/v1.2.0") == "v1.2.0"
    for bad in [REPO + "/releases", REPO + "/releases/tag/v1;rm", REPO + "/releases/tag/nightly"]:
        assert tag_from_url(bad) is None, bad
    # crash reports: what leaves the computer has no secrets in it, and the envelope is well formed
    import json

    hide("sekret-key-1", "MyDSnet")
    try:
        raise ValueError("bad key sekret-key-1 on MyDSnet from 192.168.77.5 aa:bb:cc:dd:ee:ff in /home/bob/x.py")
    except ValueError:
        event = crash_event(*sys.exc_info())
    text = json.dumps(event)
    for leak in ("sekret-key-1", "MyDSnet", "192.168.77.5", "aa:bb:cc:dd:ee:ff", "bob"):
        assert leak not in text, leak
    value = event["exception"]["values"][0]
    assert value["type"] == "ValueError" and event["release"] == "DS-WiFi-Assistant@" + VERSION
    assert value["stacktrace"]["frames"][-1]["function"] == "selftest" and value["stacktrace"]["frames"][-1]["in_app"]
    head, item, body = envelope(event).split(b"\n", 2)
    assert (
        json.loads(item.decode())["length"] == len(body) - 1
        and json.loads(body.decode())["event_id"] == event["event_id"]
    )
    print("selftest ok")


if __name__ == "__main__":
    if "--selftest" not in sys.argv:
        install_crash_reports()
    main()
