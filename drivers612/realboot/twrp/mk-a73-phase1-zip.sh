#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Builds the dedicated AnyKernel TWRP recovery zips for Galaxy A73 5G (SM-A736B, a73xq)
# Phase 1 / 1.5 bring-up directly from bsp612/out/dist + drivers612/secure (no A52s ROM dump):
#   drivers612/realboot/twrp/mk-a73-phase1-zip.sh [name] [out dir]
#
# What it packages:
#   - kernel/Image                      GKI 6.12.81 kernel (COMMAND_LINE_SIZE=4096 + PROCA magic
#                                       0xecefecef at header offset 0x28)
#   - kernel/vendor_boot.dtb            yupik.dtb + bsp612/dts/a73xq-bringup-overlay.dts
#   - kernel/vendor-cmdline.txt         safe Phase 1.5 cmdline (clk/pd/regulator_ignore_unused,
#                                       log_buf_len=1M, k612vb=1, first_stage_console=2)
#   - kernel/vendor-ramdisk-a73.cpio.lz4 core 6.12 first-stage modules (UFS + raw ICE, USB 2.0 +
#                                       phy-generic + EUD, PMIC/SPMI, clocks, pinctrl, PON/keys,
#                                       zram) + TrustZone/ION secure stack (si_core_module,
#                                       ioncompat, qseecom_dlkm, smcinvoke_dlkm, sps_drv,
#                                       qce50_dlkm, qcedev-mod_dlkm; NO tz_log_dlkm) +
#                                       modules.options (SHM_BRIDGE_OFF + ICE_RAW) +
#                                       /force_debuggable + /adb_debug.prop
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
SECURE_OUT=${SECURE_OUT:-$TOP/drivers612/secure/out-a73}
PHASE2_OUT=${PHASE2_OUT:-$TOP/drivers612/display/out-a73}
PHASE3_OUT=${PHASE3_OUT:-$TOP/drivers612/touch/out-a73}
PHASE4_OUT=${PHASE4_OUT:-$TOP/drivers612/wifibt/out-a73}
PHASE5_OUT=${PHASE5_OUT:-$TOP/drivers612/busdcvs/out-a73}
PHASE6_OUT=${PHASE6_OUT:-$TOP/drivers612/power/out-a73}
PHASE7_OUT=${PHASE7_OUT:-$TOP/drivers612/audio/out-a73}
VIDEO_OUT=${VIDEO_OUT:-$TOP/drivers612/gpu-video/video/out-a73}
FP_OUT=${FP_OUT:-$TOP/drivers612/fingerprint/out-a73}
MODEM_OUT=${MODEM_OUT:-$TOP/drivers612/modem/out-a73}
NFC_OUT=${NFC_OUT:-$TOP/drivers612/nfc/out-a73}
SENSORS_OUT=${SENSORS_OUT:-$TOP/drivers612/sensors-factory/out-a73}
ONEUI_OUT=${ONEUI_OUT:-$TOP/drivers612/samsung-oneui/out-a73}
CAMERA_OUT=${CAMERA_OUT:-$TOP/drivers612/camera/out-a73}
I2C_GPIO_OUT=${I2C_GPIO_OUT:-$TOP/drivers612/camera/i2c-gpio-out-a73}
PROCA_MAGIC=${PROCA_MAGIC:-1}
SHM_BRIDGE_OFF=${SHM_BRIDGE_OFF:-1}
ICE_RAW=${ICE_RAW:-1}
GPU_BUSY_UP=${GPU_BUSY_UP:-75}
AKD=$(cd "$HERE/../anykernel/a52boot" && pwd)
UFDT_CHECK=$TOP/drivers612/realboot/tools/ufdt-host/check.sh

NAME=${1:-aurora-v1.2}
OUT=${2:-$TOP/drivers612/realboot/out/a73-$NAME-ak}

die() { printf "mk-a73-phase1-zip: %b\n" "$*" >&2; exit 1; }

for req in "$DIST/Image" "$DIST/System.map" "$DIST/dtb/yupik.dtb" "$DIST/first-stage.a52sxq.list"; do
	[ -f "$req" ] || die "missing $req (run bsp612/assemble.sh && bsp612/build.sh first)"
done
for tool in cpp dtc fdtoverlay fdtget fdtput cpio lz4 depmod modinfo od python3; do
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
if [ "$PROCA_MAGIC" = 1 ]; then
	# Arm64 Image header res3 (offset 0x28, Samsung's _proca_conf_offset) = 0xecefecef, matching
	# 5.4 head.S / UN1CA patches/proca so PROCA TA accepts that PROCA config is absent.
	[ "$(od -An -tx1 -j40 -N4 "$K/Image" | tr -d ' \n')" = 00000000 ] || die "PROCA_MAGIC=1: Image header 0x28 is not zero"
	printf '\xef\xec\xef\xec' | dd of="$K/Image" bs=1 seek=40 conv=notrunc status=none
	[ "$(od -An -tx1 -j40 -N4 "$K/Image" | tr -d ' \n')" = efecefec ] || die "PROCA_MAGIC=1: header patch failed"
	[ "$(cmp -l "$DIST/Image" "$K/Image" | wc -l)" = 4 ] || die "PROCA_MAGIC=1: unexpected byte diff count"
	echo "== kernel Image: PROCA header magic 0xecefecef written at offset 0x28 (4 bytes)"
fi
KREL=$(ls "$DIST/lib/modules" | head -n 1)
[ -n "$KREL" ] || die "cannot determine kernel release under $DIST/lib/modules"
KVER=${KREL%%-*}
echo "== kernel release: $KREL (kver: $KVER)"

# ---------------------------------------------------------------- 2. Merged A73 Phase 8 DTB (all Phase 1-7.5 nodes + Modem/IPA + NFC PN547 + Argos + A73 Camera)
echo "== building vendor_boot.dtb (yupik.dtb + full A73 Phase 8 hardware tree)"
DISP_DIR=$TOP/drivers612/display
GPU_DIR=$TOP/drivers612/gpu-video/gpu
VIDEO_DIR=$TOP/drivers612/gpu-video/video
TOUCH_DIR=$TOP/drivers612/touch
POWER_DIR=$TOP/drivers612/power
AUDIO_DIR=$TOP/drivers612/audio
FASTRPC_DIR=$TOP/drivers612/secure/adsprpc
VIB_DIR=$TOP/drivers612/vibrator
FP_DIR=$TOP/drivers612/fingerprint
WIFIBT_DIR=$TOP/drivers612/wifibt
CONN_DIR=$TOP/drivers612/conn
NFC_DIR=$TOP/drivers612/nfc
ONEUI_DIR=$TOP/drivers612/samsung-oneui
CAMERA_DIR=$TOP/drivers612/camera

# Resolve dt-bindings include roots (prefer cached SDK/dist headers so cached builds need no kernel tree)
DT_INC_FLAGS=()
for inc in \
	"$BSP/out/sdk-a73/soc-include" \
	"$BSP/out/sdk-a73/kernel-include" \
	"$BSP/soc-repo/include" \
	"$BSP/kernel/include"; do
	[ -d "$inc/dt-bindings" ] && DT_INC_FLAGS+=("-I$inc")
done
[ "${#DT_INC_FLAGS[@]}" -gt 0 ] || die "no dt-bindings include directory found"

compile_dtbo() { # <name> <incdir> <body_dtsi> [extra header lines...]
	local nm=$1 incdir=$2 body=$3; shift 3
	{
		echo '/dts-v1/; /plugin/;'
		for h in "$@"; do echo "#include <dt-bindings/$h>"; done
		echo "#include \"$body\""
	} > "$ST/$nm.wrap.dts"
	cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp -P \
		"${DT_INC_FLAGS[@]}" -I"$incdir" "$ST/$nm.wrap.dts" > "$ST/$nm.pp.dts"
	dtc -q -@ -I dts -O dtb -o "$ST/$nm.dtbo" "$ST/$nm.pp.dts"
}

dtc -q -@ -I dts -O dtb -o "$ST/a73xq-bringup.dtbo" "$BSP/dts/a73xq-bringup-overlay.dts"
compile_dtbo a73xq-gpu "$GPU_DIR" "$GPU_DIR/a52sxq-gpu.dtsi" \
	clock/qcom,gcc-sc7280.h clock/qcom,gpucc-sc7280.h interconnect/qcom,yupik.h \
	interrupt-controller/arm-gic.h regulator/qcom,rpmh-regulator-levels.h
