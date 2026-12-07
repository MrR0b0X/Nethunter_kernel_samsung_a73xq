#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Builds the dedicated AnyKernel TWRP recovery zips for Galaxy A73 5G (SM-A736B, a73xq)
# Phase 1 bring-up directly from bsp612/out/dist (no A52s ROM dump required):
#   drivers612/realboot/twrp/mk-a73-phase1-zip.sh [name] [out dir]
#
# What it packages:
#   - kernel/Image                      GKI 6.12.81 kernel (with COMMAND_LINE_SIZE=4096)
#   - kernel/vendor_boot.dtb            yupik.dtb + bsp612/dts/a73xq-bringup-overlay.dts
#   - kernel/vendor-cmdline.txt         safe Phase 1 cmdline (clk/pd/regulator_ignore_unused,
#                                       first_stage_console=2)
#   - kernel/vendor-ramdisk-a73.cpio.lz4 core 6.12 first-stage modules (UFS, USB 2.0 + EUD,
#                                       PMIC/SPMI, clocks, pinctrl, PON/keys, zram) replacing
#                                       the 5.4 /lib/modules/modules.load
#   - kernel/dtbo.raw                   padded 1-entry a73xq dtbo (dtc -@ -p 65536), verified
#                                       with fdtoverlay and ABL libufdt emulation (ufdt-host)
#   - bin/a52boot                       static arm64 repacker (preserves ROM ramdisk, fstab,
#                                       OS patch level and AVB footer; automatic backup)
#
# Outputs:
#   a73xq-k612-<name>-twrp.zip
#   a73xq-k612-restore-twrp.zip
#   README-A73-PHASE1.txt
#   SHA256SUMS
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
BSP=$TOP/bsp612
DIST=${DIST:-$BSP/out/dist}
AKD=$(cd "$HERE/../anykernel/a52boot" && pwd)
UFDT_CHECK=$TOP/drivers612/realboot/tools/ufdt-host/check.sh

NAME=${1:-phase1}
OUT=${2:-$TOP/drivers612/realboot/out/a73-$NAME-ak}

die() { printf "mk-a73-phase1-zip: %b\n" "$*" >&2; exit 1; }

for req in "$DIST/Image" "$DIST/System.map" "$DIST/dtb/yupik.dtb" "$DIST/first-stage.a52sxq.list"; do
	[ -f "$req" ] || die "missing $req (run bsp612/assemble.sh && bsp612/build.sh first)"
done
for tool in dtc fdtoverlay fdtget fdtput cpio lz4 depmod python3; do
	command -v "$tool" >/dev/null 2>&1 || die "missing required host tool: $tool"
done

# Verify COMMAND_LINE_SIZE=4096 in System.map (A73 ABL appends ~3.2 KiB cmdline)
CLS=$(python3 -I - "$DIST/System.map" <<'PY'
import sys
lines = open(sys.argv[1]).read().splitlines()
for i, l in enumerate(lines):
    parts = l.split()
    if len(parts) >= 3 and parts[2] == "boot_command_line" and i + 1 < len(lines):
        nxt = lines[i + 1].split()
        print(int(nxt[0], 16) - int(parts[0], 16))
        break
PY
)
[ -n "$CLS" ] && [ "$CLS" -ge 4096 ] || die "boot_command_line size is ${CLS:-?} (< 4096): apply drivers612/realboot/patches/bsp612-kernel-0001-arm64-COMMAND_LINE_SIZE-4096.patch before building bsp612"
echo "== kernel check: boot_command_line=$CLS bytes (>= 4096)"

echo "== building static a52boot (arm64 + host)"
"$AKD/build.sh" > /dev/null
AKH=$AKD/out/a52boot-host
AKA=$AKD/out/a52boot-arm64

ST=$(mktemp -d "${TMPDIR:-/tmp}/a73xq-ak.XXXXXX")
trap 'rm -rf "$ST"' EXIT

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

Z1=$ST/z1
K=$Z1/kernel
mkdir -p "$K"

