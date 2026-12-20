#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1
#
# QEMU CXL MCTP Redfish Test Script
#
# Builds cxl-fmd and a minimal initramfs, boots QEMU with a CXL switch and
# two Type3 devices, and runs tests/qemu on the host against cxl-fmd in the
# guest, which reaches them by MCTP over I2C (common.sh says how).
#
# With --pbr the switch is a PBR switch (cxl-pbr-switch), reached by MCTP
# over USB (usb-cxl-mctp): the QEMU branch that has cxl-pbr-switch has no
# i2c_mctp_cxl, and registers the MCTP CCI of usb-cxl-mctp as one the PBR
# switch takes requests on. The guest is then booted twice,
# with the topologies "pbr" and "pbr-manage" of tests/qemu/test_qemu.py:
# cxl-fmd first only observes the switch, which has no Fabric Manager, and
# then, on a fresh machine, claims it with --pbr-manage --fm-pid 0x001; it
# is then restarted in that guest, and claims nothing more (see
# check_claimed_once).
#
# This script creates a CXL switch topology with:
# - CXL switch with mailbox CCI exposed via i2c_mctp_cxl
# - Type3 SLD devices exposed via i2c_mctp_cxl
# - aspeed-i2c controller for MCTP I2C transport
#
# Based on libcxlmi's qemu-mctp-test.sh and cxl-fmapi-tests configuration:
# https://gitlab.com/jic23/cxl-fmapi-tests
#
# Requirements:
# - QEMU with CXL switch and i2c_mctp_cxl device support; for --pbr, the
#   cxl-pbr-switch and usb-cxl-mctp devices instead of i2c_mctp_cxl
# - Kernel with MCTP I2C transport and aspeed-i2c support; for --pbr, MCTP
#   USB transport and EHCI
# - mctp-tools (mctp, mctpd) for MCTP network configuration

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"

QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
TIMEOUT=120
VERBOSE=""
WORKDIR=""
PBR=""

. "$SCRIPT_DIR/common.sh"

# MCTP configuration
MCTP_NET=11
SWITCH_I2C_ADDR=0x4
SWITCH_EID=8
TYPE3_1_I2C_ADDR=0x5
TYPE3_1_EID=9
TYPE3_2_I2C_ADDR=0x6
TYPE3_2_EID=10

usage() {
    cat <<EOF
Usage: $0 --kernel <bzImage> [options]

Required:
  -k, --kernel <path>     Path to kernel bzImage (with CXL and MCTP support)

Options:
  -q, --qemu <path>       Path to QEMU binary (default: qemu-system-x86_64)
  -t, --timeout <secs>    Seconds for cxl-fmd to be ready (default: 120)
  -P, --pbr               Make the switch a PBR switch, over MCTP USB, and
                          boot twice: cxl-fmd observing it, then claiming it
  -v, --verbose           Verbose output
  -h, --help              Show this help

Environment:
  QEMU_BIN                Alternative way to specify QEMU path
  KEEP_WORKDIR=1          Keep the logs when the tests pass too

Host Requirements:
  python3 with pytest and requests (tests/requirements-test.txt)

Kernel Requirements:
  CONFIG_VIRTIO_NET=y
  CONFIG_MCTP=y
  CONFIG_MCTP_TRANSPORT_I2C=y
  CONFIG_I2C_ASPEED=y (may require patches for ACPI support)
  For --pbr, instead of the last two:
  CONFIG_MCTP_TRANSPORT_USB=y
  CONFIG_USB_EHCI_HCD=y, CONFIG_USB_EHCI_PCI=y

QEMU Requirements:
  - CXL switch support (cxl-upstream, cxl-downstream)
  - i2c_mctp_cxl device support
  - aspeed-i2c controller emulation
  - for --pbr: cxl-pbr-switch and usb-cxl-mctp, which QEMU upstream has
    not; the branch cxl-pbr-mctp-usb-test has them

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
    "$QEMU_BIN" -device help 2>&1 | grep -q "cxl-upstream" || die "QEMU lacks CXL switch support"
    if [ -n "$PBR" ]; then
        for dev in cxl-pbr-switch usb-cxl-mctp; do
            "$QEMU_BIN" -device help 2>&1 | grep -q "\"$dev\"" ||
                die "QEMU lacks the $dev device (required for --pbr)"
        done
    else
        "$QEMU_BIN" -device help 2>&1 | grep -q "i2c_mctp_cxl" || die "QEMU lacks i2c_mctp_cxl device (required for MCTP testing)"
    fi
    check_host_requirements
}

