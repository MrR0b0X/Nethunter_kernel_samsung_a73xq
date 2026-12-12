#!/usr/bin/bash
# Written by: cyberknight777
# YAKB v1.0
# Copyright (c) 2022-2023 Cyber Knight <cyberknight755@gmail.com>
#
#			GNU GENERAL PUBLIC LICENSE
#			 Version 3, 29 June 2007
#
# Copyright (C) 2007 Free Software Foundation, Inc. <https://fsf.org/>
# Everyone is permitted to copy and distribute verbatim copies
# of this license document, but changing it is not allowed.

# Some Placeholders: [!] [*] [✓] [✗]

# Default defconfig to use for builds.
export CONFIG=nethunter_defconfig
export FRAG="${CODENAME:-a73xq}.config"

# Default directory where kernel is located in.
KDIR=$(pwd)
export KDIR

# Device name.
case "${CODENAME:-a73xq}" in
    a73xq) export DEVICE="Samsung A73 5G"; DTS_FAMILY=a73 ;;
    a52sxq) export DEVICE="Samsung A52s 5G"; DTS_FAMILY=a52 ;;
    m52xq) export DEVICE="Samsung M52 5G"; DTS_FAMILY=m52 ;;
    *) echo "Unsupported CODENAME: ${CODENAME}" >&2; exit 1 ;;
esac
export DTS_FAMILY

# Device codename.
export CODENAME="${CODENAME:-a73xq}"

# Builder name.
export BUILDER="Robin"

# Kernel repository URL.
export REPO_URL="https://github.com/MrR0b0X/Nethunter_kernel_samsung_a73xq"

# Commit hash of HEAD.
COMMIT_HASH=$(git rev-parse --short HEAD)
export COMMIT_HASH

# Telegram Information. Set 1 to enable. | Set 0 to disable.
export TGI="${TGI:-1}"
export CHATID=6010949455

# Necessary variables to be exported.
export ci
export version

# Number of jobs to run.
PROCS=$(nproc --all)
export PROCS

# Flag: set to 1 if "mod" is passed as an argument.
BUILD_MODULES=0
for _a in "$@"; do [[ "$_a" == "mod" ]] && BUILD_MODULES=1; done
export BUILD_MODULES

# Flag: set to 1 if "hdr" is passed as an argument.
HEADERS=0
for _a in "$@"; do [[ "$_a" == "hdr" ]] && HEADERS=1; done
export HEADERS

# Compiler to use for builds.
export COMPILER=clang

# Requirements
if [ "${ci}" != 1 ]; then
    if ! hash dialog make curl wget unzip find 2>/dev/null; then
        echo -e "\n\e[1;31m[✗] Install dialog, make, curl, wget, unzip, and find! \e[0m"
        exit 1
    fi
fi

if [[ "${COMPILER}" = gcc ]]; then
    if [ ! -d "${KDIR}/gcc64" ]; then
        wget -O 64.tar.xz https://releases.linaro.org/components/toolchain/binaries/4.9-2016.02/aarch64-linux-gnu/gcc-linaro-4.9-2016.02-x86_64_aarch64-linux-gnu.tar.xz && tar -xf 64.tar.xz
        mv "${KDIR}"/gcc-linaro-4.9-2016.02-x86_64_aarch64-linux-gnu "${KDIR}"/gcc64 && rm -rf 64.tar.xz
    fi

    KBUILD_COMPILER_STRING=$("${KDIR}"/gcc64/bin/aarch64-linux-gnu-gcc --version | head -n 1)
    export KBUILD_COMPILER_STRING
    export PATH="${KDIR}"/gcc64/bin:/usr/bin/:${PATH}
    MAKE+=(
        ARCH=arm64
        LOCALVERSION=
        O=out
        CROSS_COMPILE=aarch64-linux-gnu-
    )

elif [[ "${COMPILER}" = clang ]]; then
    if [ ! -d "${KDIR}/clang" ]; then
        mkdir clang
        wget -O clang.tar.zst https://github.com/Neutron-Toolchains/clang-build-catalogue/releases/download/06092026/neutron-clang-06092026.tar.zst
        tar --zstd -xf clang.tar.zst -C clang
        rm -rf clang.tar.zst

    fi

    KBUILD_COMPILER_STRING=$("${KDIR}"/clang/bin/clang -v 2>&1 | head -n 1 | sed 's/(https..*//' | sed 's/ version//')
    export KBUILD_COMPILER_STRING

    export CLANG_PREBUILT_BIN=$KDIR/clang/bin
    export PATH=$CLANG_PREBUILT_BIN/:/usr/bin/:${PATH}
    MAKE+=(
        ARCH=arm64
        LOCALVERSION=
	    O=out
	    LLVM=1
	    LLVM_IAS=1
    )
fi


# Linux 6.12 tool overrides must reach make as arguments.
MAKE+=(
    RUSTC="${RUSTC:-rustc}"
    HOSTRUSTC="${HOSTRUSTC:-${RUSTC:-rustc}}"
    BINDGEN="${BINDGEN:-bindgen}"
)

