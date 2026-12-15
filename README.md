# usbnet

Direct **multi-gigabit dual-stack (IPv4 + IPv6) networking over a plain USB-C (USB 3.2 / USB4) cable** between two Linux PCs — **no Thunderbolt, no USB4 host controller, no USB Ethernet adapters, and no USB device-mode (xDCI) hardware required.**

`usbnet` hijacks the **xHCI Debug Capability (DbC)** block already built into modern Intel xHCI host controllers (xHCI 1.2b, §7.6) and turns its SuperSpeed/SuperSpeed+ bulk DMA rings into a real Linux `net_device` (`usbnet0`) with 64 KB MTU and zero-copy USBFS transfers.

## Measured Performance

Tested between two standard Linux x86_64 machines (no Thunderbolt/USB4) connected with a $7 passive USB-C cable negotiated at 10 Gbps (USB 3.2 Gen 2×1):

| Workload | Host → Target | Target → Host |
|---|---:|---:|
| Raw USB bulk (64 KiB URBs) | **2.87 Gbps** (359 MB/s) | **4.72 Gbps** (590 MB/s) |
| Single-stream TCP (`iperf3`) | **2.81 Gbps** (351 MB/s) | **4.70 Gbps** (588 MB/s) |
| Simultaneous full-duplex TCP | **2.74 Gbps** | **2.74 Gbps** (**5.48 Gbps combined**) |
| Encrypted `scp` (1 GiB random file) | **2.60 Gbps** (325 MB/s) | **4.20 Gbps** (525 MB/s) |
| Idle RTT (`ping`) | ~0.2–0.85 ms | ~0.25 ms |

> **Why ~4.7 Gbps one-way on a 10 Gbps wire?**
> Most Intel PCH xHCI DbC blocks hardwire `DCCTRL.Debug Max Burst Size = 0` (1 × 1024-byte packet per burst, read-only in silicon). Every 1 KB bulk packet waits for a USB link-layer ACK before the next packet is sent. Single-stream TCP here hits **98–100%** of that hardware ceiling with **0 drops and 0 retransmissions** across sustained multi-gigabyte soaks.

## Architecture

```
  [ Host Linux PC ]                          [ Target Linux PC ]
  usbnet0 (TUN, MTU 64000)                   usbnet0 (kernel net_device, MTU 64000)
          │                                          │
  usbnet-host (userspace C)                  usb-networking.ko (out-of-tree LKM)
  32× 64 KiB async mmap USBFS URBs ◄═USB-C═► xHCI DbC DMA rings (126× 64 KiB TRBs)
                                   10 Gbps   order-0 page-frag RX, 1-seg GSO cap
```

- **Target (`target/usb-networking.c`):** Out-of-tree Linux kernel module that claims only the idle xHCI DbC extended capability (leaving normal USB ports/HID untouched), allocates coherent DMA rings via the controller's PCI device (VT-d / DMAR safe), uses order-0 4 KiB page fragments on RX (immune to memory fragmentation at 64 KB MTU), and exposes a standard point-to-point dual-stack IPv4/IPv6 interface (`usbnet0`).
- **Host (`host/usbnet_host.c`):** Zero-dependency C userspace daemon using Linux `usbdevfs` asynchronous zero-copy `mmap` bulk URBs (with automatic copy fallback) bridged to a `TUN` interface, with automatic hotplug/re-enumeration recovery.

## Requirements

- **Cable:** A full-featured USB-C data cable (USB 3.2 Gen 2 or USB4 — charge-only or USB 2.0 cables will not work).
- **Target machine:**
  - xHCI controller with DbC support (`CONFIG_USB_XHCI_DBGCAP=y`, stock `/sys/bus/pci/devices/<bdf>/dbc` set to `disabled`)
  - Kernel BTF (`/sys/kernel/btf/vmlinux`), `bpftool`, `python3`, `gcc`, `make`, and `linux-headers-$(uname -r)`
  - Secure Boot disabled (or sign `usb-networking.ko` with your MOK key)
- **Host machine:**
  - Any Linux PC with a USB 3.x/USB4 port (`gcc` to build `usbnet-host`, `/dev/net/tun`)

## Quick Start

### 1. Target machine (runs `usb-networking.ko`)

