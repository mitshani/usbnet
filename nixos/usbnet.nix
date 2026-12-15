# Example NixOS module for the USBNet host side.
# Copy host/usbnet_host.c next to this file (or adjust the path) and import in configuration.nix.
{ pkgs, ... }:

let
  localIp = "10.99.0.2";
  peerIp = "10.99.0.1";
  localIp6 = "fd99::2";
  peerIp6 = "fd99::1";
  ifname = "usbnet0";

  usbnetHost = pkgs.runCommand "usbnet-host" {
    nativeBuildInputs = [ pkgs.gcc ];
  } ''
    mkdir -p $out/bin
    gcc -O3 -Wall -Wextra -Werror -o $out/bin/usbnet-host ${../host/usbnet_host.c}
  '';

  configureUsbnet = pkgs.writeShellScript "configure-usbnet0" ''
    set -eu
    for ((i=0; i<100; i++)); do
      [ -e /sys/class/net/${ifname}/tun_flags ] && break
      ${pkgs.coreutils}/bin/sleep 0.02
    done
    test -e /sys/class/net/${ifname}/tun_flags
    if [ -f /proc/sys/net/ipv6/conf/${ifname}/disable_ipv6 ]; then
      echo 0 > /proc/sys/net/ipv6/conf/${ifname}/disable_ipv6
      echo 0 > /proc/sys/net/ipv6/conf/${ifname}/accept_ra
      echo 0 > /proc/sys/net/ipv6/conf/${ifname}/dad_transmits
    fi
    if [ -f /proc/sys/net/ipv4/conf/${ifname}/rp_filter ]; then
      echo 2 > /proc/sys/net/ipv4/conf/${ifname}/rp_filter
    fi
    ${pkgs.iproute2}/bin/ip link set dev ${ifname} mtu 64000 gso_max_size 64000 gso_max_segs 1 up
    ${pkgs.iproute2}/bin/ip address replace ${localIp} peer ${peerIp}/32 dev ${ifname}
    ${pkgs.iproute2}/bin/ip -6 address replace ${localIp6} peer ${peerIp6}/128 dev ${ifname} nodad
  '';
in
{
  systemd.services.usbnet = {
    description = "USBNet direct USB-C IPv4 link (${ifname})";
    wantedBy = [ "multi-user.target" ];
    after = [ "network-pre.target" ];
    wants = [ "network-pre.target" ];
    serviceConfig = {
      Type = "exec";
      ExecStart = "${usbnetHost}/bin/usbnet-host -i ${ifname}";
      ExecStartPost = "${configureUsbnet}";
      Restart = "always";
      RestartSec = 1;
    };
  };

  # Open the ports you want reachable over the direct USB-C link:
  networking.firewall.interfaces.${ifname}.allowedTCPPorts = [ 22 ];
}