compile_dtbo a73xq-video "$VIDEO_DIR" "$VIDEO_DIR/a52sxq-video.dtsi"
compile_dtbo a73xq-fastrpc "$FASTRPC_DIR" "$FASTRPC_DIR/a52sxq-fastrpc.dtsi"
compile_dtbo a73xq-display-sde "$DISP_DIR" "$DISP_DIR/a73xq-display-sde.dtsi"
compile_dtbo a73xq-display-panels "$DISP_DIR" "$DISP_DIR/a73xq-display-panels.dtsi"
compile_dtbo a73xq-display-panel-clks "$DISP_DIR" "$DISP_DIR/a73xq-display-panel-clks.dtsi"
compile_dtbo a73xq-touch "$TOUCH_DIR" "$TOUCH_DIR/a73xq-touch.dtsi"
compile_dtbo a73xq-power "$POWER_DIR" "$POWER_DIR/a73xq-power.dtsi"
compile_dtbo a73xq-vibrator "$VIB_DIR" "$VIB_DIR/a52sxq-vibrator.dtsi"
compile_dtbo a73xq-fingerprint "$FP_DIR" "$FP_DIR/a73xq-fingerprint.dtsi"
compile_dtbo a73xq-ipa "$CONN_DIR/data" "$CONN_DIR/data/a52sxq-ipa.dtsi"
compile_dtbo a73xq-nfc "$NFC_DIR" "$NFC_DIR/a73xq-nfc.dtsi"
compile_dtbo a73xq-argos "$ONEUI_DIR/argos" "$ONEUI_DIR/argos/argos.dtsi"
compile_dtbo a73xq-camera "$CAMERA_DIR" "$CAMERA_DIR/a73xq-camera.dtsi"
{
	echo '/dts-v1/; /plugin/;'
	echo "#include \"$WIFIBT_DIR/a73xq-wifibt.dtsi\""
} > "$ST/a73xq-wifibt.wrap.dts"
cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp -P \
	"${DT_INC_FLAGS[@]}" -I"$WIFIBT_DIR" -I"$CONN_DIR" "$ST/a73xq-wifibt.wrap.dts" > "$ST/a73xq-wifibt.pp.dts"
dtc -q -@ -I dts -O dtb -o "$ST/a73xq-wifibt.dtbo" "$ST/a73xq-wifibt.pp.dts"

{
	echo '/dts-v1/; /plugin/;'
	echo "#include \"$AUDIO_DIR/dts/yupik-audio.dtsi\""
	echo "#include \"$AUDIO_DIR/a73xq-audio.dtsi\""
} > "$ST/a73xq-audio.wrap.dts"
cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp -P \
	-I"$AUDIO_DIR/dtcheck/inc" -I"$AUDIO_DIR" "${DT_INC_FLAGS[@]}" "$ST/a73xq-audio.wrap.dts" > "$ST/a73xq-audio.pp.dts"
dtc -q -@ -I dts -O dtb -o "$ST/a73xq-audio.dtbo" "$ST/a73xq-audio.pp.dts"

# Apply in 3 passes so each pass resolves against /__symbols__ produced by the previous pass
# (a73xq-power.dtbo runs in Pass 2 so &a73_pmk8350 / &a73_pm7325_gpios from Pass 1 resolve;
#  a73xq-audio.dtbo runs in Pass 2 so &qupv3_se1_i2c overrides Pass 1's status = "disabled")
fdtoverlay -i "$DIST/dtb/yupik.dtb" -o "$ST/stage1.dtb" \
	"$ST/a73xq-bringup.dtbo" "$ST/a73xq-gpu.dtbo" "$ST/a73xq-video.dtbo" "$ST/a73xq-display-sde.dtbo" \
	"$ST/a73xq-touch.dtbo" "$ST/a73xq-vibrator.dtbo" "$ST/a73xq-wifibt.dtbo" \
	"$ST/a73xq-ipa.dtbo" "$ST/a73xq-nfc.dtbo" "$ST/a73xq-argos.dtbo"
fdtoverlay -i "$ST/stage1.dtb" -o "$ST/stage2.dtb" \
	"$ST/a73xq-display-panels.dtbo" "$ST/a73xq-power.dtbo" "$ST/a73xq-audio.dtbo" \
	"$ST/a73xq-fastrpc.dtbo" "$ST/a73xq-fingerprint.dtbo" "$ST/a73xq-camera.dtbo"
fdtoverlay -i "$ST/stage2.dtb" -o "$K/vendor_boot.dtb" "$ST/a73xq-display-panel-clks.dtbo"

# Modem / IPA DT enablement (mirrors proven drivers612/modem/dt/mkmodemtree.sh):
#  1) Enable &modem_pas (MPSS remoteproc)
#  2) Disable memshare client_4 (id 3, CP RAM-log) so 6.12 memshare never triggers order-52 WARN
#  3) Fix IPA SMMU IOVA partition #address-cells/#size-cells=2 and 2-entry iommu-addresses
MSS_NODE=$(fdtget "$K/vendor_boot.dtb" /__symbols__ modem_pas)
fdtput -t s "$K/vendor_boot.dtb" "$MSS_NODE" status okay
if fdtget "$K/vendor_boot.dtb" /soc/qcom,memshare/qcom,client_4 qcom,client-id >/dev/null 2>&1; then
	fdtput -t s "$K/vendor_boot.dtb" /soc/qcom,memshare/qcom,client_4 status disabled
fi
"$TOP/drivers612/modem/dt/ipa-iova-fix.sh" "$K/vendor_boot.dtb"

# Disable Qualcomm dummy pmic_glink battery_charger so Samsung sec-battery owns power_supply/battery
fdtput -t s "$K/vendor_boot.dtb" /soc/qcom,pmic_glink/qcom,battery_charger status disabled

# Bolero SoundWire masters are hardware v1.6 on yupik/SM7325 (not v1.7 default)
BOLERO_NODE=/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc
for swr_m in rx-macro@3200000/rx_swr_master tx-macro@3220000/tx_swr_master wsa-macro@3240000/wsa_swr_master; do
	fdtput -t x "$K/vendor_boot.dtb" "$BOLERO_NODE/$swr_m" qcom,swr-master-version 0x01060000
done

# BT UART SE7 RX default pin state: 6.12 base has bias-pull-up, phone 5.4 has bias-pull-down
BT_RX_PIN=/soc/pinctrl@f000000/qupv3_se7_4uart_pins/qupv3_se7_default_rx/config
fdtput -d "$K/vendor_boot.dtb" "$BT_RX_PIN" bias-pull-up 2>/dev/null || true
fdtput "$K/vendor_boot.dtb" "$BT_RX_PIN" bias-pull-down

# Bus-DCVS / L3 EPSS / SCMI AP-mode / SE8 GPIO 32-33 / thermal trip order / SD-CD bias / cooling-max fixups
A52_L3_FLOOR=1 "$TOP/drivers612/busdcvs/dt-fix.sh" "$K/vendor_boot.dtb"

# In-kernel ADSP + CDSP + WALT/LPM/bus_dcvs tunables helper (a52sxq_dsp_boot.ko)
fdtput -c "$K/vendor_boot.dtb" /soc/a52sxq-dsp-boot
fdtput -t s "$K/vendor_boot.dtb" /soc/a52sxq-dsp-boot compatible "a52sxq,dsp-boot"
fdtput -t x "$K/vendor_boot.dtb" /soc/a52sxq-dsp-boot qcom,adsp-rproc "$(fdtget -t x "$K/vendor_boot.dtb" /soc/remoteproc-adsp@3700000 phandle)"
fdtput -t x "$K/vendor_boot.dtb" /soc/a52sxq-dsp-boot qcom,cdsp-rproc "$(fdtget -t x "$K/vendor_boot.dtb" /soc/remoteproc-cdsp@a300000 phandle)"

# Keep base yupik IDs on vendor_boot.dtb so ABL matches base (<0 0>) then applies dtbo (<0x22 2>).
fdtput -t x "$K/vendor_boot.dtb" / qcom,msm-id 0x1db 0x10000 0x203 0x10000
fdtput -t x "$K/vendor_boot.dtb" / qcom,board-id 0x0 0x0
fdtput -t s "$K/vendor_boot.dtb" / model "Samsung A73XQ PROJECT (Aurora Kernel $NAME - Linux 6.12)"

# Replace Qualcomm's yupik default bootargs with the tested 6.12 set (ABL appends to /chosen/bootargs).
# sysctl.net.core.default_qdisc=fq runs in do_sysctl_args() before SELinux loads (avoiding CAP_NET_ADMIN EPERM in kworker).
DTB_BOOTARGS="android_arch_task_struct_size=512 rcupdate.rcu_expedited=1 rcu_nocbs=0-7 kpti=0 arm64.nosme sysctl.kernel.sched_pelt_multiplier=4 sysctl.net.core.default_qdisc=fq no-steal-acc irqaffinity=0-1 kasan=off cgroup_disable=pressure restrict_cma_redirect=false fw_devlink.sync_state=timeout deferred_probe_timeout=30"
fdtput -c "$K/vendor_boot.dtb" /chosen 2>/dev/null || true
fdtput -t s "$K/vendor_boot.dtb" /chosen bootargs "$DTB_BOOTARGS"

