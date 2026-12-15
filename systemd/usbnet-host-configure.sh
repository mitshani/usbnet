#!/usr/bin/env bash
set -euo pipefail

LOCAL_IP="${USBNET_LOCAL_IP:-10.99.0.2}"
PEER_IP="${USBNET_PEER_IP:-10.99.0.1}"
LOCAL_IP6="${USBNET_LOCAL_IP6:-fd99::2}"
PEER_IP6="${USBNET_PEER_IP6:-fd99::1}"
IFNAME="${USBNET_IFNAME:-usbnet0}"

for ((i=0; i<100; i++)); do
    [ -e "/sys/class/net/${IFNAME}/tun_flags" ] && break
    sleep 0.02
done
test -e "/sys/class/net/${IFNAME}/tun_flags"

sysctl -q -w "net.ipv6.conf.${IFNAME}.disable_ipv6=0" || true
sysctl -q -w "net.ipv6.conf.${IFNAME}.accept_ra=0" || true
sysctl -q -w "net.ipv6.conf.${IFNAME}.dad_transmits=0" || true
sysctl -q -w "net.ipv4.conf.${IFNAME}.rp_filter=2" || true
ip link set dev "$IFNAME" mtu 64000 gso_max_size 64000 gso_max_segs 1 up
ip addr replace "$LOCAL_IP" peer "${PEER_IP}/32" dev "$IFNAME"
ip -6 addr replace "$LOCAL_IP6" peer "${PEER_IP6}/128" dev "$IFNAME" nodad