# ---------------------------------------------------------------- 1. Kernel Image
cp "$DIST/Image" "$K/Image"
KREL=$(ls "$DIST/lib/modules" | head -n 1)
[ -n "$KREL" ] || die "cannot determine kernel release under $DIST/lib/modules"
echo "== kernel release: $KREL"

# ---------------------------------------------------------------- 2. Merged A73 Phase 1 DTB
echo "== building vendor_boot.dtb (yupik.dtb + a73xq-bringup-overlay.dts)"
dtc -q -@ -I dts -O dtb -o "$ST/a73xq-bringup.dtbo" "$BSP/dts/a73xq-bringup-overlay.dts"
fdtoverlay -i "$DIST/dtb/yupik.dtb" -o "$K/vendor_boot.dtb" "$ST/a73xq-bringup.dtbo"

# Keep base yupik IDs on vendor_boot.dtb so ABL matches base (<0 0>) then applies dtbo (<0x22 2>).
fdtput -t x "$K/vendor_boot.dtb" / qcom,msm-id 0x1db 0x10000 0x203 0x10000
fdtput -t x "$K/vendor_boot.dtb" / qcom,board-id 0x0 0x0
fdtput -t s "$K/vendor_boot.dtb" / model "Samsung A73XQ PROJECT (bsp612 $NAME)"

# Replace Qualcomm's yupik default bootargs with the tested 6.12 set (ABL appends to /chosen/bootargs).
DTB_BOOTARGS="android_arch_task_struct_size=512 rcupdate.rcu_expedited=1 rcu_nocbs=0-7 kpti=0 arm64.nosme sysctl.kernel.sched_pelt_multiplier=4 no-steal-acc irqaffinity=0-1 kasan=off cgroup_disable=pressure restrict_cma_redirect=false"
fdtput -c "$K/vendor_boot.dtb" /chosen 2>/dev/null || true
fdtput -t s "$K/vendor_boot.dtb" /chosen bootargs "$DTB_BOOTARGS"

# Offline DTB sanity checks (ramoops 1 MiB, A73 removed_mem 0x7d00000, ABL/hypervisor targets)
strings "$K/vendor_boot.dtb" | grep -qx '__symbols__' || die "vendor_boot.dtb lacks /__symbols__"
fdtget -l "$K/vendor_boot.dtb" /reserved-memory | grep -qix 'ramoops@f0b00000' || die "missing ramoops@F0B00000"
RAMOOPS_REG=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/ramoops@F0B00000 reg)
[ "$RAMOOPS_REG" = "0 f0b00000 0 100000" ] || die "unexpected ramoops reg: $RAMOOPS_REG (expected 0 f0b00000 0 100000)"
REMOVED_REG=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/removed_region@c0000000 reg)
[ "$REMOVED_REG" = "0 c0000000 0 7d00000" ] || die "unexpected removed_region reg: $REMOVED_REG (expected 0 c0000000 0 7d00000)"
fdtget "$K/vendor_boot.dtb" /soc/qcom,wdt@17c10000 compatible >/dev/null || die "missing /soc/qcom,wdt@17c10000"
fdtget "$K/vendor_boot.dtb" /soc/timer compatible >/dev/null || die "missing /soc/timer"
fdtget "$K/vendor_boot.dtb" /firmware/android compatible >/dev/null || die "missing /firmware/android"
DTB_SZ=$(stat -c %s "$K/vendor_boot.dtb")
[ "$DTB_SZ" -lt $((0x201000)) ] || die "vendor_boot.dtb too large ($DTB_SZ >= 0x201000)"
echo "  vendor_boot.dtb: $DTB_SZ bytes, ramoops=0xf0b00000+0x100000, removed_mem=0xc0000000+0x7d00000"