# Offline DTB sanity checks (ramoops 1 MiB, A73 removed_mem 0x7d00000, A73 QSEECOM 28M/32M, DMA heaps, Display 4 panels, GPU, ABL targets)
strings "$K/vendor_boot.dtb" | grep -qx '__symbols__' || die "vendor_boot.dtb lacks /__symbols__"
fdtget -l "$K/vendor_boot.dtb" /reserved-memory | grep -qix 'ramoops@f0b00000' || die "missing ramoops@F0B00000"
RAMOOPS_REG=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/ramoops@F0B00000 reg)
[ "$RAMOOPS_REG" = "0 f0b00000 0 100000" ] || die "unexpected ramoops reg: $RAMOOPS_REG (expected 0 f0b00000 0 100000)"
REMOVED_REG=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/removed_region@c0000000 reg)
[ "$REMOVED_REG" = "0 c0000000 0 7d00000" ] || die "unexpected removed_region reg: $REMOVED_REG (expected 0 c0000000 0 7d00000)"
QSEECOM_SZ=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/qseecom_region size)
[ "$QSEECOM_SZ" = "0 1c00000" ] || die "unexpected qseecom_region size: $QSEECOM_SZ (expected 0 1c00000 = 28 MiB)"
QSEECOM_TA_SZ=$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/qseecom_ta_region size)
[ "$QSEECOM_TA_SZ" = "0 2000000" ] || die "unexpected qseecom_ta_region size: $QSEECOM_TA_SZ (expected 0 2000000 = 32 MiB A73)"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,dma-heaps/qcom,display status)" = "disabled" ] || die "qcom,display DMA heap must be disabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,dma-heaps/qcom,secure_cdsp status)" = "disabled" ] || die "qcom,secure_cdsp DMA heap must be disabled"
fdtget "$K/vendor_boot.dtb" /soc/qcom,dma-heaps/qcom,qseecom qcom,dma-heap-name >/dev/null || die "missing /soc/qcom,dma-heaps/qcom,qseecom"
fdtget "$K/vendor_boot.dtb" /soc/qcom,dma-heaps/qcom,qseecom_ta qcom,dma-heap-name >/dev/null || die "missing /soc/qcom,dma-heaps/qcom,qseecom_ta"
fdtget "$K/vendor_boot.dtb" /soc/qcom,mdss_mdp@ae00000 compatible >/dev/null || die "missing mdss_mdp"
fdtget "$K/vendor_boot.dtb" /soc/qcom,dsi-display-primary compatible >/dev/null || die "missing sde_dsi"
for pnl in ss_dsi_panel_SW83109_WM6676Z21_FHD ss_dsi_panel_SW83109_BF067XMM_A73_FHD ss_dsi_panel_S6E3HAB_AMB667AN01_A73_FHD A73_S6E3FC3_AMB667BV01 ss_dsi_panel_PBA_BOOTING_FHD; do
	[ "$(fdtget "$K/vendor_boot.dtb" "/soc/qcom,mdss_mdp@ae00000/$pnl" qcom,dsi-select-clocks)" = "pll_byte_clk0 pll_dsi_clk0" ] || die "panel $pnl missing 6.12 pll clocks"
done
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,kgsl-3d0@3d00000 status)" = "ok" ] || die "GPU node not enabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,vidc@aa00000 vidc,firmware-name)" = "vpu20_1v" ] || die "missing Venus video codec /soc/qcom,vidc@aa00000"
[ "$(fdtget -t x "$K/vendor_boot.dtb" /reserved-memory/cvp@8b200000 reg)" = "0 8b200000 0 500000" ] || die "unexpected Venus pil_video_mem cvp@8b200000 reg"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,msm_fastrpc compatible)" = "qcom,msm-fastrpc-compute" ] || die "missing /soc/qcom,msm_fastrpc"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_1_geni_se@ac0000/i2c@a94000/touchscreen@4b compatible)" = "synaptics,synaptics_ts" ] || die "missing Synaptics S3908 touchscreen@4b node"
[ "$(fdtget "$K/vendor_boot.dtb" /samsung_mobile_device/fixed_regulator@0 compatible)" = "regulator-fixed" ] || die "missing touch AVDD fixed_regulator@0"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/ss_touch compatible)" = "samsung,ss_touch" ] || die "missing /soc/ss_touch"
[ "$(fdtget "$K/vendor_boot.dtb" /dc_vibrator compatible)" = "samsung,dc_vibrator" ] || die "missing /dc_vibrator"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/gw9558 compatible)" = "goodix,gw9558x" ] || die "missing Goodix GW9558X /soc/gw9558"
fdtget "$K/vendor_boot.dtb" /soc/pinctrl@f000000/gw9558x_rst/mux pins >/dev/null || die "missing gw9558x_rst pinctrl"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_1_geni_se@ac0000/spi@a98000 status)" = "disabled" ] || die "qupv3_se14_spi (TZ fingerprint SPI) MUST stay disabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/sdhci@8804000 status)" = "ok" ] || die "microSD sdhc_2 node not enabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,wcn6750 compatible)" = "qcom,wcn6750" ] || die "missing /soc/qcom,wcn6750 icnss2 node"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/remoteproc-wpss@8a00000 firmware-name)" = "wpss.mdt" ] || die "wpss_pas firmware-name must be wpss.mdt"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/bt_wcn6750 compatible)" = "qcom,wcn6750-bt" ] || die "missing /soc/bt_wcn6750"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/bt_wcn6750 status)" = "ok" ] || die "/soc/bt_wcn6750 not enabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/slim@3ac0000 status)" = "ok" ] || die "/soc/slim@3ac0000 not enabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/a52sxq-dsp-boot compatible)" = "a52sxq,dsp-boot" ] || die "missing /soc/a52sxq-dsp-boot"
[ "$(fdtget "$K/vendor_boot.dtb" /samsung_mobile_device/battery compatible)" = "samsung,sec-battery" ] || die "missing /samsung_mobile_device/battery"
[ "$(fdtget "$K/vendor_boot.dtb" /samsung_mobile_device/sec-direct-charger compatible)" = "samsung,sec-direct-charger" ] || die "missing /samsung_mobile_device/sec-direct-charger"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@98c000/s2mu106@3d compatible)" = "samsung,s2mu106mfd" ] || die "missing S2MU106 MFD @ 0x3d"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@98c000/sm5451@63 compatible)" = "siliconmitus,sm5451" ] || die "missing SM5451 direct charger @ 0x63"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_1_geni_se@ac0000/i2c@a80000/s2mu106-fuelgauge@3b compatible)" = "samsung,s2mu106-fuelgauge" ] || die "missing S2MU106 fuelgauge @ 0x3b"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_1_geni_se@ac0000/i2c@a80000/usbpd-s2mu106@3c compatible)" = "s2mu106-usbpd" ] || die "missing S2MU106 USB-PD @ 0x3c"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,spmi@c440000/qcom,pmk8350@0/vadc@3100 compatible)" = "qcom,spmi-adc7" ] || die "missing PMK8350 VADC"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/a52sxq-usb-extcon compatible)" = "samsung,a52sxq-usb-extcon" ] || die "missing /soc/a52sxq-usb-extcon"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,pmic_glink/qcom,battery_charger status)" = "disabled" ] || die "pmic_glink battery_charger must be disabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@984000 status)" = "ok" ] || die "SE1 I2C (CS35L41 amps) not enabled"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@984000/cs35l41@40 compatible)" = "cirrus,cs35l41" ] || die "missing CS35L41 right amp @ 0x40"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@984000/cs35l41@41 compatible)" = "cirrus,cs35l41" ] || die "missing CS35L41 left amp @ 0x41"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/cirrus_amps compatible)" = "cirrus-amp" ] || die "missing /soc/cirrus_amps"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/sec-audio-sysfs compatible)" = "samsung,audio-sysfs" ] || die "missing /soc/sec-audio-sysfs"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/samsung,q6audio-adaptation compatible)" = "samsung,q6audio-adaptation" ] || die "missing /soc/samsung,q6audio-adaptation"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/sound qcom,model)" = "lahaina-yupikidp-snd-card" ] || die "unexpected audio card model"
[ "$(fdtget -t u "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/sound qcom,wcd-disabled)" = "1" ] || die "sound card qcom,wcd-disabled must be 1 on A73"
[ "$(fdtget -t x "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/sound qcom,codec-conf)" = "12" ] || die "sound card qcom,codec-conf must be 0x12 (CS35L41_STEREO)"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc/wcd938x-codec status)" = "disabled" ] || die "wcd938x-codec must be disabled on A73"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/tx_swr_clk_data_pinctrl status)" = "disabled" ] || die "tx_swr_gpios must be disabled on A73 (conflicts with QUAT TDM LPI GPIO 0..2!)"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,msm-audio-apr/qcom,q6core-audio/rx_swr_clk_data_pinctrl status)" = "disabled" ] || die "rx_swr_gpios must be disabled on A73 (conflicts with QUAT TDM LPI GPIO 3!)"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/msm_cdc_pinctrl@83 status)" = "disabled" ] || die "wcd93xx_rst_gpio (TLMM 83) MUST be disabled on A73 (conflicts with S2MU106 IFPMIC IRQ!)"
[ "$(fdtget -t x "$K/vendor_boot.dtb" /soc/qcom,dcvs/l3/sp qcom,shared-offset)" = "90" ] || die "L3 shared-offset not fixed to 0x90"
! fdtget -l "$K/vendor_boot.dtb" /soc/qcom,scmi | grep -q '^protocol@8[01]$' || die "SCMI protocol@80/81 still present"
fdtget "$K/vendor_boot.dtb" /soc/qcom,wdt@17c10000 compatible >/dev/null || die "missing /soc/qcom,wdt@17c10000"
fdtget "$K/vendor_boot.dtb" /soc/timer compatible >/dev/null || die "missing /soc/timer"
fdtget "$K/vendor_boot.dtb" /firmware/android compatible >/dev/null || die "missing /firmware/android"
[ "$(fdtget "$K/vendor_boot.dtb" "$MSS_NODE" status)" = "okay" ] || die "modem_pas must be okay"
[ "$(fdtget "$K/vendor_boot.dtb" "$MSS_NODE" firmware-name)" = "modem.mdt" ] || die "modem_pas firmware-name must be modem.mdt"
[ "$(fdtget -t x "$K/vendor_boot.dtb" "$(fdtget "$K/vendor_boot.dtb" /__symbols__ pil_mpss_mem)" reg)" = "0 8b800000 0 f600000" ] || die "unexpected pil_mpss_mem reg"
[ "$(fdtget -t x "$K/vendor_boot.dtb" "$(fdtget "$K/vendor_boot.dtb" /__symbols__ pil_ipa_gsi_mem)" reg)" = "0 8b710000 0 a000" ] || die "unexpected pil_ipa_gsi_mem reg"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,ipa@1e00000 compatible)" = "qcom,ipa" ] || die "missing /soc/qcom,ipa@1e00000"
if fdtget "$K/vendor_boot.dtb" /soc/qcom,memshare/qcom,client_4 qcom,client-id >/dev/null 2>&1; then
	[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,memshare/qcom,client_4 status)" = "disabled" ] || die "memshare client_4 must be disabled"