```bash
cd target
./build.sh

# Ensure stock kernel DbC is disabled before loading
cat /sys/bus/pci/devices/0000:00:14.0/dbc   # should print: disabled

# Load module (auto-detects the first xHCI controller with idle DbC,
# or pass pci_bdf=0000:00:14.0 explicitly)
sudo insmod usb-networking.ko

# Assign point-to-point IPv4 + IPv6 (example: 10.99.0.1 / fd99::1 <-> 10.99.0.2 / fd99::2)
sudo sysctl -w net.ipv6.conf.usbnet0.accept_ra=0 net.ipv6.conf.usbnet0.dad_transmits=0
sudo ip link set dev usbnet0 mtu 64000 gso_max_size 64000 gso_max_segs 1 up
sudo ip addr replace 10.99.0.1 peer 10.99.0.2/32 dev usbnet0
sudo ip -6 addr replace fd99::1 peer fd99::2/128 dev usbnet0 nodad
```

### 2. Host machine (runs `usbnet-host`)

```bash
cd host
make

# Start daemon (auto-detects USBNet 1d6b:0012 on any port)
sudo ./usbnet-host &

# Configure TUN interface (dual-stack IPv4 + IPv6)
sudo sysctl -w net.ipv6.conf.usbnet0.accept_ra=0 net.ipv6.conf.usbnet0.dad_transmits=0
sudo ip link set dev usbnet0 mtu 64000 gso_max_size 64000 gso_max_segs 1 up
sudo ip addr replace 10.99.0.2 peer 10.99.0.1/32 dev usbnet0
sudo ip -6 addr replace fd99::2 peer fd99::1/128 dev usbnet0 nodad

# Test both IPv4 and IPv6!
ping -I usbnet0 -c 5 10.99.0.1
ping -6 -I usbnet0 -c 5 fd99::1
```

## Persistence

- **systemd (Ubuntu/Debian/Arch/Fedora):** Ready-to-edit unit files and helper scripts are in [`systemd/`](systemd/).
- **NixOS (Host):** A declarative NixOS module is provided in [`nixos/usbnet.nix`](nixos/usbnet.nix).

## Options & Tuning

### Target module parameters (`usb-networking.ko`)
| Parameter | Default | Description |
|---|---|---|
| `pci_bdf` | `""` (auto) | Explicit PCI address of xHCI controller (e.g. `0000:00:14.0`) |
| `ifname` | `usbnet0` | Network interface name |
| `serial` | `usbnet` | USB serial string descriptor |
| `vid` / `pid` | `0x1d6b` / `0x0012` | Private lab USB VID:PID (avoids binding `usb_debug`) |
| `spin_us` | `600` | Active busy-poll window (µs) after traffic |
| `idle_us` | `950` | Idle poll sleep (µs, range `50..10000`); lower for sub-0.35 ms cold pings |
| `raw` | `0` | Raw benchmark mode (`1` = RX, `2` = TX) |

### Host daemon flags (`usbnet-host`)
```
usbnet-host [options] [in|out|both SECONDS]
  -i, --ifname NAME   TUN interface name (default: usbnet0)
  -p, --port PORT     Pin to a specific sysfs USB port (e.g. 2-3); default: auto-detect
  -s, --serial STR    Require matching USB serial string
  -P, --product STR   Match USB product string (default: USBNet)
  -v, --vid HEX       USB vendor ID (default: 1d6b)
  -d, --pid HEX       USB product ID (default: 0012)
```

## Benchmarks & Integrity Testing

Run a full bidirectional random-file SHA-256 integrity and throughput check:

```bash
# On target:
python3 bench/integrity.py server --bind 10.99.0.1 --peer 10.99.0.2 --size-mb 1024
# On host:
python3 bench/integrity.py client --bind 10.99.0.2 --peer 10.99.0.1 --port <PORT> --size-mb 1024
```

## Caveats & Safety Notes

- **Experimental kernel code:** `usb-networking.ko` borrows `xhci_hcd`'s DbC MMIO mapping using BTF-derived struct offsets for the running kernel. Never enable stock `/sys/bus/pci/devices/<bdf>/dbc` while `usb-networking.ko` is loaded, and always unload `usb-networking.ko` before unbinding `xhci_hcd`.
- **Unencrypted point-to-point IPv4/IPv6:** Treat the USB cable as a raw trusted wire (use SSH, WireGuard, or TLS on top as needed).
- **Private VID:PID (`1d6b:0012`):** Intended for private/lab use only; override via module/CLI flags if needed.
- **Suspend / hot-unplug:** Power-management notifier hooks and logical disconnect recovery are implemented, though physical hot-unplug and deep sleep behavior vary across motherboard/laptop USB-C controllers.

## License

MIT License — see [`LICENSE`](LICENSE).  
(`target/usb-networking.c` is dual-licensed `MIT OR GPL-2.0` for Linux kernel module compatibility.)
