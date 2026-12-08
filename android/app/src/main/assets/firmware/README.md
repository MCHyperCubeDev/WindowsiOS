# Bundled AArch64 UEFI

`QEMU_EFI.fd` is a 3 MiB ArmVirtQemu firmware built from Debian's
EDK2 `2025.02-8+deb13u1` source. The bundled build uses RAMFB as its sole
firmware GOP. VirtIO GPU takes over that display when the guest driver starts
presenting frames.

- Mirror: https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main/e/edk2/
- Bundled firmware SHA256: `8c6f15e4ebdb0424abde3fb48ab40b80470c776b6ca4df244aa3bfdee16e8958`
- Build script: `scripts/build_android_uefi.sh`
- Display patch: `patches/edk2-armvirt-ramfb-console.patch`
- Host clock patch: `patches/edk2-pl031-host-time.patch`
- Upstream: https://github.com/tianocore/edk2
- Debian source: https://sources.debian.org/src/edk2/2025.02-8%2Bdeb13u1/

The complete Debian copyright/license notices are in `copyright.txt`, included
alongside the firmware in the APK. The main EDK2 license is BSD-2-Clause-Patent;
the notices also cover the package's third-party components. The firmware is
not represented as a Microsoft Secure Boot certified configuration.

To rebuild, extract the Debian source archives so that `edk2-2025.02` and `debian`
are side by side, then pass their parent directory to the build script in WSL or
Linux. The firmware is generated at `edk2-2025.02/Build/ArmVirtQemu-AARCH64/RELEASE_GCC5/FV/QEMU_EFI.fd`.
The APK build verifies the bundled binary hash and requires the notices.

The app seeds `code.fd` on first launch. It also replaces the exact prior bundled
image when the VM is stopped and there are no live checkpoints. Imported firmware
with a different hash is preserved. The disk-free test uses `uefi-vars.fd`,
separate from Windows `vars.fd`.

On the WindowsiOS PL031 host-time extension, GetTime follows the phone's UTC
clock and current local timezone, including daylight-saving changes. Saved
firmware timezone settings do not override the host. Standard PL031 devices
without this extension retain their original behavior.

Existing VMs using the previous `f5971781...` firmware must import the new
`QEMU_EFI-host-time.fd` through "更换 UEFI 固件" after a normal guest shutdown.
Updating the APK alone does not replace that existing `code.fd`.