build_cxl_fmd() {
    log "Building cxl-fmd..."
    # Use codeconstruct mctpd D-Bus interface (not OpenBMC)
    meson setup "$WORKDIR/build" "$PROJECT_DIR" \
        -Dlibcxlmi:mctpd=codeconstruct \
        > "$WORKDIR/meson.log" 2>&1 || { cat "$WORKDIR/meson.log"; die "Meson setup failed"; }
    meson compile -C "$WORKDIR/build" \
        >> "$WORKDIR/meson.log" 2>&1 || { cat "$WORKDIR/meson.log"; die "Build failed"; }
}

create_initramfs() {
    log "Creating initramfs..."
    local initramfs_dir="$WORKDIR/initramfs"
    mkdir -p "$initramfs_dir"/{bin,dev,proc,sys,tmp,lib,lib64,etc,run,var/run}

    # Compile and copy init
    gcc -O2 -Wall -DMCTP_TEST "$SCRIPT_DIR/qemu-init.c" -o "$WORKDIR/init" || die "Failed to compile init"
    copy_binary_with_libs "$WORKDIR/init" "$initramfs_dir" "init"
    copy_binary_with_libs "$WORKDIR/build/cxl-fmd" "$initramfs_dir" "bin/cxl-fmd"

    # Copy libcxlmi from build directory
    local libcxlmi="$WORKDIR/build/subprojects/libcxlmi/src/libcxlmi.so"
    if [ -f "$libcxlmi" ]; then
        cp "$libcxlmi" "$initramfs_dir/lib/"
    fi

    # Copy mctp tools and dbus
    for tool in mctp mctpd busctl dbus-daemon sh; do
        local tool_path=""
        tool_path=$(command -v "$tool" 2>/dev/null) || true
        if [ -z "$tool_path" ]; then
            for p in /usr/local/sbin/$tool /usr/sbin/$tool /usr/local/bin/$tool; do
                if [ -x "$p" ]; then
                    tool_path="$p"
                    break
                fi
            done
        fi
        [ -z "$tool_path" ] && continue
        copy_binary_with_libs "$tool_path" "$initramfs_dir" "bin/$tool"
    done

    # Verify critical tools
    [ ! -f "$initramfs_dir/bin/mctp" ] && log "Warning: mctp tool not found"
    [ ! -f "$initramfs_dir/bin/mctpd" ] && log "Warning: mctpd not found"
    [ ! -f "$initramfs_dir/bin/dbus-daemon" ] && log "Warning: dbus-daemon not found"

    # Create dbus configuration
    if [ -f "$initramfs_dir/bin/dbus-daemon" ]; then
        mkdir -p "$initramfs_dir/etc/dbus-1"
        mkdir -p "$initramfs_dir/usr/share/dbus-1/system-services"
        mkdir -p "$initramfs_dir/usr/share/dbus-1/system.d"

        cat > "$initramfs_dir/etc/passwd" <<'PASSWD'
root:x:0:0:root:/root:/bin/sh
messagebus:x:106:110::/nonexistent:/usr/sbin/nologin
PASSWD
        cat > "$initramfs_dir/etc/group" <<'GROUP'
root:x:0:
messagebus:x:110:
GROUP

        cat > "$initramfs_dir/usr/share/dbus-1/system.conf" <<'DBUSCONF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <fork/>
  <pidfile>/run/dbus/pid</pidfile>
  <listen>unix:path=/run/dbus/system_bus_socket</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow user="*"/>
    <allow own="*"/>
    <allow send_type="method_call"/>
    <allow send_type="method_return"/>
    <allow send_type="error"/>
    <allow send_type="signal"/>
    <allow receive_type="method_call"/>
    <allow receive_type="method_return"/>
    <allow receive_type="error"/>
    <allow receive_type="signal"/>
  </policy>
</busconfig>
DBUSCONF
    fi

    # Minimal device nodes
    mknod -m 622 "$initramfs_dir/dev/console" c 5 1 2>/dev/null || true
    mknod -m 666 "$initramfs_dir/dev/null" c 1 3 2>/dev/null || true

    (cd "$initramfs_dir" && find . -print0 | cpio --null -o -H newc 2>/dev/null) | \
        gzip -9 > "$WORKDIR/initramfs.cpio.gz"
}