if [ "${ci}" != 1 ]; then
    if [ -z "${kver}" ]; then
        echo -ne "\e[1mEnter kver: \e[0m"
        read -r kver
    else
        export KBUILD_BUILD_VERSION=${kver}
    fi

    if [ -z "${zipn}" ]; then
        echo -ne "\e[1mEnter zipname: \e[0m"
        read -r zipn
    fi

else
    export KBUILD_BUILD_VERSION=${kver}
    export KBUILD_BUILD_HOST="builder"
    export KBUILD_BUILD_USER="MrR0b0X"
    export VERSION=$version
    kver=$KBUILD_BUILD_VERSION
    zipn=NetHunter-${CODENAME}-${VERSION}
fi

# A function to exit on SIGINT.
exit_on_signal_SIGINT() {
    echo -e "\n\n\e[1;31m[✗] Received INTR call - Exiting...\e[0m"
    exit 0
}
trap exit_on_signal_SIGINT SIGINT

# A function to send message(s) via Telegram's BOT api.
tg() {
    curl -sX POST https://api.telegram.org/bot"${TOKEN}"/sendMessage \
        -d chat_id="${CHATID}" \
        -d parse_mode=Markdown \
        -d disable_web_page_preview=true \
        -d text="$1" &>/dev/null
}

# A function to send file(s) via Telegram's BOT api.
tgs() {
    MD5=$(md5sum "$1" | cut -d' ' -f1)
    curl -fsSL -X POST -F document=@"$1" https://api.telegram.org/bot"${TOKEN}"/sendDocument \
        -F "chat_id=${CHATID}" \
        -F "parse_mode=Markdown" \
        -F "caption=$2 | *MD5*: \`$MD5\`"
}

# A function to clean kernel source prior building.
clean() {
    echo -e "\n\e[1;93m[*] Cleaning source and out/ directory! \e[0m"
    make clean && make mrproper && rm -rf "${KDIR}"/out
    echo -e "\n\e[1;32m[✓] Source cleaned and out/ removed! \e[0m"
}

# A function to regenerate defconfig.
rgn() {
    echo -e "\n\e[1;93m[*] Regenerating defconfig! \e[0m"
    make "${MAKE[@]}" "$CONFIG" "$FRAG" || return 1
    echo -e "\n\e[1;32m[✓] Defconfig regenerated! \e[0m"
}

# A function to open a menu based program to update current config.
mcfg() {
    rgn || return 1
    echo -e "\n\e[1;93m[*] Making Menuconfig! \e[0m"
    make "${MAKE[@]}" menuconfig
    cp -rf "${KDIR}"/out/.config "${KDIR}"/arch/arm64/configs/$CONFIG
    echo -e "\n\e[1;32m[✓] Saved Modifications! \e[0m"
}

