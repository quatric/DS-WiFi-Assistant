#!/bin/bash
# Runs inside the test VM as root. wlan0 = hotspot radio, wlan1 (in its own network namespace) = the "DS".
set -u
SSID=DS-Test; KEY=abcde; FAIL=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAIL=1; }
wait_for() { for i in $(seq 1 "$1"); do eval "$2" && return 0; sleep 1; done; return 1; }

if ! command -v hostapd >/dev/null || ! command -v udhcpc >/dev/null || ! command -v xdotool >/dev/null || ! command -v pkexec >/dev/null; then
  echo "Installing packages..."
  DEBIAN_FRONTEND=noninteractive apt-get -qq update >/dev/null
  DEBIAN_FRONTEND=noninteractive apt-get -qq install -y --no-install-recommends hostapd dnsmasq iptables \
    wpasupplicant iw udhcpc curl python3-gi gir1.2-gtk-3.0 xvfb xdotool x11-apps imagemagick polkitd pkexec >/dev/null
fi

# Fresh simulated radios and namespace each run.
pkill -f ds_wifi_assistant.py 2>/dev/null; pkill wpa_supplicant 2>/dev/null; pkill Xvfb 2>/dev/null; sleep 1
ip netns del sta 2>/dev/null; rmmod mac80211_hwsim 2>/dev/null; sleep 1
modprobe mac80211_hwsim radios=2 || { echo "mac80211_hwsim missing from this kernel"; exit 1; }
sleep 2
FWD_BEFORE=$(cat /proc/sys/net/ipv4/ip_forward)
CLIENT_PHY=$(cat /sys/class/net/wlan1/phy80211/name)
ip netns add sta
iw phy "$CLIENT_PHY" set netns name sta
ip netns exec sta ip link set lo up

cat > /tmp/dhcp.sh <<'EOF'
#!/bin/sh
[ "$1" = bound ] || exit 0
ip addr add "$ip/${mask:-24}" dev "$interface"
ip route add default via "$router"
mkdir -p /etc/netns/sta; echo "nameserver $dns" > /etc/netns/sta/resolv.conf
echo "ip=$ip router=$router dns=$dns" > /tmp/lease
EOF
chmod +x /tmp/dhcp.sh

ap_up() { iw dev wlan0 info 2>/dev/null | grep -q "type AP"; }

