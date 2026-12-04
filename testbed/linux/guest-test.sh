#!/bin/bash
# Runs inside the test VM as root. wlan0 = hotspot radio, wlan1 (in its own network namespace) = the "DS".
set -u
SSID=DS-Test; KEY=abcde; FAIL=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAIL=1; }

if ! command -v hostapd >/dev/null || ! command -v udhcpc >/dev/null; then
  echo "Installing packages..."
  DEBIAN_FRONTEND=noninteractive apt-get -qq update >/dev/null
  DEBIAN_FRONTEND=noninteractive apt-get -qq install -y hostapd dnsmasq iptables wpasupplicant iw udhcpc curl >/dev/null
fi

# Fresh simulated radios and namespace each run.
pkill -f ds_wifi_assistant.py 2>/dev/null; pkill wpa_supplicant 2>/dev/null; sleep 1
ip netns del sta 2>/dev/null; rmmod mac80211_hwsim 2>/dev/null; sleep 1
modprobe mac80211_hwsim radios=2 || { echo "mac80211_hwsim missing from this kernel"; exit 1; }
sleep 2
FWD_BEFORE=$(cat /proc/sys/net/ipv4/ip_forward)
CLIENT_PHY=$(cat /sys/class/net/wlan1/phy80211/name)
ip netns add sta
iw phy "$CLIENT_PHY" set netns name sta

echo "== Starting hotspot"
python3 -u /tmp/ds_wifi_assistant.py --ssid "$SSID" --key "$KEY" --wifi wlan0 > /tmp/ap.log 2>&1 &
AP=$!
for i in $(seq 1 15); do grep -q "AP-ENABLED" /tmp/ap.log && break; sleep 1; done
grep -q "AP-ENABLED" /tmp/ap.log && pass "hotspot started (WEP)" || { fail "hotspot didn't start"; cat /tmp/ap.log; }

echo "== Joining as the DS (WEP, open-system auth)"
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
ip netns exec sta ip link set lo up
ip netns exec sta wpa_supplicant -B -i wlan1 -c /tmp/sta.conf -f /tmp/sta.log
for i in $(seq 1 15); do ip netns exec sta wpa_cli -p /run/wpa_supplicant-sta -i wlan1 status 2>/dev/null | grep -q "wpa_state=COMPLETED" && break; sleep 1; done
ip netns exec sta wpa_cli -p /run/wpa_supplicant-sta -i wlan1 status 2>/dev/null | grep -q "wpa_state=COMPLETED" \
  && pass "client joined with the WEP key" || { fail "client couldn't join"; tail -5 /tmp/sta.log; }

cat > /tmp/dhcp.sh <<'EOF'
#!/bin/sh
[ "$1" = bound ] || exit 0
ip addr add "$ip/${mask:-24}" dev "$interface"
ip route add default via "$router"
mkdir -p /etc/netns/sta; echo "nameserver $dns" > /etc/netns/sta/resolv.conf
echo "ip=$ip router=$router dns=$dns" > /tmp/lease
EOF
chmod +x /tmp/dhcp.sh
ip netns exec sta udhcpc -i wlan1 -n -q -t 8 -s /tmp/dhcp.sh >/dev/null 2>&1
if [ -f /tmp/lease ]; then pass "got an address: $(cat /tmp/lease)"; else fail "no DHCP lease"; fi
grep -q "dns=95.217.72.119" /tmp/lease 2>/dev/null && pass "DNS is YAWFC" || fail "DNS isn't YAWFC"

code=$(ip netns exec sta curl -s -o /dev/null -w '%{http_code}' -m 15 http://conntest.nintendowifi.net/)
[ "$code" = 200 ] && pass "DS connection test page loads through the hotspot (HTTP $code)" || fail "conntest.nintendowifi.net: HTTP $code"
code=$(ip netns exec sta curl -s -o /dev/null -w '%{http_code}' -m 15 http://example.com/)
[ "$code" = 200 ] && pass "ordinary websites load (HTTP $code)" || fail "example.com: HTTP $code"

echo "== Stopping hotspot"
kill -TERM $AP; wait $AP 2>/dev/null
iptables -S | grep -q -- "-i wlan0" && fail "firewall rules left behind" || pass "firewall rules removed"
iptables -t nat -S | grep -q MASQUERADE && fail "NAT rule left behind" || pass "NAT rule removed"
[ "$(cat /proc/sys/net/ipv4/ip_forward)" = "$FWD_BEFORE" ] && pass "IP forwarding restored" || fail "IP forwarding not restored"

pkill wpa_supplicant; ip netns del sta; rm -rf /etc/netns/sta /tmp/lease
echo; [ $FAIL = 0 ] && echo "ALL TESTS PASSED" || { echo "SOME TESTS FAILED"; echo "--- hotspot log"; cat /tmp/ap.log; }
exit $FAIL