fi
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_1_geni_se@ac0000/i2c@a84000/pn547@2b compatible)" = "pn547" ] || die "missing NFC pn547@2b"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/fixed_regulator@2 compatible)" = "regulator-fixed" ] || die "missing NFC fixed_regulator@2"
[ "$(fdtget -l "$K/vendor_boot.dtb" /soc/argos | grep -c '^boot_device@')" = 7 ] || die "/soc/argos missing 7 boot_device@ children"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/i2c@30/s2mpb03_pmic@56 compatible)" = "samsung,s2mpb03pmic" ] || die "missing S2MPB03 camera PMIC on sw_i2c0"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@98c000/flash_led compatible)" = "qcom,s2mu106-fled" ] || die "missing S2MU106 camera flash_led"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,qupv3_0_geni_se@9c0000/i2c@990000/qcom,ois@62 compatible)" = "qcom,ois" ] || die "missing OIS MCU on SE4 I2C"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,cam-req-mgr compatible)" = "qcom,cam-req-mgr" ] || die "missing /soc/qcom,cam-req-mgr"
[ "$(fdtget "$K/vendor_boot.dtb" /soc/qcom,cci0/qcom,cam-sensor0 compatible)" = "qcom,cam-sensor" ] || die "missing rear 108MP cam-sensor0"
DTB_SZ=$(stat -c %s "$K/vendor_boot.dtb")
[ "$DTB_SZ" -lt $((0x201000)) ] || die "vendor_boot.dtb too large ($DTB_SZ >= 0x201000)"
echo "  vendor_boot.dtb: $DTB_SZ bytes, full A73 Phase 8 DTB verified (modem/IPA + NFC PN547 + Argos + Camera S2MPB03/S2MU106-FLED/OIS/6-sensors + all Phase 1-7.5)"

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
console=null androidboot.hardware=qcom androidboot.memcg=1 androidboot.usbcontroller=a600000.dwc3 loop.max_part=7 firmware_class.path=/vendor/firmware_mnt/image,/vendor/firmware,/vendor/firmware/cirrus,/vendor/firmware-modem/image iptable_raw.raw_before_defrag=1 ip6table_raw.raw_before_defrag=1 printk.devkmsg=on log_buf_len=1M clk_ignore_unused pd_ignore_unused regulator_ignore_unused androidboot.a52sxq.k612vb=1 androidboot.a73xq.k612phase=8 androidboot.aurora.version=1.2 androidboot.first_stage_console=2
EOF

# ---------------------------------------------------------------- 5. First-stage modules ramdisk fragment
echo "== assembling first-stage modules fragment (vendor-ramdisk-a73.cpio.lz4)"
RD=$ST/rd
LM=$RD/lib/modules
mkdir -p "$LM"

# Include a52boot fragment marker so a52boot recognizes and replaces previous installs cleanly.
printf 'a73xq-k612-%s\n' "$NAME" > "$RD/a52sxq-k612.fragment"

# AOSP debug-ramdisk hook (matching build-realboot.sh): on an unlocked bootloader, second-stage init
# loads /adb_debug.prop after build.prop so ro.bpf.kver_override always matches the 6.12 kernel.
: > "$RD/force_debuggable"
printf '# a73xq 6.12 bringup: loaded by init after all build.prop files (unlocked bootloader only)\nro.bpf.kver_override=%s\n' "$KVER" > "$RD/adb_debug.prop"

python3 -I - "$DIST" "$KREL" "$LM" "$SECURE_OUT" "$TOP/drivers612/secure" "$PHASE2_OUT" "$PHASE3_OUT" "$PHASE4_OUT" "$PHASE5_OUT" "$PHASE6_OUT" "$PHASE7_OUT" "$VIDEO_OUT" "$FP_OUT" "$MODEM_OUT" "$NFC_OUT" "$SENSORS_OUT" "$ONEUI_OUT" "$CAMERA_OUT" "$I2C_GPIO_OUT" "$TOP" <<'PY'
import os, shutil, subprocess, sys

dist, krel, lm, secure_out, secure_root, phase2_out, phase3_out, phase4_out, phase5_out, phase6_out, phase7_out, video_out, fp_out, modem_out, nfc_out, sensors_out, oneui_out, camera_out, i2c_gpio_out, top = sys.argv[1:21]
d612 = os.path.join(top, "drivers612")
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

# Blocklisted / dangerous modules never loaded (see bsp612/README.md & drivers612/secure/README.md)
BLOCK = {
    "qcom-dload-mode.ko",
    "gh_virt_wdt.ko",
    "qcom_wdt_core.ko",
    "tz_log_dlkm.ko",
    "qrng_dlkm.ko",
    "qcrypto-msm_dlkm.ko",
    "smmu_proxy_dlkm.ko",
    "phy-msm-ssusb-qmp.ko",
    "qcom_edac.ko",
}

seeds = []
with open(os.path.join(dist, "first-stage.a52sxq.list")) as f:
    for line in f:
        s = os.path.basename(line.strip())
        if s.endswith(".ko") and s not in BLOCK:
            seeds.append(s)

# Qualcomm order: qcom-cpufreq-hw MUST load right before sched-walt (bsp612/mkramdisk-612.sh:63)
if "qcom-cpufreq-hw.ko" not in seeds and "qcom-cpufreq-hw.ko" in relpath:
    if "sched-walt.ko" in seeds:
        seeds.insert(seeds.index("sched-walt.ko"), "qcom-cpufreq-hw.ko")
    else:
        seeds.append("qcom-cpufreq-hw.ko")

# Proven A52s realboot tail of base first-stage (drivers612/suspend/audit-s68.tsv:90-91 + zram):
#   eud.ko + phy-generic.ko (usb-nop-xceiv, fixes a600000.ssusb -517), reboot-reason, zram
for extra in ("eud.ko", "phy-generic.ko", "qcom-reboot-reason.ko", "zsmalloc.ko", "zram.ko"):
    if extra not in relpath:
        sys.exit(f"ERROR: required dist module missing: {extra}")
    if extra not in seeds and extra not in BLOCK:
        seeds.append(extra)

order = []
seen = set()
srcpath = {}

def visit_dist(m):
    if m in seen or m in BLOCK:
        return
    if m not in relpath:
        sys.exit(f"ERROR: dist module not found in modules.dep: {m}")
    seen.add(m)
    for d in dep.get(m, []):
        visit_dist(d)
    order.append(m)
    srcpath[m] = os.path.join(modroot, relpath[m])

for s in seeds:
    visit_dist(s)

# Helper to resolve out-of-tree modules (CI cache dirs out-a73, or direct build dirs)
def find_oot_ko(fname):
    candidates = [
        os.path.join(secure_out, fname),
        os.path.join(phase2_out, fname),
        os.path.join(phase3_out, fname),
        os.path.join(phase4_out, fname),
        os.path.join(phase5_out, fname),
        os.path.join(phase6_out, fname),
        os.path.join(phase7_out, fname),
        os.path.join(video_out, fname),
        os.path.join(fp_out, fname),
        os.path.join(modem_out, fname),
        os.path.join(nfc_out, fname),
        os.path.join(sensors_out, fname),
        os.path.join(oneui_out, fname),
        os.path.join(camera_out, fname),
        os.path.join(i2c_gpio_out, fname),
        os.path.join(secure_root, "securemsm", "out", fname),
        os.path.join(secure_root, "ioncompat", fname),
        os.path.join(d612, "display", "lcd_class", fname),
        os.path.join(d612, "display", "sec_panel_notifier_v2", fname),
        os.path.join(d612, "display", "techpack", "mm-drivers", "msm_ext_display", fname),
        os.path.join(d612, "display", "techpack", "display-drivers", "msm", fname),
        os.path.join(d612, "qfprom-sys", fname),
        os.path.join(d612, "gpu-video", "gpu", "src", fname),
        os.path.join(top, "samsung612", "modules", "sec_core", fname),
        os.path.join(d612, "touch", "src", fname),
        os.path.join(d612, "vibrator", "src-a73", fname),
    ]
    for p in candidates:
        if os.path.isfile(p) and os.path.getsize(p) > 0:
            return p
    sys.exit(f"ERROR: missing out-of-tree module {fname} (searched: {', '.join(candidates)})")

