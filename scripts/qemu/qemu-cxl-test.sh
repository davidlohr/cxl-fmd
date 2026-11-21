#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1
#
# QEMU CXL Redfish Test Script
#
# Builds cxl-fmd and a minimal initramfs, boots QEMU with two CXL Type3
# devices, and runs tests/qemu on the host against cxl-fmd in the guest,
# which reaches the devices by ioctl (common.sh says how).

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"

QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
TIMEOUT=120
VERBOSE=""
WORKDIR=""

. "$SCRIPT_DIR/common.sh"

usage() {
    cat <<EOF
Usage: $0 --kernel <bzImage> [options]

Required:
  -k, --kernel <path>     Path to kernel bzImage (with CXL support)

Options:
  -q, --qemu <path>       Path to QEMU binary (default: qemu-system-x86_64)
  -t, --timeout <secs>    Seconds for cxl-fmd to be ready (default: 120)
  -v, --verbose           Verbose output
  -h, --help              Show this help

Environment:
  QEMU_BIN                Alternative way to specify QEMU path
  KEEP_WORKDIR=1          Keep the logs when the tests pass too

Kernel Requirements:
  CXL (CONFIG_CXL_BUS, _PCI, _ACPI, _MEM, _PORT) and CONFIG_VIRTIO_NET built in

Host Requirements:
  python3 with pytest and requests (tests/requirements-test.txt)

Example:
  $0 --kernel /boot/vmlinuz-\$(uname -r)
  QEMU_BIN=~/qemu/build/qemu-system-x86_64 $0 --kernel bzImage
EOF
    exit "${1:-1}"
}

check_requirements() {
    command -v "$QEMU_BIN" &>/dev/null || die "QEMU not found: $QEMU_BIN"
    command -v meson &>/dev/null || die "meson not found"
    [ -f "$KERNEL" ] || die "Kernel not found: $KERNEL"
    "$QEMU_BIN" -device help 2>&1 | grep -q "cxl-type3" || die "QEMU lacks CXL support"
    check_host_requirements
}

build_cxl_fmd() {
    log "Building cxl-fmd..."
    # Build with shared libraries - copy_binary_with_libs will bundle them
    meson setup "$WORKDIR/build" "$PROJECT_DIR" \
        > "$WORKDIR/meson.log" 2>&1 || { cat "$WORKDIR/meson.log"; die "Meson setup failed"; }
    meson compile -C "$WORKDIR/build" \
        >> "$WORKDIR/meson.log" 2>&1 || { cat "$WORKDIR/meson.log"; die "Build failed"; }
}

create_initramfs() {
    log "Creating initramfs..."
    local initramfs_dir="$WORKDIR/initramfs"
    mkdir -p "$initramfs_dir"/{bin,dev,proc,sys,tmp,lib,lib64,etc}

    # Compile and copy init
    gcc -O2 -Wall "$SCRIPT_DIR/qemu-init.c" -o "$WORKDIR/init" || die "Failed to compile init"
    copy_binary_with_libs "$WORKDIR/init" "$initramfs_dir" "init"
    copy_binary_with_libs "$WORKDIR/build/cxl-fmd" "$initramfs_dir" "bin/cxl-fmd"

    # Copy libcxlmi from build directory (ldd may not find it via RPATH)
    local libcxlmi="$WORKDIR/build/subprojects/libcxlmi/src/libcxlmi.so"
    if [ -f "$libcxlmi" ]; then
        cp "$libcxlmi" "$initramfs_dir/lib/"
    fi

    # Create ld.so.conf to find libraries in /lib
    echo "/lib" > "$initramfs_dir/etc/ld.so.conf"

    # Minimal device nodes
    mknod -m 622 "$initramfs_dir/dev/console" c 5 1 2>/dev/null || true
    mknod -m 666 "$initramfs_dir/dev/null" c 1 3 2>/dev/null || true

    (cd "$initramfs_dir" && find . -print0 | cpio --null -o -H newc 2>/dev/null) | \
        gzip -9 > "$WORKDIR/initramfs.cpio.gz"
}

# The devices tests/qemu/test_qemu.py expects of the "ioctl" topology
run_qemu() {
    local append="console=ttyS0 panic=-1 rdinit=/init cxlfmd_test.devices=2"
    [ -n "$VERBOSE" ] && append="$append cxlfmd_test.verbose=1"

    run_qemu_and_test ioctl "$append" \
        -machine q35,accel=kvm,cxl=on -m 2G -smp 2 -cpu host \
        -kernel "$KERNEL" \
        -initrd "$WORKDIR/initramfs.cpio.gz" \
        -object memory-backend-ram,id=cxl-vmem1,size=256M \
        -object memory-backend-ram,id=cxl-vmem2,size=512M \
        -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
        -device cxl-rp,port=0,bus=cxl.1,id=root_port0,chassis=0,slot=2 \
        -device cxl-rp,port=1,bus=cxl.1,id=root_port1,chassis=0,slot=3 \
        -device cxl-type3,bus=root_port0,volatile-memdev=cxl-vmem1,id=cxl-vmem0,sn=0xDEADBEEF \
        -device cxl-type3,bus=root_port1,volatile-memdev=cxl-vmem2,id=cxl-vmem1,sn=0xCAFEBABE \
        -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G
}

# Parse arguments
KERNEL=""
while [ $# -gt 0 ]; do
    case "$1" in
        -k|--kernel) KERNEL="$2"; shift 2 ;;
        -q|--qemu) QEMU_BIN="$2"; shift 2 ;;
        -t|--timeout) TIMEOUT="$2"; shift 2 ;;
        -v|--verbose) VERBOSE="1"; shift ;;
        -h|--help) usage 0 ;;
        *) die "Unknown option: $1" ;;
    esac
done
[ -z "$KERNEL" ] && usage

WORKDIR=$(mktemp -d -t cxl-fmd-qemu-test.XXXXXX)
check_requirements
build_cxl_fmd
create_initramfs
run_qemu
