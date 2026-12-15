#!/bin/bash
# setup.sh — One-time setup for local Solaris 7 QEMU on macOS
#
# Creates blank disk images for the Solaris 7 guest.
# Run this once before the first boot.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

LOCAL_DIR="$SCRIPT_DIR"
DISKS_DIR="$LOCAL_DIR/disks"

mkdir -p "$DISKS_DIR"

# --- Create disk images (same layout as CI: root, usr, export) ---
if [ ! -f "$DISKS_DIR/root.qcow2" ]; then
  echo "Creating root.qcow2 (2G)..."
  "$LOCAL_DIR/bin/qemu-system-sparc" --version >/dev/null 2>&1  # sanity check
  qemu-img create -f qcow2 "$DISKS_DIR/root.qcow2" 2G
else
  echo "root.qcow2 already exists, skipping."
fi

if [ ! -f "$DISKS_DIR/usr.qcow2" ]; then
  echo "Creating usr.qcow2 (4G)..."
  qemu-img create -f qcow2 "$DISKS_DIR/usr.qcow2" 4G
else
  echo "usr.qcow2 already exists, skipping."
fi

if [ ! -f "$DISKS_DIR/export.qcow2" ]; then
  echo "Creating export.qcow2 (4G)..."
  qemu-img create -f qcow2 "$DISKS_DIR/export.qcow2" 4G
else
  echo "export.qcow2 already exists, skipping."
fi

echo ""
echo "Setup complete! Next steps:"
echo "  1. Run ./install.sh to install Solaris 7 from ISO"
echo "  2. After install, run ./start.sh to boot normally"