def modinfo_field(path, field):
    r = subprocess.run(["modinfo", "-F", field, path], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=True)
    return [line.strip() for line in r.stdout.splitlines() if line.strip()]

# Map normalized module name (underscores) -> filename for dependency resolution
name_to_file = {}
def register_name(fname, path):
    names = modinfo_field(path, "name")
    mname = (names[0] if names else os.path.splitext(fname)[0]).replace("-", "_")
    name_to_file[mname] = fname
    name_to_file[os.path.splitext(fname)[0].replace("-", "_")] = fname

for m in order:
    register_name(m, srcpath[m])

# Exact proven A52s realboot stages in order (drivers612/suspend/audit-s68.tsv:93-122 + build-realboot.sh:665):
EXTRA_STAGES = [
    # --- secure stage ---
    ("dist", "si_core_module.ko"),
    ("oot",  "ioncompat.ko"),
    ("oot",  "qseecom_dlkm.ko"),
    ("oot",  "smcinvoke_dlkm.ko"),
    ("dist", "sps_drv.ko"),
    ("oot",  "qce50_dlkm.ko"),
    ("oot",  "qcedev-mod_dlkm.ko"),
    # --- display stage ---
    ("dist", "dispcc-sc7280.ko"),
    ("dist", "refgen.ko"),
    ("dist", "qmi_helpers.ko"),
    ("dist", "qcom_pdr_msg.ko"),
    ("dist", "qcom_smd.ko"),
    ("dist", "qcom_glink.ko"),
    ("dist", "qcom_glink_smem.ko"),
    ("dist", "rproc_qcom_common.ko"),
    ("dist", "pdr_interface.ko"),
    ("dist", "qti_pmic_glink.ko"),
    ("dist", "altmode-glink.ko"),
    ("dist", "fsa4480_i2c.ko"),
    ("dist", "drm_display_helper.ko"),
    ("dist", "panel_event_notifier.ko"),
    ("dist", "qcom_va_minidump.ko"),
    ("oot",  "lcd.ko"),
    ("oot",  "sec_panel_notifier_v2.ko"),
    ("oot",  "msm_ext_display.ko"),
    ("oot",  "msm_drm.ko"),
    ("oot",  "qfprom-sys.ko"),
    # --- kgsl (GPU) stage (governors MUST precede msm_kgsl.ko) ---
    ("dist", "gpucc-sc7280.ko"),
    ("dist", "qcom-dcvs.ko"),
    ("dist", "msm_sysstats.ko"),
    ("dist", "msm_performance.ko"),
    ("dist", "governor_msm_adreno_tz.ko"),
    ("dist", "governor_gpubw_mon.ko"),
    ("oot",  "msm_kgsl.ko"),
    # --- video codec stage (Venus/iris2 V4L2 msm-vidc + videocc) ---
    ("dist", "videocc-sc7280.ko"),
    ("oot",  "msm-vidc.ko"),
    # --- bus DCVS + Power HAL bwcompat + hardware thermal + LPM idle + sleep stats ---
    ("dist", "qcom_llcc_pmu.ko"),
    ("dist", "qcom_scmi_client.ko"),
    ("dist", "qcom-pmu-lib.ko"),
    ("dist", "bwmon.ko"),
    ("dist", "memlat.ko"),
    ("oot",  "a52sxq_bwcompat.ko"),
    ("dist", "thermal_pause.ko"),
    ("dist", "cpu_hotplug.ko"),
    ("dist", "qti_cpufreq_cdev.ko"),
    ("dist", "cpu_voltage_cooling.ko"),
    ("dist", "qti_devfreq_cdev.ko"),
    ("dist", "qcom-spmi-temp-alarm.ko"),
    ("dist", "bcl_pmic5.ko"),
    ("dist", "qti_qmi_cdev.ko"),
    ("dist", "qcom_lpm.ko"),
    ("dist", "qcom_stats.ko"),
    # --- i2c stage ---
    ("dist", "msm_gpi.ko"),
    ("dist", "i2c-msm-geni.ko"),
    *( [("oot", "i2c-algo-bit.ko")] if os.path.isfile(os.path.join(i2c_gpio_out, "i2c-algo-bit.ko")) else [] ),
    ("oot",  "i2c-gpio.ko"),
    # --- nfc stage (NXP PN547 / SN100U on SE9 I2C @ 0x2b) ---
    ("oot",  "nfc_sec.ko"),
    # --- touch stage (Synaptics S3908 + Samsung sec_input + sec_core) ---
    ("oot",  "sec_core.ko"),
    ("oot",  "sec_tsp_log.ko"),
    ("oot",  "sec_input_notifier.ko"),
    ("oot",  "sec_cmd.ko"),
    ("oot",  "sec_secure_touch.ko"),
    ("oot",  "sec_common_fn.ko"),
    ("oot",  "sec_tclm_v2.ko"),
    ("oot",  "sec_tsp_dumpkey.ko"),
    ("oot",  "synaptics_ts.ko"),
    # --- powerpd stage (A73 S2MU106 IFPMIC + SM5451 25W PPS + sec-battery + USB-PD + VADC + thermistors) ---
    ("dist", "qcom-vadc-common.ko"),
    ("dist", "qcom-spmi-adc5.ko"),
    ("dist", "hwmon.ko"),
    ("oot",  "a52sxq_usb_glue.ko"),
    ("oot",  "if_cb_manager.ko"),
    ("oot",  "switch_class.ko"),
    ("oot",  "usb_notify_layer.ko"),
    ("oot",  "vbus_notifier.ko"),
    ("oot",  "sb-core.ko"),
    ("oot",  "sec_pd.ko"),
    ("oot",  "common_muic.ko"),
    ("oot",  "pdic_notifier_module.ko"),
    ("oot",  "usb_typec_manager.ko"),
    ("oot",  "muic_manager.ko"),
    ("oot",  "s2m_pdic_notifier_module.ko"),
    ("oot",  "mfd_s2mu106.ko"),
    ("oot",  "s2mu106_pmeter.ko"),
    ("oot",  "muic_s2mu106.ko"),
    ("oot",  "sec-battery.ko"),
    ("oot",  "s2mu106_fuelgauge.ko"),
    ("oot",  "leds-s2mu106.ko"),
    ("oot",  "s2mu106_charger.ko"),
    ("oot",  "s2mpb03.ko"),
    ("oot",  "sm5451-charger.ko"),
    ("oot",  "sec-direct-charger.ko"),
    ("oot",  "usb_notifier.ko"),
    ("oot",  "s2mu106-usbpd.ko"),
    ("oot",  "sec_thermistor.ko"),
    # --- sensors factory stage (ICM4X6XX accel/gyro + AK09918 mag + STK3A9X light/prox) ---
    ("oot",  "adsp_factory_dlkm.ko"),
    # --- Samsung One UI 9 extras (argos, cpufreq_limit, input_booster, freecess, sdp, ufs/sd/mm/lpm/vrr/sdfat/hid) ---
    ("oot",  "cpufreq_limit.ko"),
    ("oot",  "sec_argos.ko"),
    ("oot",  "input_booster.ko"),
    ("oot",  "freecess.ko"),
    ("oot",  "blk_sec_stats.ko"),
    ("oot",  "ufs_sec_sysfs.ko"),
    ("oot",  "a52sxq_sd_ioerror.ko"),
    ("oot",  "a52sxq_mm_boost.ko"),
    ("oot",  "a52sxq_lpm_nodes.ko"),
    ("oot",  "a52sxq_vrr_state.ko"),
    ("oot",  "sdp_dek.ko"),
    ("oot",  "sdfat.ko"),
    ("oot",  "hid-samsung.ko"),
    ("oot",  "ntfs3.ko"),
    # --- camera stage (camcc + Spectra ISP/CSIPHY/CCI/ICP/OIS/6 A73 sensors) ---
    ("dist", "camcc-sc7280.ko"),
    ("oot",  "camera.ko"),
    # --- vibrator stage (COINDC motor, TLMM 62) ---
    ("oot",  "sec_vibrator.ko"),
    ("oot",  "dc_vibrator.ko"),
    # --- fingerprint stage (Goodix GW9558X optical under-display, TZ SPI SE14) ---
    ("oot",  "fingerprint_sysfs.ko"),
    ("oot",  "fingerprint.ko"),
    # --- sdcard (SDHC2 microSD) stage ---
    ("dist", "cqhci.ko"),
    ("dist", "sdhci-msm.ko"),
    # --- dsp / remoteproc stage (WPSS + PDR + subsys_compat) ---
    ("dist", "smp2p.ko"),
    ("dist", "qcom_pil_info.ko"),
    ("dist", "qcom_sysmon.ko"),
    ("dist", "qcom_q6v5.ko"),
    ("dist", "qcom_ramdump.ko"),
    ("dist", "qcom_q6v5_pas.ko"),
    ("dist", "qrtr-smd.ko"),
    ("dist", "qcom_glink_spss.ko"),
    ("dist", "glink_probe.ko"),
    ("oot",  "subsys_compat.ko"),
    ("dist", "qcom_pd_mapper.ko"),
    ("oot",  "frpc-adsprpc.ko"),
    ("oot",  "a52sxq_dsp_boot.ko"),
    # --- wlanb + BT stage (WCN6750 icnss2 + btpower + SE7 UART) ---
    ("dist", "rfkill.ko"),
    ("dist", "cfg80211.ko"),
    ("oot",  "cnss_nl.ko"),
    ("oot",  "cnss_prealloc.ko"),
    ("oot",  "cnss_utils.ko"),
    ("oot",  "wlan_firmware_service.ko"),
    ("oot",  "icnss2.ko"),
    ("dist", "msm_geni_serial.ko"),
    ("oot",  "btpower.ko"),
    # --- USB-C audio ADSP offload (AFE port 0x7000, fixes silent USB-C DACs/headsets) ---
    ("dist", "snd-usb-audio-qmi.ko"),
    # --- btslim stage (SLIMbus BT audio) ---
    ("dist", "bam_dma.ko"),
    ("dist", "slimbus.ko"),
    ("dist", "slim-qcom-ngd-ctrl.ko"),
    ("oot",  "bt_fm_slim.ko"),
    # --- audio stage (Bolero + ADSP/Q6 + Cirrus Logic CS35L41 stereo smart amps + sec_audio_sysfs) ---
    ("oot",  "snd_event_dlkm.ko"),
    ("oot",  "q6_pdr_dlkm.ko"),
    ("oot",  "q6_notifier_dlkm.ko"),
    ("oot",  "apr_dlkm.ko"),
    ("oot",  "adsp_loader_dlkm.ko"),
    ("oot",  "q6_dlkm.ko"),
    ("oot",  "native_dlkm.ko"),
    ("oot",  "pinctrl_lpi_dlkm.ko"),
    ("oot",  "swr_dlkm.ko"),
    ("oot",  "swr_ctrl_dlkm.ko"),
    ("oot",  "platform_dlkm.ko"),
    ("oot",  "stub_dlkm.ko"),
    ("oot",  "hdmi_dlkm.ko"),
    ("oot",  "wcd_core_dlkm.ko"),
    ("oot",  "wcd9xxx_dlkm.ko"),
    ("oot",  "mbhc_dlkm.ko"),
    ("oot",  "bolero_cdc_dlkm.ko"),
    ("oot",  "va_macro_dlkm.ko"),
    ("oot",  "rx_macro_dlkm.ko"),
    ("oot",  "tx_macro_dlkm.ko"),
    ("oot",  "wsa_macro_dlkm.ko"),
    ("oot",  "wcd938x_slave_dlkm.ko"),
    ("oot",  "wcd938x_dlkm.ko"),
    ("oot",  "wcd937x_slave_dlkm.ko"),
    ("oot",  "wcd937x_dlkm.ko"),
    ("oot",  "wsa883x_dlkm.ko"),
    ("oot",  "pinctrl_wcd_dlkm.ko"),
    ("oot",  "swr_dmic_dlkm.ko"),
    ("oot",  "swr_haptics_dlkm.ko"),
    ("oot",  "sec_audio_sysfs.ko"),
    ("oot",  "snd-soc-wm-adsp.ko"),
    ("oot",  "snd-soc-cirrus-amp.ko"),
    ("oot",  "snd-soc-cs35l41-i2c.ko"),
    ("oot",  "machine_dlkm.ko"),
    # --- modem / RIL / IPA / RMTFS stage (a52_modem_guard FIRST so SSR never panics kernel) ---
    ("oot",  "a52_modem_guard.ko"),
    ("dist", "msm_sharedmem.ko"),
    ("dist", "heap_mem_ext_v01.ko"),
    ("dist", "msm_memshare.ko"),
    ("dist", "glink_pkt.ko"),
    ("oot",  "rmnet_mem.ko"),
    ("oot",  "gsim.ko"),
    ("dist", "usb_f_gsi.ko"),
    ("oot",  "ipam.ko"),
    ("oot",  "ipanetm.ko"),
    ("oot",  "rmnet_ctl.ko"),
    ("oot",  "rmnet_core.ko"),
    ("oot",  "rmnet_offload.ko"),
    ("oot",  "rmnet_shs.ko"),
    ("oot",  "dev_ril_bridge.ko"),
    # --- wlan driver (LAST in first stage; icnss2 probes it on WPSS FW ready after macloader) ---
    ("oot",  "wlan.ko"),
]