# ---------------------------------------------------------------- 3. Padded A73 DTBO + ABL libufdt check
echo "== building dtbo.raw (dtc -@ -p 65536)"
sed "s|@MARKER@|a73-$NAME|" "$TOP/drivers612/realboot/dts/a73xq-realboot-dtbo.dts" > "$ST/dtbo.dts"
dtc -q -@ -p 65536 -I dts -O dtb -o "$ST/a73xq-realboot.dtbo" "$ST/dtbo.dts"
strings "$ST/a73xq-realboot.dtbo" | grep -qx '__fixups__' || die "dtbo lacks /__fixups__"
fdtoverlay -i "$K/vendor_boot.dtb" -o "$ST/merged-by-abl.dtb" "$ST/a73xq-realboot.dtbo"
MERGED_SZ=$(stat -c %s "$ST/merged-by-abl.dtb")
[ "$MERGED_SZ" -lt $((0x201000)) ] || die "merged dtb too large ($MERGED_SZ >= 0x201000)"
[ "$(fdtget "$ST/merged-by-abl.dtb" /soc a73xq,realboot)" = "a73-$NAME" ] || die "dtbo marker not applied"

if [ -d "$TOP/donors/abl-edk2/EmbeddedPkg/Library/LibUfdt" ]; then
	echo "== verifying ABL libufdt merge slack (ufdt-host)"
	"$UFDT_CHECK" "$K/vendor_boot.dtb" "$ST/a73xq-realboot.dtbo" 16384
else
	echo "WARNING: donors/abl-edk2 missing — skipping ABL libufdt slack check"
fi

# Pack 1-entry Android DTBO table (magic 0xd7b7ab1e, page_size 4096) without external mkdtboimg
python3 -I - "$ST/a73xq-realboot.dtbo" "$K/dtbo.raw" <<'PY'
import struct, sys
dtbo = open(sys.argv[1], "rb").read()
page = 4096
hdr_sz = 32
ent_sz = 32
off = hdr_sz + ent_sz
total = off + len(dtbo)
hdr = struct.pack(">8I", 0xd7b7ab1e, total, hdr_sz, ent_sz, 1, hdr_sz, page, 0)
ent = struct.pack(">8I", len(dtbo), off, 0, 0, 0, 0, 0, 0)
blob = hdr + ent + dtbo
pad = (-len(blob)) % page
open(sys.argv[2], "wb").write(blob + b"\x00" * pad)
PY
"$AKH" info "$K/dtbo.raw" | grep -qx 'type=dtbo' || die "a52boot rejected dtbo.raw"
echo "  dtbo.raw: $(stat -c %s "$K/dtbo.raw") bytes"

# ---------------------------------------------------------------- 4. Vendor cmdline
cat > "$K/vendor-cmdline.txt" <<'EOF'
console=null androidboot.hardware=qcom androidboot.memcg=1 androidboot.usbcontroller=a600000.dwc3 loop.max_part=7 firmware_class.path=/vendor/firmware_mnt/image,/vendor/firmware iptable_raw.raw_before_defrag=1 ip6table_raw.raw_before_defrag=1 printk.devkmsg=on clk_ignore_unused pd_ignore_unused regulator_ignore_unused androidboot.a52sxq.k612vb=1 androidboot.a73xq.k612phase1=1 androidboot.first_stage_console=2
EOF

# ---------------------------------------------------------------- 5. First-stage modules ramdisk fragment
echo "== assembling first-stage modules fragment (vendor-ramdisk-a73.cpio.lz4)"
RD=$ST/rd
LM=$RD/lib/modules
mkdir -p "$LM"

# Include a52boot fragment marker so a52boot recognizes and replaces previous installs cleanly.
printf 'a73xq-k612-%s\n' "$NAME" > "$RD/a52sxq-k612.fragment"

python3 -I - "$DIST" "$KREL" "$LM" <<'PY'
import os, shutil, sys

dist, krel, lm = sys.argv[1], sys.argv[2], sys.argv[3]
modroot = os.path.join(dist, "lib", "modules", krel)