# A function to build the kernel.
img() {
    if [[ "${TGI}" != "0" ]]; then
        tg "
*Build Number*: \`${kver}\`
*Builder*: \`${BUILDER}\`
*Core count*: \`$(nproc --all)\`
*Device*: \`${DEVICE} [${CODENAME}]\`
*Kernel Version*: \`$(make kernelversion 2>/dev/null)\`
*Date*: \`$(date)\`
*Zip Name*: \`${zipn}\`
*Compiler*: \`${KBUILD_COMPILER_STRING}\`
*Branch*: \`$(git rev-parse --abbrev-ref HEAD)\`
*Last Commit*: [${COMMIT_HASH}](${REPO_URL}/commit/${COMMIT_HASH})
"
    fi
    rgn || return 1
    echo -e "\n\e[1;93m[*] Building Kernel! \e[0m"
    BUILD_START=$(date +"%s")
    set -o pipefail
    if ! time make -j"$PROCS" "${MAKE[@]}" Image 2>&1 | tee log.txt; then
        echo "Kernel compilation failed; see log.txt" >&2
        return 1
    fi
    BUILD_END=$(date +"%s")
    DIFF=$((BUILD_END - BUILD_START))
    if [ -f "${KDIR}/out/arch/arm64/boot/Image" ]; then
        if [[ "${SILENT}" != "1" && "${TGI}" != "0" ]]; then
            tg "*Kernel Built after $((DIFF / 60)) minute(s) and $((DIFF % 60)) second(s)*"
        fi
        echo -e "\n\e[1;32m[✓] Kernel built after $((DIFF / 60)) minute(s) and $((DIFF % 60)) second(s)! \e[0m"
    else
        if [[ "${TGI}" != "0" ]]; then
            tgs "log.txt" "*Build failed*"
        fi
        echo -e "\n\e[1;31m[✗] Build Failed! \e[0m"
        exit 1
    fi
}

# A function to build DTBs.
dtb() {
    rgn || return 1
    echo -e "\n\e[1;93m[*] Building DTBS! \e[0m"
    local dts_dir="samsung/${DTS_FAMILY}/${CODENAME}"
    local overlays=() source
    local region="${DTS_REGION:-eur_open}"
    for source in "${KDIR}/arch/arm64/boot/dts/${dts_dir}/${CODENAME}_${region}_w00_"*.dts; do
        [[ -f "$source" ]] || { echo "No DTS files for $CODENAME / $region" >&2; return 1; }
        overlays+=("${dts_dir}/$(basename "${source%.dts}").dtbo")
    done
    time make -j"$PROCS" "${MAKE[@]}" DTC_FLAGS=-@ \
        DTC_INCLUDE="${KDIR}/include" vendor/qcom/yupik.dtb "${overlays[@]}" || return 1
    local images=() overlay
    for overlay in "${overlays[@]}"; do
        images+=("${KDIR}/out/arch/arm64/boot/dts/${overlay}")
    done
    python3 "${KDIR}/scripts/mkdtboimg.py" create \
        "${KDIR}/out/arch/arm64/boot/dtbo.img" --page_size=2048 "${images[@]}" || return 1
    echo -e "\n\e[1;32m[✓] Built DTBS! \e[0m"
}

# Internal helper: repack vendor_boot.img (with or without newly built modules).
# Called by mod() after building modules, or by mkzip() when mod was not requested.
_repack_vendor_boot() {
    # -----------------------------------------------------------------
    # 1. Ensure helper tools (magiskboot, avbtool) are present
    # -----------------------------------------------------------------
    TOOLSDIR="${KDIR}/toolz"
    mkdir -p "$TOOLSDIR"

    # magiskboot
    if [[ ! -f "$TOOLSDIR/magiskboot" ]]; then
        echo "  -> Downloading magiskboot from Magisk release..."
        APK_URL="$(curl -s "https://api.github.com/repos/topjohnwu/Magisk/releases" | grep -oE 'https://[^\"]+\.apk' | grep 'Magisk[-.]v' | head -n 1)"
        wget -O "$TOOLSDIR/magisk.apk" "$APK_URL"
        unzip -p "$TOOLSDIR/magisk.apk" "lib/x86_64/libmagiskboot.so" > "$TOOLSDIR/magiskboot"
        chmod +x "$TOOLSDIR/magiskboot"
        rm -f "$TOOLSDIR/magisk.apk"
    fi

    # avbtool
    if [[ ! -f "$TOOLSDIR/avbtool" ]]; then
        echo "  -> Downloading avbtool..."
        AVBTOOL_URL="https://android.googlesource.com/platform/external/avb/+/refs/heads/main/avbtool.py?format=TEXT"
        curl -s "$AVBTOOL_URL" | base64 --decode > "$TOOLSDIR/avbtool"
        chmod +x "$TOOLSDIR/avbtool"
    fi

    export PATH="$TOOLSDIR:$PATH"

    # -----------------------------------------------------------------
    # 2. Obtain the stock vendor_boot.img for A73
    # -----------------------------------------------------------------
    VENDOR_ZIP_URL="https://github.com/nicodotgit/proprietary_vendor_samsung_a73xq/releases/download/A736BXXSAGZA1_OJM/A736BXXSAGZA1_kernel.tar"
    VENDOR_IMG_LZ4="vendor_boot.img.lz4"
    VENDOR_IMG="${VENDOR_BOOT_IMG:-$TOOLSDIR/vendor_boot.img}"
    if [[ "$CODENAME" != a73xq && -z "${VENDOR_BOOT_IMG:-}" ]]; then
        echo "VENDOR_BOOT_IMG must name this device's stock vendor_boot.img." >&2
        return 1
    fi
    if [[ -n "${VENDOR_BOOT_IMG:-}" && ! -f "$VENDOR_IMG" ]]; then
        echo "VENDOR_BOOT_IMG does not exist: $VENDOR_IMG" >&2
        return 1
    fi
    if [[ ! -f "$VENDOR_IMG" ]]; then
        echo "  -> Downloading stock vendor_boot.img for A73..."
        wget -O "$TOOLSDIR/kernel.tar" "$VENDOR_ZIP_URL"
        tar xf "$TOOLSDIR/kernel.tar" -C "$TOOLSDIR" "$VENDOR_IMG_LZ4"
        # Decompress LZ4
        lz4 -d --rm "$TOOLSDIR/vendor_boot.img.lz4" "$VENDOR_IMG"
        rm -f "$TOOLSDIR/kernel.tar"
    fi

    # Working copy in out/
    VENDOR_BOOT_OUT="${KDIR}/out/arch/arm64/boot/vendor_boot.img"
    mkdir -p "$(dirname "$VENDOR_BOOT_OUT")"
    cp "$VENDOR_IMG" "$VENDOR_BOOT_OUT"

    # -----------------------------------------------------------------
    # 3. Erase footer, unpack, and modify vendor_boot
    # -----------------------------------------------------------------
    TEMP_DIR="${KDIR}/out/vendor_boot_repack"
    mkdir -p "$TEMP_DIR"
    cd "$TEMP_DIR" || exit 1

    avbtool erase_footer --image "$VENDOR_BOOT_OUT"
    magiskboot unpack -h "$VENDOR_BOOT_OUT"  # preserve header

    # Adjust header (set slot suffix to 001)
    sed -Ei 's/(name=SRP[[:alnum:]]*)[0-9]{3}/\1001/' header
    [[ "$DEBUG" == "true" ]] && sed -i '2 s/$/ androidboot.selinux=permissive/' header

    # -----------------------------------------------------------------
    # 4. Replace DTB with the one we just built
    # ----------------------------------------------------------------- 
    DTB_SRC="${KDIR}/out/arch/arm64/boot/dts/vendor/qcom/yupik.dtb"
    if [ -f "$DTB_SRC" ]; then
        rm dtb && cp "$DTB_SRC" dtb
    else
        echo -e "\e[1;33m[!] yupik.dtb not found, keeping original DTB\e[0m"
    fi

    # -----------------------------------------------------------------
    # 5. Extract and modify fstab.qcom
    # -----------------------------------------------------------------
    magiskboot cpio ramdisk.cpio "extract first_stage_ramdisk/fstab.qcom fstab.qcom"
    awk 'BEGIN{OFS="\t"} /^(system|vendor|product|odm)\s/&&!seen[$1]++ \
        {rest=$4;for(i=5;i<=NF;i++)rest=rest"\t"$i; \
        for(i=1;i<=3;i++) print $1,$2,(i==1?"erofs":i==2?"ext4":"f2fs"),rest;next}1' \
        fstab.qcom > fstab.qcom.new

    # -----------------------------------------------------------------
    # 6. Prepare cpio commands
    # -----------------------------------------------------------------
    declare -a cpio_cmds=()

    # Remove old fstab, add modified one
    cpio_cmds+=("rm first_stage_ramdisk/fstab.qcom")
    if [ -s fstab.qcom.new ]; then
        cpio_cmds+=("add 0644 first_stage_ramdisk/fstab.qcom fstab.qcom.new")
    fi

    # Include only the selected device's firmware, matching the built-in list.
    local firmware_files=() firmware parent
    local -A firmware_dirs=()
    read -r -a firmware_files <<< "$(sed -n 's/^CONFIG_EXTRA_FIRMWARE="\(.*\)"/\1/p' "${KDIR}/out/.config")"
    if (( ${#firmware_files[@]} )); then
        cpio_cmds+=("mkdir 0755 lib/firmware")
        for firmware in "${firmware_files[@]}"; do
            [[ -f "${KDIR}/firmware/${firmware}" ]] || {
                echo "Missing device firmware: ${firmware}" >&2
                return 1
            }
            parent=$(dirname "$firmware")
            if [[ "$parent" != . && -z "${firmware_dirs[$parent]:-}" ]]; then
                cpio_cmds+=("mkdir 0755 lib/firmware/${parent}")
                firmware_dirs[$parent]=1
            fi
            cpio_cmds+=("add 0644 lib/firmware/${firmware} ${KDIR}/firmware/${firmware}")
        done
    fi

    # Remove old modules and add newly built ones (only if modules were built this run)
    cpio_cmds+=("rm -r lib/modules")
    cpio_cmds+=("mkdir 0755 lib/modules")

    if [[ "${BUILD_MODULES}" == "1" ]]; then
    # Get kernel release
    KERNEL_RELEASE=$(cat "${KDIR}/out/include/config/kernel.release" 2>/dev/null)
    if [ -n "$KERNEL_RELEASE" ]; then
        MODULE_DIR="${KDIR}/out/modules/lib/modules/$KERNEL_RELEASE"
        if [ -d "$MODULE_DIR" ]; then
            # Add all .ko files
            for ko in $(find "$MODULE_DIR" -name '*.ko' -type f); do
                cpio_cmds+=("add 0644 lib/modules/$(basename "$ko") $ko")
            done

            # Add module metadata files with transformations
            for f in modules.alias modules.softdep modules.dep modules.order; do
                if [ -f "$MODULE_DIR/$f" ]; then
                    case "$f" in
                        modules.order)
                            sed 's/.*\///g' "$MODULE_DIR/$f" > "$TEMP_DIR/modules.load"
                            cpio_cmds+=("add 0644 lib/modules/modules.load $TEMP_DIR/modules.load")
                            ;;
                        modules.dep)
                            cp "$MODULE_DIR/$f" "$TEMP_DIR/modules.dep"
                            sed -i 's|\(kernel\/[^: ]*\/\)\([^: ]*\.ko\)|/lib/modules/\2|g' "$TEMP_DIR/modules.dep"
                            cpio_cmds+=("add 0644 lib/modules/modules.dep $TEMP_DIR/modules.dep")
                            ;;
                        *)
                            cpio_cmds+=("add 0644 lib/modules/$f $MODULE_DIR/$f")
                            ;;
                    esac
                fi
            done
        else
            echo -e "\e[1;33m[!] Module directory not found, skipping modules\e[0m"
        fi
    else
        echo -e "\e[1;33m[!] Kernel release not found, skipping modules\e[0m"
    fi
    else
        echo -e "\e[1;33m[!] Skipping module injection (build with 'mod' to include modules)\e[0m"
    fi

    # Apply all cpio modifications
    magiskboot cpio ramdisk.cpio "${cpio_cmds[@]}"

    # -----------------------------------------------------------------
    # 7. Repack vendor_boot.img
    # -----------------------------------------------------------------
    magiskboot repack "$VENDOR_BOOT_OUT" vendor_boot.img
    mv -f vendor_boot.img "$VENDOR_BOOT_OUT"
    cd "${KDIR}" || exit 1
    rm -rf "$TEMP_DIR"

    echo -e "\n\e[1;32m[✓] vendor_boot.img rebuilt with new modules & firmware\e[0m"
}

# Build modules and pack them into vendor_boot.img.
mod() {
    if [[ "${TGI}" != "0" ]]; then
        tg "*Building Modules*"
    fi
    rgn || return 1
    echo -e "\n\e[1;93m[*] Building Modules! \e[0m"
    mkdir -p "${KDIR}"/out/modules
    make "${MAKE[@]}" modules_prepare
    make -j"$PROCS" "${MAKE[@]}" modules INSTALL_MOD_STRIP=1 INSTALL_MOD_PATH="${KDIR}"/out/modules
    make "${MAKE[@]}" modules_install INSTALL_MOD_STRIP=1 INSTALL_MOD_PATH="${KDIR}"/out/modules
    _repack_vendor_boot || return 1
}

# A function to build kernel headers
hdr() {
    if [[ "${TGI}" != "0" ]]; then
        tg "*Building Kernel Headers!*"
    fi
    rgn || return 1
    echo -e "\n\e[1;94m[*] Building Kernel Headers \e[0m"

    local arch
    arch="$(printf "%s\n" "${MAKE[@]}" | awk -F= '/^ARCH=/{print $2}')"

    local ver codename pkgname
    ver="$(grep -E '^(VERSION|PATCHLEVEL|SUBLEVEL)' Makefile | awk '{print $3}' | paste -sd.)"
    codename="${CODENAME}"
    pkgname="linux-headers-${ver}-${codename}.deb"

    local pkgdir="${KDIR}/deb-pkg"
    local hdrdir="${pkgdir}/usr/src/linux-headers-${ver}-${codename}"
    rm -rf "${pkgdir}"
    mkdir -p "${pkgdir}/DEBIAN"
    mkdir -p "${hdrdir}"

    # ------------------------------------------------------------------
    # Step 1: Set up ARM64 OpenSSL and libyaml headers/libraries
    # ------------------------------------------------------------------
    local SYSROOT="${KDIR}/arm64-sysroot"
    mkdir -p "${SYSROOT}"

    # --- OpenSSL ---
    local OPENSSL_DEV_PKG="libssl-dev_3.0.2-0ubuntu1_arm64.deb"
    local OPENSSL_URL="http://ports.ubuntu.com/pool/main/o/openssl/${OPENSSL_DEV_PKG}"
    local SSL_SENTINEL="${SYSROOT}/.openssl_ready"

    if [ ! -f "${SSL_SENTINEL}" ]; then
        echo -e "\n\e[1;93m[*] Setting up ARM64 OpenSSL in ${SYSROOT} ...\e[0m"
        pushd "${SYSROOT}" >/dev/null || exit 1
        if [ ! -f "${OPENSSL_DEV_PKG}" ]; then
            wget "${OPENSSL_URL}" || {
                echo -e "\e[1;31m[✗] Failed to download ${OPENSSL_DEV_PKG}\e[0m"
                exit 1
            }
        fi
        dpkg-deb -x "${OPENSSL_DEV_PKG}" .
        touch "${SSL_SENTINEL}"
        popd >/dev/null || exit 1
    fi

    # --- libyaml ---
    local YAML_DEV_PKG="libyaml-dev_0.2.5-2_arm64.deb"
    local YAML_URL="http://ports.ubuntu.com/pool/main/liby/libyaml/${YAML_DEV_PKG}"
    local YAML_SENTINEL="${SYSROOT}/.libyaml_ready"

    if [ ! -f "${YAML_SENTINEL}" ]; then
        echo -e "\n\e[1;93m[*] Setting up ARM64 libyaml-dev in ${SYSROOT} ...\e[0m"
        pushd "${SYSROOT}" >/dev/null || exit 1
        if [ ! -f "${YAML_DEV_PKG}" ]; then
            wget "${YAML_URL}" || {
                echo -e "\e[1;31m[✗] Failed to download ${YAML_DEV_PKG}\e[0m"
                exit 1
            }
        fi
        dpkg-deb -x "${YAML_DEV_PKG}" .
        touch "${YAML_SENTINEL}"
        popd >/dev/null || exit 1
    fi

    # Flags for host tools (OpenSSL + libyaml)
    local HOST_CFLAGS="-I${SYSROOT}/usr/include -I${SYSROOT}/usr/include/aarch64-linux-gnu"
    local HOST_LDFLAGS="-L${SYSROOT}/usr/lib/aarch64-linux-gnu"

    # ------------------------------------------------------------------
    # Step 2: Prepare the kernel build tree and cross‑compile host tools
    # ------------------------------------------------------------------

    echo -e "\n\e[1;93m[*] Running prepare + modules_prepare with out/ \e[0m"

    # Override HOSTCC, HOSTCXX to build scripts/ binaries for aarch64
    make O=out ARCH=arm64 \
         CROSS_COMPILE=aarch64-linux-gnu- \
         CC=aarch64-linux-gnu-gcc \
         LD=aarch64-linux-gnu-ld \
         AS=aarch64-linux-gnu-as \
         AR=aarch64-linux-gnu-ar \
         NM=aarch64-linux-gnu-nm \
         STRIP=aarch64-linux-gnu-strip \
         OBJCOPY=aarch64-linux-gnu-objcopy \
         OBJDUMP=aarch64-linux-gnu-objdump \
         HOSTCC="aarch64-linux-gnu-gcc -static ${HOST_CFLAGS} ${HOST_LDFLAGS}" \
         HOSTCXX="aarch64-linux-gnu-g++ -static" \
         HOSTLD=aarch64-linux-gnu-ld \
         olddefconfig prepare modules_prepare

    # ------------------------------------------------------------------
    # Step 3: Collect source-tree files
    # ------------------------------------------------------------------
    echo -e "\n\e[1;93m[*] Collecting source tree files \e[0m"
    (cd "${KDIR}" && find . \
        \( -name "Makefile*" -o -name "Kconfig*" -o -name "*.pl" \) \
        -not \( -path "./out/*" -o -path "./deb-pkg/*" -o -path "./.git/*" \) \
        -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}" && find scripts -name "*.sh" -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}" && find arch/*/include -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}" && find "arch/${arch}" \
        \( -name "module.lds" -o -name "Kbuild.platforms" -o -name "Platform" \) \
        -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}" && find include -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}" && find scripts -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    if [ -d "${KDIR}/security" ]; then
        (cd "${KDIR}" && find security -type f \
            | tar --no-recursion -T - -cf - \
        ) | tar -xf - -C "${hdrdir}"
    fi

    if [ -d "${KDIR}/tools" ]; then
        (cd "${KDIR}" && find tools -type f \
            | tar --no-recursion -T - -cf - \
        ) | tar -xf - -C "${hdrdir}"
    fi

    if [ -d "${KDIR}/techpack" ]; then
        (cd "${KDIR}" && find techpack \
            \( -name "Makefile*" -o -name "Kconfig*" \) \
            -type f \
            | tar --no-recursion -T - -cf - \
        ) | tar -xf - -C "${hdrdir}"
    fi

    # ------------------------------------------------------------------
    # Step 4: Collect build-tree (out/) generated files
    # ------------------------------------------------------------------
    echo -e "\n\e[1;93m[*] Collecting out/ (objtree) generated files \e[0m"
    (cd "${KDIR}/out" && find include -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    (cd "${KDIR}/out" && find "arch/${arch}/include" -type f \
        | tar --no-recursion -T - -cf - \
    ) | tar -xf - -C "${hdrdir}"

    if [ -d "${KDIR}/out/scripts" ]; then
        (cd "${KDIR}/out" && find scripts -type f \
            | tar --no-recursion -T - -cf - \
        ) | tar -xf - -C "${hdrdir}"
    fi

    touch "${hdrdir}/Module.symvers"
    if [ -f "${KDIR}/out/Module.symvers" ]; then
        cp "${KDIR}/out/Module.symvers" "${hdrdir}/Module.symvers"
    fi

    if [ -f "${KDIR}/out/.config" ]; then
        cp "${KDIR}/out/.config" "${hdrdir}/.config"
    fi

    if [ -f "${KDIR}/out/include/config/kernel.release" ]; then
        mkdir -p "${hdrdir}/include/config"
        cp "${KDIR}/out/include/config/kernel.release" \
           "${hdrdir}/include/config/kernel.release"
    fi

    # ------------------------------------------------------------------
    # Step 5: Remove all pre-compiled host binaries (*.o and *.cmd)
    # ------------------------------------------------------------------
    echo -e "\n\e[1;93m[*] Removing host-arch object files and cmd caches \e[0m"
    find "${hdrdir}" -type f \( -name "*.o" -o -name "*.cmd" \) -delete

    # ------------------------------------------------------------------
    # Step 6: Create symlink for arch/aarch64 -> arch/arm64
    # ------------------------------------------------------------------
    if [ ! -e "${hdrdir}/arch/arm64/aarch64" ]; then
        ln -sf "${hdrdir}/arch/${arch}" "${hdrdir}/arch/aarch64"
    fi

    # ------------------------------------------------------------------
    # Step 7: Generate DEBIAN maintainer scripts
    # ------------------------------------------------------------------
    cat > "${pkgdir}/DEBIAN/postinst" << POSTINST_EOF
#!/bin/sh
set -e
HEADERS_DIR="/usr/src/linux-headers-${ver}-${codename}"
KREL="\$(uname -r)"
MODULES_DIR="/lib/modules/\${KREL}"

echo "Kernel headers: creating build symlink ..."
mkdir -p "\${MODULES_DIR}"
ln -sf "\${HEADERS_DIR}" "\${MODULES_DIR}/build"
echo "Created symlink \${MODULES_DIR}/build -> \${HEADERS_DIR}"
exit 0
POSTINST_EOF
    chmod 755 "${pkgdir}/DEBIAN/postinst"

    cat > "${pkgdir}/DEBIAN/prerm" << PRERM_EOF
#!/bin/sh
set -e
HEADERS_DIR="/usr/src/linux-headers-${ver}-${codename}"
KREL="\$(uname -r)"
LINK="/lib/modules/\${KREL}"

if [ -d "\${LINK}" ]; then
    rm -rf "\${LINK}"
    echo "Removed symlink \${LINK}"
fi

if [ -d "\${HEADERS_DIR}" ]; then
    rm -rf "\${HEADERS_DIR}"
    echo "Removed headers directory \${HEADERS_DIR}"
fi
exit 0
PRERM_EOF
    chmod 755 "${pkgdir}/DEBIAN/prerm"

    cat > "${pkgdir}/DEBIAN/control" << CONTROL_EOF
Package: linux-headers-${ver}-${codename}
Version: ${ver}
Architecture: ${arch}
Maintainer: ${BUILDER}
Description: Full kernel headers for ${ver} (${codename})
 This package provides the complete set of kernel headers required
 for building out-of-tree kernel modules against arm/arm64 devices.
CONTROL_EOF

    # ------------------------------------------------------------------
    # Step 8: Build the .deb package
    # ------------------------------------------------------------------
    echo -e "\n\e[1;93m[*] Building .deb package \e[0m"
    fakeroot dpkg-deb --build "${pkgdir}" "${KDIR}/${pkgname}"

    echo -e "\n\e[1;32m[✓] Kernel Headers built: ${pkgname} \e[0m"
    if [[ "${HEADERS}" == "1" && "${TGI}" != "0" ]]; then
        tgs linux-headers-*.deb "*#${kver} ${KBUILD_COMPILER_STRING}*"
    fi
} 

# A function to build an AnyKernel3 zip.
mkzip() {
    if [[ "${TGI}" != "0" ]]; then
        tg "*Building zip!*"
    fi
    if [[ "$CODENAME" == m52xq && -z "${ANYKERNEL_BRANCH:-}" ]]; then
        echo "Set ANYKERNEL_BRANCH to a recovery template verified for m52xq." >&2
        return 1
    fi
    local template_branch="${ANYKERNEL_BRANCH:-$CODENAME}"
    if [ ! -d "${KDIR}/anykernel3/" ]; then
        git clone --depth=1 "${ANYKERNEL_URL:-https://github.com/MrR0b0X/anykernel3}" -b "$template_branch" anykernel3 || return 1
    elif [[ "$(git -C "${KDIR}/anykernel3" branch --show-current)" != "$template_branch" ]]; then
        echo "anykernel3 must use the $template_branch branch for $CODENAME." >&2
        return 1
    fi

    echo -e "\n\e[1;93m[*] Building zip! \e[0m"
    # If modules were not built this run, still repack vendor_boot (DTB + fstab, no new .ko files).
    if [[ "${BUILD_MODULES}" != "1" ]]; then
        echo -e "\n\e[1;93m[*] Repacking vendor_boot without modules (pass 'mod' to include modules)! \e[0m"
        _repack_vendor_boot || return 1
    fi
    mv "${KDIR}"/out/arch/arm64/boot/Image "${KDIR}"/anykernel3
    mv "${KDIR}"/out/arch/arm64/boot/dtbo.img "${KDIR}"/anykernel3
    if [ -f "${KDIR}/out/arch/arm64/boot/vendor_boot.img" ]; then
        cp "${KDIR}/out/arch/arm64/boot/vendor_boot.img" "${KDIR}/anykernel3"
    fi
    cd "${KDIR}"/anykernel3 || exit 1
    zip -r9 "$zipn".zip . -x ".git*" -x "README.md" -x "LICENSE" -x "*.zip"
    echo -e "\n\e[1;32m[✓] Built zip! \e[0m"
    if [[ "${TGI}" != "0" ]]; then
        tgs "${zipn}.zip" "*#${kver} ${KBUILD_COMPILER_STRING}*"
    fi
}

# A function to build specific objects.
obj() {
    rgn || return 1
    echo -e "\n\e[1;93m[*] Building ${1}! \e[0m"
    time make -j"$PROCS" "${MAKE[@]}" "$1"
    echo -e "\n\e[1;32m[✓] Built ${1}! \e[0m"
}

# A function to uprev localversion in defconfig.
upr() {
    echo -e "\n\e[1;93m[*] Bumping localversion to -MrR0b0X-${1}! \e[0m"
    "${KDIR}"/scripts/config --file "${KDIR}"/arch/arm64/configs/$CONFIG --set-str CONFIG_LOCALVERSION "-MrR0b0X-${1}"
    rgn
    if [ "${ci}" != 1 ]; then
        git add arch/arm64/configs/$CONFIG
        git commit -S -s -m "nethunter_defconfig: Bump to \`${1}\`"
    fi
    echo -e "\n\e[1;32m[✓] Bumped localversion to -MrR0b0X-${1}! \e[0m"
}

# A function to showcase the options provided for args-based usage.
helpmenu() {
    echo -e "\n\e[1m
usage: kver=<version number> zipn=<zip name> $0 <arg>
example: $0 --kver=69 --zipn=Kernel-Beta mcfg
example: $0 --kver=420 --zipn=Kernel-Beta mcfg img
example: $0 --kver=69420 --zipn=Kernel-Beta mcfg img hdr mkzip
example: $0 --kver=1 --zipn=Kernel-Beta --obj=drivers/android/binder.o
example: $0 --kver=2 --zipn=Kernel-Beta --obj=kernel/sched/
example: $0 --kver=3 --zipn=Kernel-Beta--upr=r16
	 mcfg   Runs make menuconfig
	 img    Builds Kernel
	 dtb    Builds dtb(o).img
	 mod    Builds out-of-tree modules
	 hdr    Builds kernel headers
	 mkzip  Builds anykernel3 zip
	 --obj  Builds specific driver/subsystem
	 rgn    Regenerates defconfig
	 --upr  Uprevs kernel version in defconfig
	 --kver kernel buildversion
	 --zipn zip name
\e[0m"
}

# A function to setup menu-based usage.
ndialog() {
    HEIGHT=16
    WIDTH=40
    CHOICE_HEIGHT=30
    BACKTITLE="Yet Another Kernel Builder"
    TITLE="YAKB v1.0"
    MENU="Choose one of the following options: "
    OPTIONS=(1 "Build kernel"
        2 "Build DTBs"
        3 "Build modules"
	4 "Build kernel headers"
        5 "Open menuconfig"
        6 "Regenerate defconfig"
        7 "Uprev localversion"
        8 "Build AnyKernel3 zip"
        9 "Build a specific object"
        10 "Clean"
        11 "Exit"
    )
    CHOICE=$(dialog --clear \
        --backtitle "$BACKTITLE" \
        --title "$TITLE" \
        --menu "$MENU" \
        $HEIGHT $WIDTH $CHOICE_HEIGHT \
        "${OPTIONS[@]}" \`
        2>&1 >/dev/tty)
    clear
    case "$CHOICE" in
    1)
        clear
        img
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    2)
        clear
        dtb
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    3)
        clear
        mod
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
	fi
	;;
    4)
        clear
        hdr
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    5)
        clear
        mcfg
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    6)
        clear
        rgn
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    7)
        dialog --inputbox --stdout "Enter version number: " 15 50 | tee .t
        ver=$(cat .t)
        clear
        upr "$ver"
        rm .t
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    8)
        mkzip
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    9)
        dialog --inputbox --stdout "Enter object path: " 15 50 | tee .f
        ob=$(cat .f)
        if [ -z "$ob" ]; then
            dialog --inputbox --stdout "Enter object path: " 15 50 | tee .f
        fi
        clear
        obj "$ob"
        rm .f
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    10)
        clear
        clean
        img
        echo -ne "\e[1mPress enter to continue or 0 to exit! \e[0m"
        read -r a1
        if [ "$a1" == "0" ]; then
            exit 0
        else
            clear
            ndialog
        fi
        ;;
    11)
        echo -e "\n\e[1m Exiting YAKB...\e[0m"
        sleep 3
        exit 0
        ;;
    esac
}

if [ "${ci}" == 1 ]; then
    upr "${version}"
fi

if [[ -z $* ]]; then
    ndialog
fi

for arg in "$@"; do
    case "${arg}" in
    "mcfg")
        mcfg
        ;;
    "img")
        img || exit 1
        ;;
    "dtb")
        dtb || exit 1
        ;;
    "mod")
        mod || exit 1
        ;;
    "hdr")
	hdr || exit 1
	;;
    "mkzip")
        mkzip || exit 1
        ;;
    "--obj="*)
        object="${arg#*=}"
        if [[ -z "$object" ]]; then
            echo "Use --obj=filename.o"
            exit 1
        else
            obj "$object" || exit 1
        fi
        ;;
    "rgn")
        rgn || exit 1
        ;;
    "--upr="*)
        vers="${arg#*=}"
        if [[ -z "$vers" ]]; then
            echo "Use --upr=version"
            exit 1
        else
            upr "$vers"
        fi
        ;;
    "clean")
        clean
        ;;
    "help")
        helpmenu
        exit 1
        ;;
    *)
        helpmenu
        exit 1
        ;;
    esac
done