oot_aliases = []
for kind, fname in EXTRA_STAGES:
    if fname in BLOCK:
        sys.exit(f"ERROR: blocklisted module in EXTRA_STAGES: {fname}")
    if kind == "dist":
        before = len(order)
        visit_dist(fname)
        for added in order[before:]:
            register_name(added, srcpath[added])
    else:
        p = find_oot_ko(fname)
        vm = modinfo_field(p, "vermagic")
        if not vm or not vm[0].startswith(krel + " "):
            sys.exit(f"ERROR: {fname} vermagic mismatch: got {vm!r}, expected prefix '{krel} '")
        raw_deps = []
        for dline in modinfo_field(p, "depends"):
            for d in dline.split(","):
                d = d.strip()
                if d:
                    raw_deps.append(d)
        resolved_deps = []
        dist_by_norm = {os.path.splitext(k)[0].replace("-", "_"): k for k in relpath}
        for d in raw_deps:
            norm = d.replace("-", "_")
            if norm not in name_to_file and norm in dist_by_norm and dist_by_norm[norm] not in BLOCK:
                cand = dist_by_norm[norm]
                print(f"  auto-staging dist dep {cand} before {fname}")
                before = len(order)
                visit_dist(cand)
                for added in order[before:]:
                    register_name(added, srcpath[added])
            if norm not in name_to_file:
                sys.exit(f"ERROR: {fname} depends on '{d}' which is not loaded before it in modules.load")
            resolved_deps.append(name_to_file[norm])
        dep[fname] = resolved_deps
        seen.add(fname)
        order.append(fname)
        srcpath[fname] = p
        register_name(fname, p)
        mnames = modinfo_field(p, "name")
        mname = (mnames[0] if mnames else os.path.splitext(fname)[0]).replace("-", "_")
        for al in modinfo_field(p, "alias"):
            oot_aliases.append(f"alias {al} {mname}\n")

