#!/bin/bash
# Linux test bed: boots a Debian VM with simulated Wi-Fi radios (mac80211_hwsim), runs the Linux hotspot
# on one radio, joins it over WEP from another (playing the DS), and checks DHCP, DNS and internet.
#   ./testbed/linux/run.sh          # needs qemu (brew install qemu) on an Apple Silicon Mac, or qemu-kvm on arm64 Linux
# The VM lives in testbed/linux/.vm (about 3 GB) and is reused between runs.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$HERE/../.."; VM="$HERE/.vm"; mkdir -p "$VM"
IMG_URL=https://cloud.debian.org/images/cloud/trixie/latest/debian-13-generic-arm64.qcow2
SSH=(ssh -i "$VM/key" -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5 debian@127.0.0.1)

if [ ! -f "$VM/base.qcow2" ]; then
  echo "Downloading Debian 13 (433 MB)..."
  curl -fL --progress-bar -o "$VM/base.qcow2.part" "$IMG_URL"
  want=$(curl -fsL "$(dirname "$IMG_URL")/SHA512SUMS" | awk '/debian-13-generic-arm64.qcow2$/{print $1}')
  got=$(shasum -a 512 "$VM/base.qcow2.part" | awk '{print $1}')
  [ "$want" = "$got" ] || { echo "Checksum mismatch, deleting download."; rm -f "$VM/base.qcow2.part"; exit 1; }
  mv "$VM/base.qcow2.part" "$VM/base.qcow2"
fi
if [ ! -f "$VM/disk.qcow2" ]; then
  qemu-img create -q -f qcow2 -b base.qcow2 -F qcow2 "$VM/disk.qcow2" 6G
  ssh-keygen -q -t ed25519 -N "" -f "$VM/key"
  mkdir -p "$VM/seed"
  printf 'instance-id: ds-wifi-testbed\nlocal-hostname: ds-wifi-testbed\n' > "$VM/seed/meta-data"
  printf '#cloud-config\nssh_authorized_keys:\n  - %s\n' "$(cat "$VM/key.pub")" > "$VM/seed/user-data"
  rm -f "$VM/seed.iso"
  if command -v hdiutil >/dev/null; then hdiutil makehybrid -quiet -iso -joliet -default-volume-name cidata -o "$VM/seed.iso" "$VM/seed"
  else genisoimage -quiet -V cidata -J -r -o "$VM/seed.iso" "$VM/seed"; fi
fi

ACCEL=hvf; [ "$(uname)" = Linux ] && ACCEL=kvm
FW=$(ls /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/share/qemu/edk2-aarch64-code.fd /usr/share/AAVMF/AAVMF_CODE.fd 2>/dev/null | head -1 || true)
[ -n "$FW" ] || { echo "QEMU ARM firmware not found (brew install qemu)"; exit 1; }
[ -f "$VM/vars.fd" ] || dd if=/dev/zero of="$VM/vars.fd" bs=1048576 count=64 2>/dev/null
if ! [ -f "$VM/qemu.pid" ] || ! kill -0 "$(cat "$VM/qemu.pid")" 2>/dev/null; then
  echo "Starting VM..."
  qemu-system-aarch64 -M virt -accel $ACCEL -cpu host -smp 2 -m 2048 \
    -drive if=pflash,format=raw,readonly=on,file="$FW" -drive if=pflash,format=raw,file="$VM/vars.fd" \
    -drive if=virtio,file="$VM/disk.qcow2" -drive if=virtio,format=raw,file="$VM/seed.iso",readonly=on \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-pci,netdev=n0 \
    -display none -serial file:"$VM/console.log" -daemonize -pidfile "$VM/qemu.pid"
fi
stop_vm() { "${SSH[@]}" sudo poweroff >/dev/null 2>&1 || true; sleep 3; [ -f "$VM/qemu.pid" ] && kill "$(cat "$VM/qemu.pid")" 2>/dev/null || true; rm -f "$VM/qemu.pid"; }
[ "${KEEP_VM:-0}" = 1 ] || trap stop_vm EXIT

printf "Waiting for the VM to boot"
for i in $(seq 1 90); do "${SSH[@]}" true 2>/dev/null && break; printf .; sleep 2; done; echo
"${SSH[@]}" true || { echo "VM didn't come up; see $VM/console.log"; exit 1; }

scp -q -i "$VM/key" -P 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
  "$ROOT/linux/ds_wifi_assistant.py" "$HERE/guest-test.sh" debian@127.0.0.1:/tmp/
status=0; "${SSH[@]}" sudo bash /tmp/guest-test.sh || status=$?
scp -q -i "$VM/key" -P 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
  debian@127.0.0.1:/tmp/gui.png "$VM/window.png" 2>/dev/null && echo "Window screenshot: $VM/window.png"
exit $status
