#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
PATH="$PATH:/usr/sbin:/sbin"
python3 layout.py > layout.h
make -C "/lib/modules/$(uname -r)/build" M="$PWD" modules