run_qemu() {
    log "Starting QEMU with CXL switch topology and MCTP I2C..."

    # Create sparse memory backing files
    truncate -s 1M "$WORKDIR/cxl-lsa1.raw"
    truncate -s 1M "$WORKDIR/cxl-lsa2.raw"
    truncate -s 256M "$WORKDIR/cxl-mem1.raw"
    truncate -s 512M "$WORKDIR/cxl-mem2.raw"

    local append_opts="console=ttyS0 panic=-1 rdinit=/init cxlfmd_test.mctp=1"
    [ -n "$VERBOSE" ] && append_opts="$append_opts cxlfmd_test.verbose=1"

    # Pass MCTP configuration
    append_opts="$append_opts cxlfmd_test.mctp_net=$MCTP_NET"
    append_opts="$append_opts cxlfmd_test.switch_eid=$SWITCH_EID"
    append_opts="$append_opts cxlfmd_test.type3_1_eid=$TYPE3_1_EID"
    append_opts="$append_opts cxlfmd_test.type3_2_eid=$TYPE3_2_EID"
    append_opts="$append_opts cxlfmd_test.switch_i2c_addr=$SWITCH_I2C_ADDR"
    append_opts="$append_opts cxlfmd_test.type3_1_i2c_addr=$TYPE3_1_I2C_ADDR"
    append_opts="$append_opts cxlfmd_test.type3_2_i2c_addr=$TYPE3_2_I2C_ADDR"

    # QEMU topology, which tests/qemu/test_qemu.py expects as "mctp":
    # - pxb-cxl (CXL host bridge)
    #   - cxl-rp (root port)
    #     - cxl-upstream (switch upstream port, sn 1234)
    #       - cxl-downstream port 0 -> cxl-type3 (cxl-pmem1, sn 3, 256M)
    #       - cxl-downstream port 1 -> virtio-rng (placeholder)
    #       - cxl-downstream port 2 -> cxl-type3 (cxl-pmem2, sn 4, 512M)
    # - aspeed.i2c.bus.0 (I2C bus for MCTP transport)
    #   - i2c_mctp_cxl devices for switch and Type3 devices

    run_qemu_and_test mctp "$append_opts" \
        -machine q35,accel=kvm,cxl=on -m 2G -smp 4 -cpu host \
        -kernel "$KERNEL" \
        -initrd "$WORKDIR/initramfs.cpio.gz" \
        -object memory-backend-file,id=cxl-mem1,mem-path="$WORKDIR/cxl-mem1.raw",size=256M \
        -object memory-backend-file,id=cxl-mem2,mem-path="$WORKDIR/cxl-mem2.raw",size=512M \
        -object memory-backend-file,id=cxl-lsa1,mem-path="$WORKDIR/cxl-lsa1.raw",size=1M \
        -object memory-backend-file,id=cxl-lsa2,mem-path="$WORKDIR/cxl-lsa2.raw",size=1M \
        -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1,hdm_for_passthrough=true \
        -device cxl-rp,port=0,bus=cxl.1,id=cxl_rp_port0,chassis=0,slot=2 \
        -device cxl-upstream,port=2,sn=1234,bus=cxl_rp_port0,id=us0,addr=0.0,multifunction=on, \
        -device cxl-switch-mailbox-cci,bus=cxl_rp_port0,addr=0.1,target=us0 \
        -device cxl-downstream,port=0,bus=us0,id=swport0,chassis=0,slot=4 \
        -device cxl-downstream,port=1,bus=us0,id=swport1,chassis=0,slot=5 \
        -device cxl-downstream,port=2,bus=us0,id=swport2,chassis=0,slot=6 \
        -device cxl-type3,bus=swport0,memdev=cxl-mem1,id=cxl-pmem1,lsa=cxl-lsa1,sn=3 \
        -device cxl-type3,bus=swport2,memdev=cxl-mem2,id=cxl-pmem2,lsa=cxl-lsa2,sn=4 \
        -device virtio-rng-pci,bus=swport1 \
        -machine cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G,cxl-fmw.0.interleave-granularity=1k \
        -device i2c_mctp_cxl,bus=aspeed.i2c.bus.0,address=$SWITCH_I2C_ADDR,target=us0 \
        -device i2c_mctp_cxl,bus=aspeed.i2c.bus.0,address=$TYPE3_1_I2C_ADDR,target=cxl-pmem1 \
        -device i2c_mctp_cxl,bus=aspeed.i2c.bus.0,address=$TYPE3_2_I2C_ADDR,target=cxl-pmem2
}