# Read full depmap from dist
dep = {}
relpath = {}
with open(os.path.join(modroot, "modules.dep")) as f:
    for line in f:
        line = line.strip()
        if not line or ":" not in line:
            continue
        k, v = line.split(":", 1)
        name = os.path.basename(k)
        relpath[name] = k
        dep[name] = [os.path.basename(x) for x in v.split()]

# Blocklisted / dangerous modules never loaded in Phase 1 (see bsp612/README.md)
BLOCK = {
    "qcom-dload-mode.ko",
    "gh_virt_wdt.ko",
    "qcom_wdt_core.ko",
    "tz_log_dlkm.ko",
    "sdhci-msm.ko",
    "cqhci.ko",
    "phy-msm-ssusb-qmp.ko",
    "msm_sharedmem.ko",
    "qcom_edac.ko",
}

seeds = []
with open(os.path.join(dist, "first-stage.a52sxq.list")) as f:
    for line in f:
        s = os.path.basename(line.strip())
        if s.endswith(".ko") and s not in BLOCK:
            seeds.append(s)

# Ensure USB extcon (eud), reboot-reason, and GKI zram/zsmalloc are included
for extra in ("eud.ko", "qcom-reboot-reason.ko", "zsmalloc.ko", "zram.ko"):
    if extra in relpath and extra not in seeds and extra not in BLOCK:
        seeds.append(extra)

order = []
seen = set()
def visit(m):
    if m in seen or m in BLOCK:
        return
    if m not in relpath:
        return
    seen.add(m)
    for d in dep.get(m, []):
        visit(d)
    order.append(m)

for s in seeds:
    visit(s)

for m in order:
    shutil.copy2(os.path.join(modroot, relpath[m]), os.path.join(lm, m))

with open(os.path.join(lm, "modules.load"), "w") as f:
    for m in order:
        f.write(m + "\n")

# Flat modules.dep with NO trailing blank spaces (libmodprobe rejects trailing blank lines)
with open(os.path.join(lm, "modules.dep"), "w") as f:
    for m in order:
        deps = [d for d in dep.get(m, []) if d in seen]
        if deps:
            f.write(f"{m}: {' '.join(deps)}\n")
        else:
            f.write(f"{m}:\n")

# Filter modules.alias to only modules we actually ship
shipped_modnames = {os.path.splitext(m)[0].replace("-", "_") for m in order}
aliases = []
alias_src = os.path.join(modroot, "modules.alias")
if os.path.isfile(alias_src):
    with open(alias_src) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "alias" and parts[2].replace("-", "_") in shipped_modnames:
                aliases.append(line)
with open(os.path.join(lm, "modules.alias"), "w") as f:
    f.writelines(aliases)

# Empty softdep preserves our explicit load order in modules.load
open(os.path.join(lm, "modules.softdep"), "w").close()
open(os.path.join(lm, "modules.options"), "w").close()
with open(os.path.join(lm, "modules.blocklist"), "w") as f:
    for b in sorted(BLOCK):
        f.write(f"blocklist {os.path.splitext(b)[0].replace('-', '_')}\n")

print(f"  staged {len(order)} first-stage modules ({sum(os.path.getsize(os.path.join(lm, m)) for m in order)/1e6:.2f} MB)")
PY

(cd "$RD" && find . -mindepth 1 | LC_ALL=C sort | cpio -o -H newc --quiet --owner=0:0) | lz4 -l -12 -q > "$K/vendor-ramdisk-a73.cpio.lz4"
# Append 4-byte LZ4-legacy end marker (chunk size 0) so Linux unlz4 stops cleanly before
# One UI's gzip boot ramdisk (otherwise unlz4 reads the gzip header as a chunk length and panics).
printf '\0\0\0\0' >> "$K/vendor-ramdisk-a73.cpio.lz4"
echo "  vendor-ramdisk-a73.cpio.lz4: $(stat -c %s "$K/vendor-ramdisk-a73.cpio.lz4") bytes"

