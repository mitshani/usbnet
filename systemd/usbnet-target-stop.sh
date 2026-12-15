#!/usr/bin/env bash
set -euo pipefail
if [ -d /sys/module/usb_networking ]; then
    rmmod usb_networking
fi
