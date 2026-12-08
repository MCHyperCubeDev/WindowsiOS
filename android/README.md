# Android ARM64 bring-up

## Source-only checkout and build inputs

This branch contains the Android app, native engine, required shared changes,
tests and build sources. It does not include an APK, Windows images, signing
keys, toolchain caches or prebuilt firmware/driver media.

- Supply the Android SDK, NDK, Gradle 8.13, JDK, CMake and Ninja required by
  [the Android build script](../scripts/build_android.ps1). Building the ARM64 guest
  agent also needs the Windows SDK and MSVC toolchain noted in its build script.
- Set the environment variable MIUIX_SOURCE (or the Gradle property miuixSource)
  to a compatible [Miuix source checkout](https://github.com/compose-miuix-ui/miuix)
  containing miuix-core, miuix-shapes and miuix-ui. The compatible local setup
  used revision eea956d960ce551b401a8c20c73ee65f1f0357f6.
- Rebuild or supply the firmware and driver media matching the documented
  hashes: [UEFI firmware](app/src/main/assets/firmware/README.md) and
  [ARM64 VirtIO media](app/src/main/assets/drivers/README.md). Put these files
  in those asset directories locally; the build validates their hashes.
- Prepare the GPU dependencies with the existing Android GPU build scripts and
  provide your own Windows ARM64 installation media.

These prerequisites must be available before attempting a full APK build.



## Export app-private disks before migration

Home **磁盘与引导 → 导出磁盘与引导文件** lists the current `windows.img`,
optional `vars.fd`, `code.fd`, and imported `installer.iso`. Select one and use
Android's Create Document picker to save a copy in Downloads, external storage,
or another location outside the app's private directory. Repeat for NVRAM and
firmware to preserve custom UEFI boot settings. Existing app-private files remain
unchanged; this feature does not switch the VM's storage location.

Shut Windows down normally and exit the VM first. A saved pause must be resumed
and shut down before export. Transfers hold the same disk lock as VM startup,
imports, resizing, and snapshots, and block export while transaction recovery is
pending. Files stream in 1 MiB chunks without an intermediate app-private copy;
the page displays byte/percentage progress and stays awake. An Android ViewModel
keeps the transfer and its result across Activity recreation (for example, theme
changes). Back offers cancel, with destination descriptor closure off the UI thread.
Failed or cancelled exports attempt to remove the incomplete destination, with a
manual-cleanup notice if the provider does not support deletion. Keep the page
open; process termination can leave an incomplete destination that needs deletion.

The result is a full-size RAW image, including sparse/zero-filled regions. Reserve
space for its **logical capacity**, not just the source's allocated bytes, and use
a destination that supports files larger than 4 GiB (not FAT32). Check that the
exported file exists and its size matches before upgrading or removing app data.
RAM, pause checkpoints, and snapshots are not part of the exported disk image.
`DiskImagesTest` covers byte-for-byte streaming, progress, cancellation, failed
writes, and incomplete/changing sources.

## Keyboard, displays and playback (0.10)

The VM's **键盘** button opens an in-app ANSI button keyboard using the keycap
colors, Windows logo, width ratios and stacked arrows from the iOS laptop deck.
Ctrl/Alt/Shift/Win stay held until tapped again. **释放全部** clears held keys;
hiding the keyboard, leaving the window and pausing also release input. Caps
indicators follow the USB keyboard LED report from Windows. The compact deck can
scroll when the screen cannot fit its keys.

The VirtIO GPU now advertises two monitor outputs, with independent 2D and blob
scanouts. A Material TabLayout above the viewport lists active outputs. Switching
tabs selects the presenter without restarting the VM. The keyboard keeps its
state. These are real scanouts; diagnostic textures and the boot framebuffer do
not create extra monitor tabs.

After the viewport settles (350 ms), the host publishes its aspect-matched
preferred resolution through EDID and the VirtIO display-change event. Rotation
and keyboard visibility change the requested mode. The request preserves aspect
ratio, aligns pixel dimensions, and limits the longest edge to 2560 pixels. The
Windows display driver and its resolution agent must apply the mode; installing
only the SYS without its service may leave Windows at its old resolution. Until
the guest changes modes, the presenter keeps the full image visible with letterboxing.

An AAudio playback backend now drains the existing Intel HDA stereo PCM ring.
It supports the advertised 44.1/48 kHz S16LE stereo output, Windows channel gains
and mute, Android media volume, audio focus and output-disconnection recovery.
Pause stops the stream and discards stale audio. No microphone capture was added.
The previous keep-alive-only silent AudioTrack is no longer started.

`sh scripts/test_host_io.sh` runs GPU, keyboard-release, HDA DMA/channel and
checkpoint-trailer protocol tests on a Linux host. RAM and interrupts are stubbed;
these tests do not emulate Windows or exercise Android's audio hardware. The
Android core test executable includes the input/audio tests as well. Build-time
checks do not establish live Windows driver compatibility, secondary-screen touch
mapping, audible playback, automatic mode selection or visual acceptance.


## System snapshots (0.8)

Home **系统快照** creates named, reusable offline recovery points containing the
entire RAW `windows.img`, `code.fd`, and optional `vars.fd`. Shut Windows down
normally and leave the VM before creating or restoring. This release saves
persistent system state only: RAM, CPU, device/GPU state and mounted ISOs are
not included. Restore requires booting Windows again; open windows are not resumed.

Each copy uses the existing sparse image copier. SHA-256, sizes and a versioned
manifest protect restores. Preparation uses additional free storage, validates
all copied files, and does not touch the current system until complete. A journal,
atomic renames and directory fsync protect replacement of disk, firmware and
NVRAM together. Interrupted replacement is rolled back when the snapshot page
reopens. Until recovery, native VM startup, disk browsing and imports refuse access.
Successful restores retain the snapshot, while deletion removes only the selected
snapshot. Displayed sizes are logical bytes; sparse allocation varies by filesystem.

All operations hold the existing `windows.img.lock`, including UEFI-only runs.
The standard build runs `SystemSnapshotsTest` covering integrity failures, failed
copies and simulated interruption at each durable restore boundary.

## Offline disk browser (0.7)

On the home screen, **浏览硬盘** opens `vm/windows.img` without starting
Windows. It lists GPT partitions with 512/4096-byte sectors, MBR primary/logical
partitions, and supported unpartitioned volumes. Reserved and unsupported
partitions remain visible. Browse NTFS, FAT12/16/32 and exFAT folders, including
hidden files; tap a file to export it through Android's document picker.
`Windows/Minidump` and `Windows/MEMORY.DMP` can be retrieved this way when
present. BitLocker and EFS decryption are not provided.

The browser starts read-only. **启用读写** enables importing a phone document
into the current folder, creating folders, renaming, and deleting files or empty
folders. Long-press a folder for its actions. Imports use a temporary guest file
and rename it after the copy completes; existing names are refused rather than
overwritten. Large files stream in 1 MiB chunks. Native NTFS-3G and FatFs perform
filesystem operations directly inside bounded image-file partitions, without a
kernel mount or root. No guest agent or network connection is required.

The top-right **容量与分区** menu provides:

- **扩容硬盘**: enter the new total RAW capacity in GiB. This enlarges the
  image and relocates/updates both GPT copies and the protective MBR. It does
  not automatically change any filesystem capacity or reserve physical space.
- **调整当前分区大小**: open an NTFS partition first, then enter its new total
  capacity in MiB. NTFS can shrink or grow within the following contiguous free
  space. The app does not move another partition. GPT and MBR primary partitions
  are supported; resizing FAT/exFAT, logical MBR partitions, and unpartitioned
  volumes is not implemented.
- NTFS resize first runs a read-only `ntfsresize` preflight, then creates a full
  sparse-preserving `windows.img.before-resize` backup. Insufficient backup space
  aborts before changing the source. An existing backup must be restored or
  explicitly deleted before another resize.
- A failed resize attempts automatic rollback. An interrupted transaction leaves
  `windows.img.resize-pending`; VM startup is blocked until the browser restores
  the backup. The helper inherits the image lock even if the app process exits.
  A successful resize keeps the backup and schedules Windows disk checking.
  **恢复调整前备份** replaces the entire disk with that snapshot; subsequent
  guest changes would be lost. **删除调整前备份** releases its storage.

The browser, imports, blank-disk creation and the VM use the same nonblocking
sidecar file lock. A VM cannot run concurrently with browsing or file changes.
NTFS writes/resizing refuse unsafe hibernation, dirty state and journal errors;
read-only forensic access remains available. Normal Windows shutdown and a
completed disk check are required before further writes after resizing.

The normal Android build runs `DiskBrowserTest` for GPT CRCs, 512/4096 sectors,
MBR, growth, filesystem boundaries, boot-sector backups and transaction rollback.
Additional Linux/WSL native checks use real formatted test volumes:

```sh
cmake -S tests/offline_disk -B build/android/offline-host
cmake --build build/android/offline-host -j4
build/android/offline-host/test_disk_files test-ntfs.img test-container.img
python3 tests/test_ntfs_resize.py --volume test-ntfs.img \
  --files build/android/offline-host/disk_file_tool \
  --resizer build/android/offline-host/libntfsresize.so
```

Use disposable volumes formatted with `mkntfs`, `mkfs.fat` or `mkfs.exfat`,
never an existing user disk, for these native test commands. They write only
the supplied output container/temporary copies. Upstream versions, license
notices and Android configuration are under `android/third_party/ntfs-3g`,
`android/third_party/fatfs`, `android/native` and APK `assets/disk`.

## 0.5 boot diagnosis (2026-11-17)

Device sampling found 98% of CPU cycles in a three-instruction translated
self-loop. The guest was in its EL1 synchronous exception vector at
`0x40aafa00`, with `ELR_EL1=0x40aaf19c`, `ESR_EL1=0x02000000` and instruction
`SMC #0` (`0xd4000003`), probing function `0xc3000001`. This is a compatibility
failure, not evidence that a larger JIT or more RAM would accelerate that boot.

The Android host now opts into an unsupported secure-monitor stub: EL1 `SMC #0`
returns -1 without claiming any secure service exists. EL0 and nonzero-immediate
SMCs still trap; HVC-based PSCI is unchanged. Other hosts retain their previous
behavior. The native test covers the stub enabled/disabled, both exception
levels, unknown and PSCI function numbers, HVC, register preservation and traps.

After building, automate a safe update and a timed boot capture with:

```powershell
powershell -ExecutionPolicy Bypass -File scripts/test_android_boot.ps1 -SelfTest
powershell -ExecutionPolicy Bypass -File scripts/test_android_boot.ps1 -StopRunning -Install
```

The script requires the running VM to be foreground, uses the stop confirmation,
and verifies the native disk-save message before updating. It never force-stops,
clears data, replaces images or disables disk flushes. The VM Stop action is not
a Windows shutdown; unsaved guest work can still be lost. The installer script
also refuses to update over a running VM.

Boot evidence contains a continuous recording, timestamped screenshots, CPU and
memory samples, serial and native logs. Timing starts before the Start tap, not
at first logo. `REVIEW_REQUIRED` is not PASS: inspect the video for an actual
Windows spinner within 120 seconds. Static logos and arbitrary frame changes
do not qualify. The guest remains running after capture.

On the connected SM8650 device, version 0.5 passed all 58 native checks.
The timed run used four vCPUs, 3328 MiB RAM and 192 MiB JIT. The 30-second
screenshot shows a Windows loading arc; consecutive video frames around
27-32 seconds show it rotating, and the installer UI appears before 120 seconds.
This passes the spinner deadline, not a complete Windows installation or desktop
acceptance. Evidence is under `build/android/boot-20261117-131350`.
Windows PE `diskpart` also lists the 20 GiB primary disk and the 2522 MiB
installer device; it lists no mounted volumes. No partitioning or formatting
was performed during diagnosis. The installer media/driver prompt remains
separate from the boot-deadline result.

## 0.4 execution changes (2026-11-17)

On 19.2 MHz and 24 MHz ARM generic timers, counter reads now use native
`CNTVCT_EL0` in translated code rather than saving the guest registers and
calling a C helper. The 19.2 MHz path scales exactly to the guest's 24 MHz
timebase; host timer polling and the virtual PMU use the same source.
Virtual reads subtract `CNTVOFF`, and EL0 access gates still trap when disabled,
including reads discarded to XZR. Other frequencies retain the previous
`clock_gettime` helper path.

The Android core builds with `-O3` and ThinLTO. vCPU threads request foreground
nice priority (-2) in addition to the existing performance-core affinity;
Android may reject that request. These changes do not disable guest barriers,
TLB invalidation or disk flushes. Windows engine diagnostics now go to
`vm-debug.log`; UEFI tests retain `uefi-debug.log`.

The native self-test includes all timer variants, PMU, virtual offsets, EL0
permissions, stolen registers and helper-call counts for both native frequencies
and fallback. It also prints a paired 100000-iteration helper/native counter-loop
benchmark. Local ARM64 instruction emulation passed 1320 generated-code cases;
this also caught and fixed the prototype's missing x15 counter-result writeback.
That check substitutes the raw hardware counter and is not a device benchmark.
A build is not proof of Windows boot success or a whole-VM speedup; the new
native runtime tests and benchmark still require a connected device.

This is an experimental Android host for the existing ARM64-to-ARM64 translator.
The first device target is Snapdragon 8 Gen 3. It accepts 4–8 virtual CPUs
when those cores are online and reuses the existing Windows-compatible virtual
board, UEFI, NVMe and USB HID devices.
The initial bring-up omitted networking, audio, OAuth, foldable UI and guest warm
reboot. Later sections and release notes describe the implemented host paths. There is no claim of Windows boot success until a real device
has passed the core tests and produced a guest desktop.

## Local Windows build

Run from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_android.ps1 -CheckOnly
powershell -ExecutionPolicy Bypass -File scripts\build_android.ps1
```

The native toolchain and Gradle distribution are supplied locally. The Material
3 UI uses Gradle 8.9, Android Gradle Plugin 8.7.3 and Material Components 1.13.0;
the first build resolves their dependencies from Aliyun's Google/Central mirrors.
Subsequent builds reuse the cache. Java 17, CMake 3.22+ and Ninja must be
available. It uses the installed JDK for reading/execution; temporary files,
Java's user home, signing keys, Android configuration and build products are
redirected into this repository on G:.

Install these packages into `.cache/android/sdk`, or put their original Windows
ZIP archives in `.cache/android/downloads` for the script to extract:

- Android NDK r27c, revision `27.2.12479018`, or r30
- Android SDK Platform 35 or newer
- Android SDK Build-Tools 35.0.0 or newer
- Android SDK Platform-Tools, for wireless ADB
- Android command-line tools, optional if using the ZIP packages directly
- Gradle 8.9 binary distribution, `gradle-8.9-bin.zip`

The default layout is:

```text
.cache/android/sdk/
  ndk/27.2.12479018/build/cmake/android.toolchain.cmake
  platforms/android-35/android.jar
  build-tools/35.0.0/aapt2.exe
  platform-tools/adb.exe
  cmdline-tools/latest/bin/sdkmanager.bat
```

`-SdkRoot` and `-NdkRoot` accept an already installed toolchain. To keep all new
files off C:, point them at G: as well. Gradle is extracted under
`.cache/android/gradle-8.9`, dependency caches use `.cache/android/gradle-user`,
and the Gradle project outputs are under `build/android`. No cloud build is used.
An `android-ndk-r30-windows.zip` in the downloads directory is extracted to
`.cache/android/sdk/ndk/r30` and selected automatically. For an already extracted
package, pass `-NdkRoot` pointing at the directory containing `source.properties`.
Outputs are `build/android/windows-arm64-debug.apk` and
`build/android/native/android_core_test`. Native ELF segments and APK library
entries are aligned for 16 KiB pages; 4 KiB/16 KiB runtime behavior must still be
tested on a corresponding device.

## Verified bring-up (2026-11-16)

- Full local build passed with NDK r30 (`30.0.16248370`), JDK 17 and SDK 36.
- APK signature and 16 KiB library alignment checks passed.
- Wireless ADB installed and launched the APK on model `23117RK66C`, SoC
  `SM8650`, Android 16/API 36, with 4 KiB host pages. The import screen rendered.
- All eleven native shell self-test checks passed, including generated-code
  execution, cache synchronization, translation, guest `x18`, TLS, timers, the SB
  capability and guest `x16`/`x17` preservation through shared-library helpers.
- The original static-only test missed ELF PLT clobbering of guest `x16`/`x17`.
  The test now links the same shared library as the APK. The new register check
  failed before hiding the assembly entry points and passed after the fix.
- Four-vCPU execution, the 2 GiB JIT address range, memory budgeting and Guest RAM
  prefaulting have native self-tests. Full Windows performance remains unverified.
- Installed-app JIT executed the bundled firmware and produced its serial banner.
  The initial build then hit an early data abort; reaching the UEFI menu after
  the shared-library fix still needs a fresh device run.
- Windows boot and 16 KiB device runtime remain unverified. No Windows disk is
  included or attached by the UEFI test.

## Wireless device testing

On Android 11+, enable Developer options / Wireless debugging and open
"Pair device with pairing code". Pairing and connection use different ports.
Keep the pairing dialog open while entering its six-digit code at the ADB prompt.

```powershell
powershell -ExecutionPolicy Bypass -File scripts\test_android_device.ps1 `
  -PairAddress 192.168.1.10:37001 -ConnectAddress 192.168.1.10:40001
powershell -ExecutionPolicy Bypass -File scripts\test_android_device.ps1 `
  -Serial 192.168.1.10:40001 -RunCoreTest -Install
```

Use the addresses actually shown on the phone. With an already paired device,
only `-ConnectAddress` is needed. The script sets ADB's home before starting it
and uses a separate server port, `5038`, so new host keys and logs belong under
`.cache/android`. Use `-AdbPort` to select another server port. Other existing
ADB sessions are left running.

The native self-test executes generated ARM64 code through the RX alias, updates
that code and checks cache synchronization, then runs translated arithmetic,
guest `x18`, virtual TLS and timer reads. It also checks that a helper call in
`libwindowsandroid.so` preserves guest `x16`/`x17`; the script pushes both the
test executable and this library. This distinguishes core execution from
APK installation and from Windows boot. Results, device properties, page size,
memory, app logs and an installation screenshot go under `build/android/device-*`.
The shell test process has different SELinux constraints from an installed app:
a passing shell JIT test does not prove app-process executable mappings work.

To test the Android GPU path before booting Windows, add `-RunGpuTest`:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\test_android_device.ps1 `
  -Serial 192.168.1.10:40001 -RunGpuTest
```

This loads the packaged Virgl and Neptune libraries, checks the Neptune ABI,
calls the Neptune renderer initialization/capset/context path, creates a
hardware D3D11 feature-level 11_0 device, exports and opens a linear shared
texture, and checks GPU clear pixels through staging and dma-buf CPU readback.
It also calls `D3D12CreateDevice`, submits an empty command list and waits for
its D3D12 fence. Shared-texture import creation does not establish synchronization
between two devices. The result is saved as
`gpu-test.txt` under the reported evidence directory.

## VM files and use

The Android UI uses Chinese labels, actual Material 3 buttons/cards/text fields
and dialogs, and follows the system's light/dark theme.

Launch **Windows ARM64** and choose **启动 UEFI 测试** to test
the bundled EDK2 firmware without a Windows image. The app installs the firmware
only when `code.fd` is absent, preserving custom imports. This test does not
attach an existing disk or ISO and uses separate `uefi-vars.fd` NVRAM. Serial
output goes to `uefi-serial.log` in the VM directory and the `WindowsUEFI` logcat
tag. Firmware provenance, hashes and complete license notices are bundled under
`assets/firmware` in the APK.

For Windows, import an existing Windows ARM64 **raw** disk, enter the guest
RAM capacity and start. Android requires at least four vCPUs. Guest RAM is
requested exactly as entered, without a free-memory budget check or automatic
downshift. The JIT cache setting accepts any integer from 256 to 2048 MiB and
defaults to 512 MiB. The app allocates the requested size and reports allocation failures.

Guest RAM uses a shared `memfd` mapping. Page-sized writes prefault it before
the guest starts; cancellation is checked, but low available-memory thresholds
do not stop prefaulting. Under excessive pressure Android can terminate the VM.
No guest-RAM backing file is written to phone storage. vCPU threads prefer the
highest-capacity cores allowed by the system for the requested vCPU count when `cpu_capacity` is readable,
otherwise normal Android scheduling remains in use. The running status and
`WindowsARM64` log show actual RAM/JIT sizes.

A custom AArch64 EDK2 `ArmVirtQemu` firmware can replace
the bundled copy through **更换 UEFI 固件**. An
installer ISO and matching NVRAM can also be imported. The UI copies imports
into its own VM directory and preserves original files. The app edits its
imported primary disk and NVRAM while Windows runs.

Raw images only: unpack `.hvsparse` and convert QCOW2/VHDX/VMDK on a host first.
Windows images are not bundled. Windows ARM64 guests can use
Prism where the guest OS supports it; this is not an x86 hardware emulator.

**新建空白磁盘** accepts a custom positive integer capacity in GiB (default 64),
without fixed capacity presets. It creates an unpartitioned, zero-filled RAW
`windows.img` and refuses to replace an existing system disk. Capacity parsing
rejects invalid input and integer overflow. File creation runs off the UI thread,
stages the image and cleans up staging on failure. The logical size does not
reserve all future storage; installation and guest writes still need sufficient
free phone storage. A blank disk does not contain Windows.

Imported ISO files are attached read-only as the installer USB CD-ROM. The
runtime driver button adds the ARM64 `virtio-win` image as a second USB CD-ROM.
Automatic boot from an unmodified Windows ISO has not been verified; the
original provisioning path uses a GPT installer disk.
The disk-free UEFI test deliberately attaches neither the system disk nor ISO.

The VM includes a user-mode VirtIO-Net NAT backend. Windows receives DHCP
address `10.0.2.15`, gateway `10.0.2.2`, and DNS `10.0.2.3`; it does not require
root, VPN/TUN permission, or a host-side network adapter. Android's `INTERNET`
permission is used only for the app's own NAT sockets. The Windows ARM64
VirtIO-Net driver must still be installed from the driver ISO before networking
can work.

The VM runs in a dedicated `:vm` process. Leaving its screen stops the CPU and
flushes the primary disk. Use **系统关机** to let Windows close safely; **停止运行**
can lose unsaved guest work. Reopen the VM to restart it. Touch provides an
absolute USB pointer; an external keyboard/mouse and the basic onscreen keys
provide input. The display thread targets 120 Hz. Basic-display RAMFB frames
are compared row by row on the CPU: unchanged frames skip submission, and
changed frames upload only the span of modified rows through GLES. The cache
uses four bytes per guest pixel and is discarded on scanout or Surface changes.
This does not require a Windows 3D driver. If EGL is unavailable, the CPU
presenter uses ARM64 SIMD conversion for BGRX/BGRA, RGBX/RGBA and RGB10A2.
120 Hz polling is not a claim that Windows produces 120 distinct frames per
second; idle frames intentionally increase the skipped-frame counter.
The Android host exposes a VirtIO GPU `1af4:1050` device. Without the optional
`libvirglrenderer.so` ARM64 backend it stays in the standard 2D scanout mode.
When that library is packaged beside the native library, the host negotiates
`VIRTIO_GPU_F_VIRGL`, `VIRTIO_GPU_F_RESOURCE_BLOB`, and
`VIRTIO_GPU_F_CONTEXT_INIT`, exposes the host-visible shared-memory BAR, and
routes Neptune capset 7, blob mapping, contexts, transfers, `SUBMIT_3D`, and
host-mapped `SET_SCANOUT_BLOB` through virglrenderer. The backend is enabled
only when it exports the context-init ABI and reports capset 7; otherwise the
device safely remains 2D. Android presentation tries DMA-BUF/EGL import,
then a Vulkan copy into an Android hardware buffer, GLES upload, and finally
CPU conversion into the Surface.
The Android build packages native DXVK `libd3d11.so` and `libdxgi.so`,
Virgl/Neptune, the D3D12 backend, and the shared `libwindowsvulkan.so` loader.
On Adreno devices the loader uses bundled Turnip through AdrenoTools, within
the application process. It does not replace the Android system driver.
Build those dependencies with `scripts/build_android_turnip.ps1` and
`scripts/build_android_gpu.ps1` before building the APK; exact order and
upstream references are in `docs/android-gpu-architecture.md`.

On November 18, 2026, the connected Adreno 750 passed the native DX11 device,
shared texture export/open, GPU clear, staging readback and dma-buf pixel checks.
The APK passed signature and 16 KiB alignment checks and was installed.
Windows with VioGpu3D still did not reach the desktop. These native shell tests
do not establish Windows guest DX11 support or app-process GPU operation.

In the VM toolbar, tap **直接触控** to switch to **触摸板**. Touchpad mode moves
the pointer with one finger; a one-finger tap clicks the left button, a two-finger
tap clicks the right button, a three-finger tap clicks the middle button, and a
vertical two-finger swipe sends wheel events. Scrolling does not also click.
Lifting one finger after a scroll does not jump the cursor. Long holds, pinches,
four-finger gestures and cancelled gestures do not become clicks. Physical mice
keep their existing absolute-pointer behavior. The Windows guest still receives
the existing single-pointer USB HID device; this is multi-finger gesture support,
not a native Windows Precision Touchscreen device.

### Android input method

In the VM toolbar, tap **输入法** to show the Android text field and input
method. Compose or edit text normally, then tap **发送** (or the IME's Send
action). Multiline input sends Enter; Tab and all printable ASCII characters
are supported. The **退格** toolbar button deletes in the guest; deleting
inside the Android field only edits text not yet sent. Back hides the input
panel before offering to stop the VM.

Text is sent as USB HID key press/release pairs using the **US keyboard layout**.
Select that layout in the guest and turn Caps Lock off for literal text.
Android Chinese candidates, emoji and other non-ASCII text cannot be pasted
through USB HID: the whole batch is rejected with a message and kept for editing.
For Chinese, select the guest's Chinese input method and send unconverted pinyin
and candidate-selection keys; there is no guest clipboard/Unicode agent.

Sending waits for each previous key pair to leave the USB queue and for any held
physical keys to be released. **取消**, hiding the panel, stopping the VM, or
a five-second keyboard stall keeps the unqueued suffix in the field. Queued keys
cannot be recalled, and queue acceptance is not proof that a guest application
has displayed the text. External keyboards still work when the text field is
not focused. Building also runs the dependency-free ASCII mapping self-test;
the device core test covers report pairing, backpressure and held-key safety.
The build also runs dependency-free Java tests for custom blank disks and
touchpad gesture transitions, taps and wheel direction.

Both screens keep content clear of system bars and display cutouts. On Android
11+ the root padding follows system/IME insets without accumulating padding;
older versions keep the platform's default system-window fitting. Opening the
input method resizes the VM's available display area rather than covering the
input field.

## Platform differences

- The Android backend uses separate RW/RX mappings of a `memfd`. It does not
  require KVM. Device SELinux and executable-memory policy can still reject it.
- Both the guest counter and device timers use the same monotonic 24 MHz
  timebase. Android does not read Apple's commpage or forward a differently
  clocked native `CNTVCT` into the guest.
- The host preserves Android's reserved `x18`; the guest register remains in
  the translator's saved state. The assembly entry points use ELF symbol names.
- CPU HWCAP checks require the baseline used by this translator, including LSE,
  FP16 and RCpc. Optional advertised guest instruction features are masked against
  host capabilities. Hardware identity and performance are not inferred from an
  APK build or a capability check.
- Android JIT coalesces up to eight adjacent ordinary loads or stores with the
  same base and direction. One writable/readable software-TLB range check covers
  the run; later accesses reuse the host base without an address-cache spill.
  Cross-page, MMIO, protected-page or missing-TLB cases execute the original
  accesses in order through cold helpers, preserving partial effects and the
  faulting guest PC. Writeback, atomics, barriers and base changes end reuse.
  `android_memory_runs_test --bench` compares register/memory effects against
  ungrouped code and reports emitted code size and synthetic-loop timings.
  `HV_GROUPS=-1` disables this optimization; `HV_GROUPS=1` selects the older
  broad grouping planner for developer comparisons.
# VM display debugger

Install the Android debug APK and start a VM. From the repository root on the ADB
computer:

```powershell
python scripts/vm_display_debug.py --seconds -1  # backend report only
python scripts/vm_display_debug.py --seconds 0   # PNG from the VM Surface
python scripts/vm_display_debug.py --seconds 10  # sampled recording (up to 15 s)
python scripts/vm_display_debug.py --perf 15     # performance counters, no image capture
```

The default ADB server port is 5038; use `--port 5037` for stock ADB, or `--serial`
to select a connected phone. The debug app accepts requests from the ADB shell
(`android.permission.DUMP`) and writes results to its private cache. The script
retrieves each ZIP with `run-as`, validates it, and writes the report to
`build/android/display-debug`. With FFmpeg and libx264 available, the script
also encodes an MP4; the original PNG samples and their timestamps are kept.

Screenshots and recordings sample the VM's own Android Surface via PixelCopy.
Keep the VM screen visible for images; a running VM in the background can still
return a backend-only report. A successful capture can contain a black frame;
an unavailable Surface or a failed PixelCopy produces status rather than a
fabricated black frame. Video samples at up to five frames per second without
audio, and may miss flicker between samples.

The Android APK runs the WindowsiOS ARM64 JIT and device models, without a QEMU
process or QMP. The read-only report includes VM state, RAM/disk configuration,
JIT usage and flush generation, PC/SP/EL when paused, PCI devices and BARs,
VirtIO queues and features, GPU scanout and resources (up to 96), fence status,
Android presentation path and frame count, and tails of the VM and serial logs.
Each section is sampled separately; a held lock can produce `busy`. It does
not dump guest memory, record individual GPU calls, or control the guest.

`--perf` samples once per second for 1–60 seconds and writes `performance.csv`
alongside the raw ZIP. Run it while reproducing a workload. It records Android
process and vCPU thread CPU time (100% equals one host core), JIT translation
rate and time, scanout updates, successful presents and skipped duplicate draws,
host draw/submit time, NVMe throughput and read/write service time, VirtIO
network bytes and drops, memory, and Android thermal status. Missing fields
are left blank. Present rate measures buffers submitted by the app, not game
FPS or unique images; draw/submit times measure host work and waiting, not
hardware GPU execution or utilization. PSS is sampled at the endpoints.

Android NVMe disk operations run on one worker per controller, with a bounded
16-request queue (at most 32 MiB of reusable read/write buffers). The vCPU prepares DMA,
queues work and publishes completed requests; workers never access guest RAM
or hold the machine device lock during host I/O. Flush, FUA writes and shutdown
flushes share the same FIFO. A full completion queue retains results until the
guest acknowledges space. Reset or queue recreation prevents stale read DMA.
Pause/save, warm reboot and disk close drain outstanding work before changing
disk access; a pause with results blocked by a full guest completion queue fails
with `EBUSY` and continues the VM.

Performance captures include `disk_pending`, `disk_active_ms` (the currently
executing host I/O), `disk_lifetime_max_ms` and Flush rate. Disk service time now
includes Flush and Write Zeroes, but excludes guest DMA and queue wait. These
fields help distinguish a slow host operation from completed I/O awaiting guest
notification. `disk_busy=1` explicitly marks a sample that could not lock the
controller; missing counters must not be interpreted as zero work.

The Android adjacent-memory fast path also coalesces ordinary mixed reads and
writes to the same unchanged base. If any instruction writes, the whole range
must pass the writable TLB check. A failed check runs the original accesses
individually, preserving read-before-write faults, MMIO ordering and code-page
invalidation. Atomics, barriers, writeback and base overwrites still end reuse.

Android also enables a per-vCPU stack-read window (`HV_STACK_WINDOW=0` disables
it for engine comparisons). Ungrouped scalar loads using SP plus an immediate
reuse the last checked TLB-entry pointer for their EL/PAN mode. Every access still
checks that entry's read tag; page changes, permission faults, MMIO and cross-page
accesses retain the existing TLB/refill/helper path. Heap loads and writes are
unchanged. This is a software lookup shortcut, not mmap/signal-based Fastmem.
The debug report's JIT line exposes `stack_read_window`. Runtime pointers are
rebuilt on reset and checkpoint restore. Synthetic correctness and cross-process
restore passed, but on-phone speed and stability remain unverified. See
`docs/android-fastmem-research.md` for measured code size and validation limits.

## Custom RAM and persistent pause

The home screen accepts an integer RAM capacity in MiB (minimum 1024) and remembers it.
There is no fixed 4 GiB setting cap. Only the board address map, minimum capacity
and arithmetic limits are checked before allocation. Free-memory budget and
prefault reserve checks have been removed at the user's request.
Resuming uses the checkpoint's original RAM and CPU settings and the current JIT cache setting.

**挂起** stops execution in the current process without writing a checkpoint. Guest RAM and
host GPU resources stay alive, but stopping the VM or killing the process loses that state.
**继续** resumes execution. In a supported basic-display session, **保存内存状态** separately
writes RAM and device state to the single `live-snapshots/paused.hvs` slot and leaves the VM
stopped. Saving can start while running or already suspended; a failed save stays suspended
and can be retried without resuming guest execution. **保存并退出** stops the VM process only
after a successful durable commit. The home screen offers **继续** and the saved time.
Disk and firmware modifications remain blocked until the checkpoint is consumed or explicitly
discarded. Resuming consumes the slot before guest execution can write to disk; save again
to create another checkpoint.

Saving/restoring displays byte progress. Checkpoints include a whole-file CRC32, exact length
and private engine source fingerprint. Older or incompatible files are retained and rejected;
use the original build to resume them, or explicitly discard the saved state before cold boot.
Checkpoint storage needs at least RAM plus device/graphics state. This is not automatic saving
on app switching or protection against killing a running VM that has not finished saving.

Full cross-process 3D state preservation is **not implemented**. Neptune now has an initial
metadata-only path for pristine contexts: original IDs, capset flags and debug names are
persisted and recreated on the renderer owner thread before guest execution resumes. This
path requires no resources and no SUBMIT_3D history; ordinary Windows 3D sessions do not meet
that restriction. The context file/replay path passed a separate-process ARM64 mock-renderer
test. The current Neptune/Venus renderer interface still has no complete
context/resource/synchronization export/import path.
Saving an active 3D session therefore reports failure and keeps the process suspended with
its GPU resources intact. Neither action automatically disables the guest GPU or discards its
3D resources. Removing the snapshot safety checks would not make the saved RAM recoverable.
The legacy native ARM64 helper in `tools/guest-suspend` remains available for older checkpoints
that explicitly recorded a GPU re-enable request, but new saves do not invoke GPU teardown.

The serial backend preserves posted receive buffers until it has control events or data,
streams complete guest writes across descriptor chains, and reports partial host writes for
retry. Closing or resetting the port clears the helper connection and any partial incoming
message; an in-flight suspend/resume request fails immediately on disconnect.
The performance report includes each serial handshake stage and byte counters. Set
`HV_VIRTIO_CFG_LOG=1` for detailed PCI/register/queue tracing; ordinary serial traffic no longer
logs every register access. `sh scripts/test_host_io.sh` runs the serial protocol regression
tests on a Linux host without requiring a Windows guest.

Sessions with a mounted driver ISO also remain limited to in-process suspension. The app
reports unsupported saves and never treats a RAM-only suspension as a successful save.
Existing serial protocol tests and a synthetic cross-process basic-display checkpoint passed;
real Windows cross-process recovery and complete 3D renderer migration still need validation
and implementation respectively. See `docs/android-memory-suspend-plan.md` for historical
implementation status and phone test results.
