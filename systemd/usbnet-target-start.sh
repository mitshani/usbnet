#!/usr/bin/env bash
set -euo pipefail

LOCAL_IP="${USBNET_LOCAL_IP:-10.99.0.1}"
PEER_IP="${USBNET_PEER_IP:-10.99.0.2}"
IFNAME="${USBNET_IFNAME:-usbnet0}"
KVER="$(uname -r)"

if [ ! -s /opt/usbnet/usb-networking.ko ] || \
   [ "$(modinfo -F vermagic /opt/usbnet/usb-networking.ko 2>/dev/null | cut -d' ' -f1)" != "$KVER" ]; then
    bash /opt/usbnet/build.sh
fi

if [ ! -d /sys/module/usb_networking ]; then
    insmod /opt/usbnet/usb-networking.ko ifname="$IFNAME"
fi

for ((i=0; i<50; i++)); do
    [ -d "/sys/class/net/${IFNAME}" ] && break
    sleep 0.1
done

sysctl -q -w "net.ipv6.conf.${IFNAME}.disable_ipv6=1" || true
sysctl -q -w "net.ipv4.conf.${IFNAME}.rp_filter=2" || true
ip addr flush dev "$IFNAME" || true
ip addr replace "$LOCAL_IP" peer "${PEER_IP}/32" dev "$IFNAME"
ip link set dev "$IFNAME" mtu 64000 gso_max_size 64000 gso_max_segs 1 up
