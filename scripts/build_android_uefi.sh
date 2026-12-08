#!/usr/bin/env bash
# Run from WSL/Linux with the verified Debian source archives extracted side by side.
set -eo pipefail
project=$(cd "$(dirname "$0")/.." && pwd)
work=${1:?Pass the directory containing edk2-2025.02 and debian}
cd "$work"
work=$PWD
cd edk2-2025.02

if [ ! -e .android-ramfb-patched ]; then
    while read -r name; do
        patch -s -p1 -i "$work/debian/patches/$name"
    done < "$work/debian/patches/series"
    GIT_CEILING_DIRECTORIES="$work" git apply --ignore-space-change "$project/patches/edk2-armvirt-ramfb-console.patch"
    touch .android-ramfb-patched
fi
if ! grep -q HostTimeZone ArmPlatformPkg/Library/PL031RealTimeClockLib/PL031RealTimeClockLib.c; then
    GIT_CEILING_DIRECTORIES="$work" git apply --ignore-space-change "$project/patches/edk2-pl031-host-time.patch"
fi
platform_dir=ArmVirtPkg
if grep -q VirtioGpuDxe "$platform_dir/ArmVirtQemu.dsc" "$platform_dir/ArmVirtQemuFvMain.fdf.inc"; then
    GIT_CEILING_DIRECTORIES="$work" git apply --ignore-space-change "$project/patches/edk2-armvirt-ramfb-console.patch"
fi
! grep -q VirtioGpuDxe "$platform_dir/ArmVirtQemu.dsc" "$platform_dir/ArmVirtQemuFvMain.fdf.inc" || exit 1
grep -q 0x57494f53 OvmfPkg/QemuRamfbDxe/QemuRamfb.c || exit 1

export GCC5_AARCH64_PREFIX=aarch64-linux-gnu-
export PYTHON3_ENABLE=TRUE SOURCE_DATE_EPOCH=1767514509
set --
source edksetup.sh
make -C BaseTools ARCH=X64 EXTRA_OPTFLAGS=-Wno-error=discarded-qualifiers -j"${JOBS:-12}"
aarch64-linux-gnu-gcc -c -fpic BaseTools/Bin/GccLto/liblto-aarch64.s -o BaseTools/Bin/GccLto/liblto-aarch64.a
build -n "${JOBS:-12}" -a AARCH64 -t GCC5 -p ArmVirtPkg/ArmVirtQemu.dsc -b RELEASE \
    -DCC_MEASUREMENT_ENABLE=TRUE -DNETWORK_HTTP_BOOT_ENABLE=TRUE \
    -DNETWORK_IP6_ENABLE=TRUE -DNETWORK_TLS_ENABLE \
    --pcd PcdUninstallMemAttrProtocol=TRUE