assert "tz_log_dlkm.ko" not in seen, "FATAL: tz_log_dlkm.ko must NEVER be loaded on yupik"
assert "phy-generic.ko" in seen, "FATAL: phy-generic.ko missing"
assert "qseecom_dlkm.ko" in seen, "FATAL: qseecom_dlkm.ko missing"
assert "msm_drm.ko" in seen, "FATAL: msm_drm.ko missing"
assert "qfprom-sys.ko" in seen, "FATAL: qfprom-sys.ko missing"
assert "msm_kgsl.ko" in seen, "FATAL: msm_kgsl.ko missing"
assert "videocc-sc7280.ko" in seen, "FATAL: videocc-sc7280.ko missing"
assert "msm-vidc.ko" in seen, "FATAL: msm-vidc.ko missing"
assert "synaptics_ts.ko" in seen, "FATAL: synaptics_ts.ko missing"
assert "dc_vibrator.ko" in seen, "FATAL: dc_vibrator.ko missing"
assert "sdhci-msm.ko" in seen, "FATAL: sdhci-msm.ko missing"
assert "icnss2.ko" in seen, "FATAL: icnss2.ko missing"
assert "btpower.ko" in seen, "FATAL: btpower.ko missing"
assert "bt_fm_slim.ko" in seen, "FATAL: bt_fm_slim.ko missing"
assert "wlan.ko" in seen, "FATAL: wlan.ko missing"
assert "qcom-cpufreq-hw.ko" in seen, "FATAL: qcom-cpufreq-hw.ko missing"
assert "bwmon.ko" in seen, "FATAL: bwmon.ko missing"
assert "memlat.ko" in seen, "FATAL: memlat.ko missing"
assert "qcom_lpm.ko" in seen, "FATAL: qcom_lpm.ko missing"
assert "a52sxq_bwcompat.ko" in seen, "FATAL: a52sxq_bwcompat.ko missing"
assert "frpc-adsprpc.ko" in seen, "FATAL: frpc-adsprpc.ko missing"
assert "a52sxq_dsp_boot.ko" in seen, "FATAL: a52sxq_dsp_boot.ko missing"
assert "mfd_s2mu106.ko" in seen, "FATAL: mfd_s2mu106.ko missing"
assert "s2mu106_fuelgauge.ko" in seen, "FATAL: s2mu106_fuelgauge.ko missing"
assert "s2mu106_charger.ko" in seen, "FATAL: s2mu106_charger.ko missing"
assert "sm5451-charger.ko" in seen, "FATAL: sm5451-charger.ko missing"
assert "sec-battery.ko" in seen, "FATAL: sec-battery.ko missing"
assert "s2mu106-usbpd.ko" in seen, "FATAL: s2mu106-usbpd.ko missing"
assert "sec_thermistor.ko" in seen, "FATAL: sec_thermistor.ko missing"
assert "bolero_cdc_dlkm.ko" in seen, "FATAL: bolero_cdc_dlkm.ko missing"
assert "sec_audio_sysfs.ko" in seen, "FATAL: sec_audio_sysfs.ko missing"
assert "snd-soc-wm-adsp.ko" in seen, "FATAL: snd-soc-wm-adsp.ko missing"
assert "snd-soc-cirrus-amp.ko" in seen, "FATAL: snd-soc-cirrus-amp.ko missing"
assert "snd-soc-cs35l41-i2c.ko" in seen, "FATAL: snd-soc-cs35l41-i2c.ko missing"
assert "machine_dlkm.ko" in seen, "FATAL: machine_dlkm.ko missing"
assert "snd-usb-audio-qmi.ko" in seen, "FATAL: snd-usb-audio-qmi.ko missing"
assert "a52_modem_guard.ko" in seen, "FATAL: a52_modem_guard.ko missing"
assert "msm_sharedmem.ko" in seen, "FATAL: msm_sharedmem.ko missing"
assert "ipam.ko" in seen, "FATAL: ipam.ko missing"
assert "dev_ril_bridge.ko" in seen, "FATAL: dev_ril_bridge.ko missing"
assert "nfc_sec.ko" in seen, "FATAL: nfc_sec.ko missing"
assert "adsp_factory_dlkm.ko" in seen, "FATAL: adsp_factory_dlkm.ko missing"
assert "sec_argos.ko" in seen, "FATAL: sec_argos.ko missing"
assert "ntfs3.ko" in seen, "FATAL: ntfs3.ko missing"
assert "leds-s2mu106.ko" in seen, "FATAL: leds-s2mu106.ko missing"
assert "s2mpb03.ko" in seen, "FATAL: s2mpb03.ko missing"
assert "camera.ko" in seen, "FATAL: camera.ko missing"
assert order[-1] == "wlan.ko", f"wlan.ko must be last in modules.load, got {order[-1]}"
assert order.index("i2c-gpio.ko") < order.index("s2mpb03.ko") < order.index("camera.ko"), "camera PMIC load order invalid"
assert order.index("leds-s2mu106.ko") < order.index("camera.ko"), "leds-s2mu106 must precede camera"
assert order.index("a52_modem_guard.ko") < order.index("ipam.ko"), "a52_modem_guard must precede ipam"
assert order.index("cpufreq_limit.ko") < order.index("sec_argos.ko"), "cpufreq_limit must precede sec_argos"
assert order.index("sec_audio_sysfs.ko") < order.index("snd-soc-cirrus-amp.ko") < order.index("snd-soc-cs35l41-i2c.ko") < order.index("machine_dlkm.ko"), "audio amp load order invalid"
assert order.index("qcom-cpufreq-hw.ko") < order.index("sched-walt.ko"), "qcom-cpufreq-hw must precede sched-walt"
assert order.index("governor_msm_adreno_tz.ko") < order.index("msm_kgsl.ko"), "governor_msm_adreno_tz must precede msm_kgsl"
assert order.index("governor_gpubw_mon.ko") < order.index("msm_kgsl.ko"), "governor_gpubw_mon must precede msm_kgsl"
assert order.index("sec_core.ko") < order.index("sec_cmd.ko") < order.index("synaptics_ts.ko"), "touch load order invalid"
assert order.index("sec_vibrator.ko") < order.index("dc_vibrator.ko"), "sec_vibrator must precede dc_vibrator"
assert order.index("qcom_q6v5_pas.ko") < order.index("icnss2.ko") < order.index("wlan.ko"), "wlan load order invalid"

for m in order:
    shutil.copy2(srcpath[m], os.path.join(lm, m))

with open(os.path.join(lm, "modules.load"), "w") as f:
    for m in order:
        f.write(m + "\n")

# Flat modules.dep covering BOTH dist and out-of-tree modules (libmodprobe requires every modules.load entry here)
with open(os.path.join(lm, "modules.dep"), "w") as f:
    for m in order:
        deps = [d for d in dep.get(m, []) if d in seen]
        if deps:
            f.write(f"{m}: {' '.join(deps)}\n")
        else:
            f.write(f"{m}:\n")

# Filter modules.alias to only shipped modules + append out-of-tree aliases
shipped_modnames = set(name_to_file.keys())
aliases = []
alias_src = os.path.join(modroot, "modules.alias")
if os.path.isfile(alias_src):
    with open(alias_src) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "alias" and parts[2].replace("-", "_") in shipped_modnames:
                aliases.append(line)
aliases.extend(oot_aliases)
with open(os.path.join(lm, "modules.alias"), "w") as f:
    f.writelines(aliases)

# Empty softdep preserves our explicit load order in modules.load
open(os.path.join(lm, "modules.softdep"), "w").close()
with open(os.path.join(lm, "modules.blocklist"), "w") as f:
    for b in sorted(BLOCK):
        f.write(f"blocklist {os.path.splitext(b)[0].replace('-', '_')}\n")

print(f"  staged {len(order)} first-stage modules ({sum(os.path.getsize(os.path.join(lm, m)) for m in order)/1e6:.2f} MB)")
print(f"  secure tail: {' -> '.join(order[-9:])}")
PY

# Module options: SHM_BRIDGE_OFF=1 (fixes PROCA TA / vaultkeeperd loop on One UI 9) + ICE_RAW=1 (native UFS inline crypto)
: > "$LM/modules.options"
if [ "$SHM_BRIDGE_OFF" = 1 ]; then
	strings "$LM/qcom-scm.ko" | grep -q '^parmtype=a52_no_shm_bridge:' || die "SHM_BRIDGE_OFF=1: qcom-scm.ko lacks a52_no_shm_bridge (soc-repo patch 0024)"
	echo 'options qcom_scm a52_no_shm_bridge=1' >> "$LM/modules.options"
fi
if [ "$ICE_RAW" = 1 ]; then
	strings "$LM/qcom_ice.ko" | grep -q '^parmtype=a52_no_hwkm:' || die "ICE_RAW=1: qcom_ice.ko lacks a52_no_hwkm (soc-repo patch 0021)"
	strings "$LM/ufshcd-crypto-qti.ko" | grep -q '^parmtype=a52_raw_keys:' || die "ICE_RAW=1: ufshcd-crypto-qti.ko lacks a52_raw_keys (soc-repo patch 0021)"
	echo 'options qcom_ice a52_no_hwkm=1' >> "$LM/modules.options"
	echo 'options ufshcd_crypto_qti a52_raw_keys=1' >> "$LM/modules.options"
fi
if [ -n "${GPU_BUSY_UP:-}" ]; then
	strings "$LM/governor_msm_adreno_tz.ko" | grep -q '^parmtype=a52_busy_up_pct:' || die "GPU_BUSY_UP: governor_msm_adreno_tz.ko lacks a52_busy_up_pct (soc-repo patch 0018)"
	echo "options governor_msm_adreno_tz a52_busy_up_pct=$GPU_BUSY_UP" >> "$LM/modules.options"
fi
strings "$LM/a52sxq_dsp_boot.ko" | grep -q '^parmtype=rescan_after_adsp:' || die "a52sxq_dsp_boot.ko lacks rescan_after_adsp"
echo 'options a52sxq_dsp_boot rescan_after_adsp=1 hold_until_adsp=qcom,adsp-notify+qcom,msm-audio-apr+qcom,audio-ref-clk+qcom,msm-cdc-pinctrl+qcom,q6core-audio+qcom,adsp-loader' >> "$LM/modules.options"
echo "  modules.options: $(tr '\n' '; ' < "$LM/modules.options")"
! grep -qx 'tz_log_dlkm.ko' "$LM/modules.load" || die "tz_log_dlkm.ko found in modules.load"

(cd "$RD" && find . -mindepth 1 | LC_ALL=C sort | cpio -o -H newc --quiet --owner=0:0) | lz4 -l -12 -q > "$K/vendor-ramdisk-a73.cpio.lz4"
# Append 4-byte LZ4-legacy end marker (chunk size 0) so Linux unlz4 stops cleanly before
# One UI's gzip boot ramdisk (otherwise unlz4 reads the gzip header as a chunk length and panics).
printf '\0\0\0\0' >> "$K/vendor-ramdisk-a73.cpio.lz4"
echo "  vendor-ramdisk-a73.cpio.lz4: $(stat -c %s "$K/vendor-ramdisk-a73.cpio.lz4") bytes"

