"""Derive private xHCI struct offsets from running kernel BTF so we never scan PCI MMIO."""
import re
import subprocess

need = {
    "xhci_hcd": ["dbc"],
    "xhci_dbc": ["dev", "regs", "state"],
    "usb_hcd": ["hcd_priv"],
}

data = subprocess.check_output(
    ["bpftool", "btf", "dump", "file", "/sys/kernel/btf/vmlinux", "format", "raw"],
    text=True,
)
for name, fields in need.items():
    m = re.search(r"^\[\d+\] STRUCT '%s' [^\n]*(?:\n\t[^\n]*)+" % name, data, re.M)
    if not m:
        raise SystemExit(f"Struct {name} not found in kernel BTF (is CONFIG_USB_XHCI_DBGCAP enabled?)")
    block = m.group()
    for field in fields:
        fm = re.search(r"'%s' type_id=\d+ bits_offset=(\d+)" % field, block)
        if not fm:
            raise SystemExit(f"Field {name}.{field} not found in kernel BTF")
        bits = int(fm.group(1))
        assert bits % 8 == 0
        print(f"#define OFF_{name}_{field} {bits // 8}")

assert "'DS_DISABLED' val=0" in data, "Unexpected xhci_dbc DS_DISABLED enum value"