join_and_browse() {  # $1 = label
  cat > /tmp/sta.conf <<EOF
ctrl_interface=/run/wpa_supplicant-sta
network={
  ssid="$SSID"
  key_mgmt=NONE
  wep_key0="$KEY"
  wep_tx_keyidx=0
  auth_alg=OPEN
}
EOF
  rm -f /tmp/lease
  ip netns exec sta wpa_supplicant -B -i wlan1 -c /tmp/sta.conf -f /tmp/sta.log
  if wait_for 15 'ip netns exec sta wpa_cli -p /run/wpa_supplicant-sta -i wlan1 status 2>/dev/null | grep -q wpa_state=COMPLETED'
  then pass "$1: client joined with the WEP key"; else fail "$1: client couldn't join"; tail -5 /tmp/sta.log; fi
  ip netns exec sta udhcpc -i wlan1 -n -q -t 8 -s /tmp/dhcp.sh >/dev/null 2>&1
  if [ -f /tmp/lease ]; then pass "$1: got an address: $(cat /tmp/lease)"; else fail "$1: no DHCP lease"; fi
  grep -q "dns=95.217.72.119" /tmp/lease 2>/dev/null && pass "$1: DNS is YAWFC" || fail "$1: DNS isn't YAWFC"
  local code
  code=$(ip netns exec sta curl -s -o /dev/null -w '%{http_code}' -m 15 http://conntest.nintendowifi.net/)
  [ "$code" = 200 ] && pass "$1: DS connection test page loads (HTTP $code)" || fail "$1: conntest.nintendowifi.net: HTTP $code"
  code=$(ip netns exec sta curl -s -o /dev/null -w '%{http_code}' -m 15 http://example.com/)
  [ "$code" = 200 ] && pass "$1: ordinary websites load (HTTP $code)" || fail "$1: example.com: HTTP $code"
}

leave() { pkill wpa_supplicant; sleep 1; ip netns exec sta ip addr flush dev wlan1; rm -rf /etc/netns/sta /tmp/lease; }

check_cleanup() {  # $1 = label
  wait_for 15 '! pgrep -x hostapd >/dev/null && ! pgrep -x dnsmasq >/dev/null' \
    && pass "$1: hotspot processes gone" || fail "$1: hostapd/dnsmasq still running"
  iptables -S | grep -q -- "-i wlan0" && fail "$1: firewall rules left behind" || pass "$1: firewall rules removed"
  iptables -t nat -S | grep -q MASQUERADE && fail "$1: NAT rule left behind" || pass "$1: NAT rule removed"
  [ "$(cat /proc/sys/net/ipv4/ip_forward)" = "$FWD_BEFORE" ] && pass "$1: IP forwarding restored" || fail "$1: IP forwarding not restored"
}

echo "== Terminal version"
python3 -u /tmp/ds_wifi_assistant.py --ssid "$SSID" --key "$KEY" --wifi wlan0 > /tmp/ap.log 2>&1 &
AP=$!
wait_for 15 'grep -q AP-ENABLED /tmp/ap.log' && pass "terminal: hotspot started (WEP)" || { fail "terminal: hotspot didn't start"; cat /tmp/ap.log; }
join_and_browse terminal
kill -TERM $AP; wait $AP 2>/dev/null   # background jobs in scripts ignore SIGINT, so stand in for Ctrl+C with TERM
leave; check_cleanup terminal

echo "== Window version"
mkdir -p /root/.config; printf '{"ssid": "%s", "key": "%s"}' "$SSID" "$KEY" > /root/.config/ds-wifi-assistant.json
Xvfb :99 -screen 0 640x520x24 >/dev/null 2>&1 &
XVFB=$!; sleep 2
export DISPLAY=:99
python3 /tmp/ds_wifi_assistant.py --gui > /tmp/gui.log 2>&1 &
GUI=$!
press() { xdotool search --sync --name DS-WiFi-Assistant windowfocus --sync key "$1"; }
wait_for 10 'xdotool search --name DS-WiFi-Assistant >/dev/null' && pass "window: opened" || { fail "window: didn't open"; cat /tmp/gui.log; }
press Return   # Start (the button has focus)
wait_for 15 ap_up && pass "window: Start turned the hotspot on" || { fail "window: Start didn't start the hotspot"; cat /tmp/gui.log; }
join_and_browse window
sleep 1; xwd -root -silent | convert xwd:- /tmp/gui.png && pass "window: screenshot saved"
press Return   # Stop
check_cleanup "window Stop"
leave

kill $GUI; wait $GUI 2>/dev/null

# As a normal user the window goes through pkexec. Test-VM-only rule: let the test user through without a password.
echo 'polkit.addRule(function(a, s) { if (s.user == "debian") return polkit.Result.YES; });' > /etc/polkit-1/rules.d/49-ds-testbed.rules
xhost +local: >/dev/null 2>&1 || true
sudo -u debian env DISPLAY=:99 python3 /tmp/ds_wifi_assistant.py > /tmp/gui.log 2>&1 &
GUI=$!
wait_for 10 'xdotool search --name DS-WiFi-Assistant >/dev/null' && pass "window as normal user: opened" || { fail "window as normal user: didn't open"; cat /tmp/gui.log; }
press Return   # Start, then kill the window outright: the hotspot must still clean up
wait_for 20 ap_up && pass "window as normal user: started through pkexec" || { fail "window as normal user: didn't start"; cat /tmp/gui.log; }
pkill -9 -f "^python3 /tmp/ds_wifi_assistant.py$"; wait $GUI 2>/dev/null
check_cleanup "window killed"
kill $XVFB 2>/dev/null

ip netns del sta
echo; [ $FAIL = 0 ] && echo "ALL TESTS PASSED" || { echo "SOME TESTS FAILED"; echo "--- terminal log"; cat /tmp/ap.log; echo "--- window log"; cat /tmp/gui.log; }
exit $FAIL