# The PBR switch of --pbr, on MCTP over USB, booted twice: tests/qemu/
# test_qemu.py expects it as "pbr", then as "pbr-manage":
# - cxl-pbr-switch (sn 0x5000), which sits on no bus
# - pxb-cxl (CXL host bridge)
#   - cxl-rp (root port)
#     - cxl-upstream (switch upstream port 2, sn 1234, pbr-switch=pbr0)
#       - cxl-downstream port 0, with nothing on it
#       - cxl-downstream port 1 -> virtio-rng (placeholder)
# - usb-ehci, with a usb-cxl-mctp for the switch
#
# No Type 3 device: QEMU's MCTP CCI of one answers no Identify Memory
# Device, and the switch reports one on its port as an MLD that answers no
# Get LD Info. The switch is what the topology is for.
run_qemu_pbr() {
    log "Starting QEMU with a PBR switch on MCTP over USB..."

    local append_opts="console=ttyS0 panic=-1 rdinit=/init cxlfmd_test.mctp=1"
    [ -n "$VERBOSE" ] && append_opts="$append_opts cxlfmd_test.verbose=1"
    # the switch's
    append_opts="$append_opts cxlfmd_test.mctp_usb=1"

    # The commas are QEMU's, inside one argument
    # shellcheck disable=SC2054
    local qemu_args=(
        -machine q35,accel=kvm,cxl=on -m 2G -smp 4 -cpu host
        -kernel "$KERNEL"
        -initrd "$WORKDIR/initramfs.cpio.gz"
        -device cxl-pbr-switch,id=pbr0,sn=0x5000
        -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1,hdm_for_passthrough=true
        -device cxl-rp,port=0,bus=cxl.1,id=cxl_rp_port0,chassis=0,slot=2
        -device cxl-upstream,port=2,sn=1234,bus=cxl_rp_port0,id=us0,addr=0.0,multifunction=on,pbr-switch=pbr0
        -device cxl-switch-mailbox-cci,bus=cxl_rp_port0,addr=0.1,target=us0
        -device cxl-downstream,port=0,bus=us0,id=swport0,chassis=0,slot=4
        -device cxl-downstream,port=1,bus=us0,id=swport1,chassis=0,slot=5
        -device virtio-rng-pci,bus=swport1
        -machine cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G,cxl-fmw.0.interleave-granularity=1k
        -device usb-ehci,id=ehci,bus=pcie.0
        -device usb-cxl-mctp,bus=ehci.0,id=usb0,target=us0
    )

    # A claim cannot be taken back, and the PBR switch forgets it only on
    # a machine reset: each run is a boot of its own. The second restarts
    # cxl-fmd once its tests pass, with the same state directory.
    local rc=0
    RUN_DIR="$WORKDIR/observe" run_qemu_and_test pbr \
        "$append_opts" "${qemu_args[@]}" || rc=1
    RUN_DIR="$WORKDIR/manage" RESTART=1 run_qemu_and_test pbr-manage \
        "$append_opts cxlfmd_test.pbr_manage=1" "${qemu_args[@]}" || rc=1
    check_claimed_once "$WORKDIR/manage/serial.log" || rc=1
    RESULT=$rc
    return $rc
}

# check_claimed_once <serial log>: cxl-fmd, restarted with its state
# directory, keeps the FM UUID it made (fm-uuid), finds the switch its own
# by the Primary FM UUID of Identify PBR Component, and sends no second
# Claim Ownership, Operation 00h: the boot logged one, and one claim that
# ended with the switch its own, and the switch was this FM's in both
# runs; the first run exited 0 at the restart. The journal record of the claim is not looked at: each start-up
# writes the journal again, once discovery is over, with only the
# operations not ended (fmd_journal_compact()), which a claim that ended
# is not; the discovery tests check the record.
check_claimed_once() {
    local serial="$1" registered claimed ours made uuids status
    registered=$(grep -c 'Claim Ownership: registering as its primary FM' "$serial")
    claimed=$(grep -c 'claimed: this FM is its primary FM' "$serial")
    ours=$(grep -c 'PBR switch with the PID 002h, this FM its primary' "$serial")
    made=$(grep -c 'FM UUID .*, new, kept in' "$serial")
    uuids=$(grep -o -E 'FM UUID [0-9a-f-]+' "$serial" | sort -u | wc -l)
    status=$(grep -o -E 'CXL_FMD_RESTART_STATUS=[0-9]+' "$serial" | cut -d= -f2)
    if [ "$registered" = 1 ] && [ "$claimed" = 1 ] && [ "$ours" = 2 ] &&
       [ "$made" = 1 ] && [ "$uuids" = 1 ] && [ "$status" = 0 ]; then
        log "Restarted: one Claim Ownership in all, the switch this FM's in both runs"
        return 0
    fi
    log "=== TESTS FAILED: $registered Claim Ownership sent, $claimed claim(s)" \
        "ended, the switch this FM's in $ours run(s), $made FM UUID(s) made," \
        "$uuids FM UUID(s) in all, exit ${status:-none} at the restart ==="
    return 1
}

# Parse arguments
KERNEL=""
while [ $# -gt 0 ]; do
    case "$1" in
        -k|--kernel) KERNEL="$2"; shift 2 ;;
        -q|--qemu) QEMU_BIN="$2"; shift 2 ;;
        -t|--timeout) TIMEOUT="$2"; shift 2 ;;
        -P|--pbr) PBR="1"; shift ;;
        -v|--verbose) VERBOSE="1"; shift ;;
        -h|--help) usage 0 ;;
        *) die "Unknown option: $1" ;;
    esac
done
[ -z "$KERNEL" ] && usage

WORKDIR=$(mktemp -d -t cxl-fmd-mctp-test.XXXXXX)
check_requirements
build_cxl_fmd
create_initramfs
if [ -n "$PBR" ]; then
    run_qemu_pbr
else
    run_qemu
fi