# ---------------------------------------------------------------- 6. Stage install + restore zips
stage_meta() { # <dir> <mode> <title> <need tmp kb>
	local d=$1
	mkdir -p "$d/META-INF/com/google/android" "$d/META-INF/com/android" "$d/bin"
	install -m 0755 "$HERE/update-binary-a73" "$d/META-INF/com/google/android/update-binary"
	install -m 0644 "$HERE/updater-script" "$d/META-INF/com/google/android/updater-script"
	printf 'ota-type=BLOCK\npre-device=a73xq\n' > "$d/META-INF/com/android/metadata"
	install -m 0644 "$AKA" "$d/bin/a52boot"
	cat > "$d/README-A73-PHASE1.txt" <<EOF
Galaxy A73 5G (SM-A736B, a73xq) - Linux 6.12 Phase 1 bring-up ($NAME / $KREL)

What this zip contains:
- GKI 6.12.81 Image (COMMAND_LINE_SIZE=4096)
- Minimal A73 6.12 DTB (removed_mem=0x7d00000, qseecom 28M/32M, ramoops=1 MiB @ 0xf0b00000,
  L2C 1.8V always-on, L7C 3.3V, UFS, USB 2.0, PMIC PON/keys; NO display/touch/IFPMIC yet)
- Core 6.12 first-stage modules (replacing the 5.4 modules.load)
- Padded a73xq dtbo (dtc -@ -p 65536)

Install (TWRP):
1. Flash a73xq-k612-$NAME-twrp.zip (takes an automatic backup to /sdcard/a73-k612-backup or /cache).
2. Reboot. Even if Android UI does not come up yet (display driver is intentionally excluded in Phase 1),
   pstore/ramoops stays at 0xf0b00000 (1 MiB) so rebooting back to TWRP or 5.4 exposes console-ramoops-0
   and dmesg-ramoops-0.
3. Rollback: flash a73xq-k612-restore-twrp.zip in TWRP (or restore boot/vendor_boot/dtbo from backup).
EOF
	{
		echo "MODE=$2"
		echo "TITLE=$3"
		echo "KREL=$KREL"
		echo "ADDON=none"
		echo "NEED_TMP_KB=$4"
		echo "ICE_RAW=0"
	} > "$d/a73-k612.conf"
}

sums() {
	(cd "$1" && find . -type f ! -path './META-INF/*' ! -name SHA256SUMS | sed 's#^\./##' | LC_ALL=C sort |
		xargs sha256sum) > "$1.sums"
	mv "$1.sums" "$1/SHA256SUMS"
}

PARTS_KB=$(( (100663296 + 100663296 + 25165824) / 1024 ))
chmod 0644 "$K"/*
kb=$(du -sk --apparent-size "$Z1" | cut -f1)
stage_meta "$Z1" ak "Linux 6.12 Phase 1 ($NAME / $KREL) for Galaxy A73 5G (SM-A736B)" $((kb * 2 + PARTS_KB * 2 + 80000 + 16384))
sums "$Z1"

Z2=$ST/z2
stage_meta "$Z2" akrestore "restore Galaxy A73 5G boot/vendor_boot/dtbo from 6.12 backup" $((PARTS_KB * 2 + 16384))
sums "$Z2"

echo "== zipping"
ZK=a73xq-k612-$NAME-twrp.zip
ZS=a73xq-k612-restore-twrp.zip
python3 -I "$HERE/detzip.py" "$OUT/$ZK" "$Z1"
python3 -I "$HERE/detzip.py" "$OUT/$ZS" "$Z2"
cp "$Z1/README-A73-PHASE1.txt" "$OUT/README-A73-PHASE1.txt"
chmod 0644 "$OUT/$ZK" "$OUT/$ZS" "$OUT/README-A73-PHASE1.txt"
(cd "$OUT" && sha256sum "$ZK" "$ZS" README-A73-PHASE1.txt > SHA256SUMS)
for z in "$ZK" "$ZS"; do unzip -tq "$OUT/$z" > /dev/null || die "$z: unzip -t failed"; done
ls -lh "$OUT"
cat "$OUT/SHA256SUMS"
