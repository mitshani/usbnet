#!/usr/bin/env bash
set -euo pipefail

LOCAL_IP="${USBNET_LOCAL_IP:-10.99.0.1}"
PEER_IP="${USBNET_PEER_IP:-10.99.0.2}"
LOCAL_IP6="${USBNET_LOCAL_IP6:-fd99::1}"
PEER_IP6="${USBNET_PEER_IP6:-fd99::2}"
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

sysctl -q -w "net.ipv6.conf.${IFNAME}.disable_ipv6=0" || true
sysctl -q -w "net.ipv6.conf.${IFNAME}.accept_ra=0" || true
sysctl -q -w "net.ipv6.conf.${IFNAME}.dad_transmits=0" || true
sysctl -q -w "net.ipv4.conf.${IFNAME}.rp_filter=2" || true
ip link set dev "$IFNAME" mtu 64000 gso_max_size 64000 gso_max_segs 1 up
ip addr flush dev "$IFNAME" || true
ip addr replace "$LOCAL_IP" peer "${PEER_IP}/32" dev "$IFNAME"
ip -6 addr replace "$LOCAL_IP6" peer "${PEER_IP6}/128" dev "$IFNAME" nodad