# ---------------------------------------------------------------- 6. Build ready-to-flash boot.img, vendor_boot.img, dtbo.img (MCK-style direct TWRP ZIP)
BASE_DIR="$HERE/a73-base"
[ -f "$BASE_DIR/boot-base.img" ] || die "missing $BASE_DIR/boot-base.img"
[ -f "$BASE_DIR/vendor_boot-base.img" ] || die "missing $BASE_DIR/vendor_boot-base.img"

case "$NAME" in
	aurora-*)
		VER_TAG="${NAME#aurora-}"
		ZK="Aurora-Kernel-${VER_TAG}-a73xq-twrp.zip"
		TITLE_INSTALL="Aurora Kernel ${VER_TAG} ($KREL)"
		;;
	*)
		VER_TAG="$NAME"
		ZK="a73xq-k612-$NAME-twrp.zip"
		TITLE_INSTALL="Aurora Kernel ($NAME / $KREL)"
		;;
esac

echo "== building ready-to-flash boot.img, vendor_boot.img, dtbo.img with a52boot-host"
IMG_WORK=$ST/imgwork
ZIMG=$ST/zimg
mkdir -p "$IMG_WORK" "$ZIMG/images" "$ZIMG/META-INF/com/google/android"

cp "$BASE_DIR/boot-base.img" "$IMG_WORK/boot-in.img"
truncate -s 100663296 "$IMG_WORK/boot-in.img"
cp "$BASE_DIR/vendor_boot-base.img" "$IMG_WORK/vendor_boot-in.img"
truncate -s 100663296 "$IMG_WORK/vendor_boot-in.img"

"$AKH" mkboot "$IMG_WORK/boot-in.img" "$K/Image" "$IMG_WORK/boot-full.img"
"$AKH" mkvendor "$IMG_WORK/vendor_boot-in.img" "$K/vendor_boot.dtb" "$K/vendor-cmdline.txt" \
	"$K/vendor-ramdisk-a73.cpio.lz4" "$IMG_WORK/vendor_boot-full.img"
"$AKH" budget "$IMG_WORK/boot-full.img" "$IMG_WORK/vendor_boot-full.img"

trim4k() {
	local src=$1 dst=$2
	local csz=$("$AKH" info "$src" | sed -n 's/^content_size=//p')
	[ -n "$csz" ] || die "a52boot info failed to report content_size for $src"
	local aligned=$(( (csz + 4095) / 4096 * 4096 ))
	dd if="$src" of="$dst" bs=4096 count=$(( aligned / 4096 )) status=none
}

trim4k "$IMG_WORK/boot-full.img" "$ZIMG/images/boot.img"
trim4k "$IMG_WORK/vendor_boot-full.img" "$ZIMG/images/vendor_boot.img"
DTBO_SZ=$(stat -c %s "$K/dtbo.raw")
DTBO_ALIGNED=$(( (DTBO_SZ + 4095) / 4096 * 4096 ))
cp "$K/dtbo.raw" "$ZIMG/images/dtbo.img"
truncate -s "$DTBO_ALIGNED" "$ZIMG/images/dtbo.img"

echo "== verifying final trimmed images with a52boot-host"
for p in boot vendor_boot dtbo; do
	echo "  -- images/$p.img ($(stat -c %s "$ZIMG/images/$p.img") bytes) --"
	"$AKH" info "$ZIMG/images/$p.img" | sed 's/^/     /'
done
"$AKH" budget "$ZIMG/images/boot.img" "$ZIMG/images/vendor_boot.img"

printf '# Dummy file\n' > "$ZIMG/META-INF/com/google/android/updater-script"
cat > "$ZIMG/META-INF/com/google/android/update-binary" <<UBEOF
#!/sbin/sh
OUTFD=/proc/self/fd/\$2
ZIPFILE="\$3"
TMPDIR="/tmp/aurora-flash"

ui_print() {
  while [ "\$1" ]; do
    echo -e "ui_print \$1\nui_print" >> "\$OUTFD"
    shift
  done
}

set_progress() { echo "set_progress \$1" >> "\$OUTFD"; }

ui_print " "
ui_print "********************************************"
ui_print "    $TITLE_INSTALL"
ui_print "          Galaxy A73 5G (a73xq)             "
ui_print "             by @eversonsouzz               "
ui_print "********************************************"
ui_print " "

if ! getprop ro.boot.bootloader | grep -qE "A736"; then
  ui_print "- Device is not Galaxy A73 5G (A736), aborting..."
  exit 1
fi

rm -rf "\$TMPDIR"
mkdir -p "\$TMPDIR"

ui_print "- Extracting boot.img, vendor_boot.img and dtbo.img..."
unzip -o "\$ZIPFILE" "images/boot.img" "images/vendor_boot.img" "images/dtbo.img" -d "\$TMPDIR" >/dev/null || {
  ui_print "! Failed to extract images from zip!"
  rm -rf "\$TMPDIR"
  exit 1
}

set_progress 20
ui_print "- Flashing boot.img ($KREL, clean ramdisk)..."
dd if="\$TMPDIR/images/boot.img" of="/dev/block/bootdevice/by-name/boot" bs=4M || {
  ui_print "! Failed to flash boot.img!"
  rm -rf "\$TMPDIR"
  exit 1
}

set_progress 50
ui_print "- Flashing dtbo.img..."
dd if="\$TMPDIR/images/dtbo.img" of="/dev/block/bootdevice/by-name/dtbo" bs=4M || {
  ui_print "! Failed to flash dtbo.img!"
  rm -rf "\$TMPDIR"
  exit 1
}

set_progress 80
ui_print "- Flashing vendor_boot.img (6.12 modules + Aurora tunables)..."
dd if="\$TMPDIR/images/vendor_boot.img" of="/dev/block/bootdevice/by-name/vendor_boot" bs=4M || {
  ui_print "! Failed to flash vendor_boot.img!"
  rm -rf "\$TMPDIR"
  exit 1
}

sync
set_progress 100
rm -rf "\$TMPDIR"
ui_print " "
ui_print "$TITLE_INSTALL installed successfully!"
ui_print "Credits: @kusti420, @OmarAlsmehan, @utkustnr,"
ui_print "         @salvogiangri & @eversonsouzz"
ui_print "********************************************"
UBEOF
chmod 0755 "$ZIMG/META-INF/com/google/android/update-binary"

cat > "$ZIMG/README-AURORA-A73.txt" <<EOF
$TITLE_INSTALL - Galaxy A73 5G (SM-A736B, a73xq)
Credits: @kusti420 (SM7325 6.12), @OmarAlsmehan (Nova-Kernel), @utkustnr (MCK), @salvogiangri (UN1CA) & @eversonsouzz (A73 port)

Direct prebuilt images zip (MCK-style — NO AnyKernel repacking):
- images/boot.img         ($KREL + clean UN1CA ramdisk, ready to flash or patch with KSU)
- images/vendor_boot.img  (UN1CA vendor ramdisk + 6.12 modules + Aurora tunables + DTB)
- images/dtbo.img         (padded A73 6.12 DTBO)

Linux 6.12 optimizations (applied cleanly without SELinux denials):
- Full ARM64 MGLRU (0x0003 + min_ttl_ms=1000 anti-thrashing) + ARM64 CONT-PTE 64kB mTHP (madvise)
- Balanced VM/reclaim (swappiness=90, watermark_scale_factor=70, compaction_proactiveness=15, vfs_cache_pressure=80)
- Native LZ4 zRAM default (+ ZSTD, multi-comp, writeback)
- WALT CPU scheduler + 300s guard keeping duplicate WALT input_boost off (input_boost_ms=0)
- TCP BBR + default_qdisc=fq (via kernel bootarg before SELinux) + TCP Fast Open (TFO=3)
- UFS queue tuning (iostats=0, rq_affinity=2; WriteBooster managed dynamically by UFS clock-scaling) + Adreno 642L idle_timer=64ms
- Native Linux 6.12 ntfs3.ko (USB OTG NTFS read/write)
- Complete A73 6.12 hardware stack (including QUAT_TDM_RX_0_Voice Mixer for WhatsApp/VoIP & SIM1/2 calls)

Install (TWRP):
1. Flash $ZK directly in TWRP (flashes boot.img, dtbo.img and vendor_boot.img cleanly via dd).
2. Or extract images/boot.img from the zip anytime if you want to patch it manually.
EOF

echo "== zipping $ZK (MCK-style direct images zip)"
python3 -I "$HERE/detzip.py" "$OUT/$ZK" "$ZIMG"
cp "$ZIMG/README-AURORA-A73.txt" "$OUT/README-AURORA-A73.txt"
chmod 0644 "$OUT/$ZK" "$OUT/README-AURORA-A73.txt"
(cd "$OUT" && sha256sum "$ZK" README-AURORA-A73.txt > SHA256SUMS)
unzip -tq "$OUT/$ZK" > /dev/null || die "$ZK: unzip -t failed"
ls -lh "$OUT"
cat "$OUT/SHA256SUMS"
