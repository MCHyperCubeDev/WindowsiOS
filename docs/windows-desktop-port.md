# Windows desktop port

Goal: a usable Windows x64 / WinUI 3 host for the existing ARM64 full-system VM.
This is an ongoing port, not a completed release. Root-only Android features are
excluded; the other existing VM features remain in scope.

## Current execution path

The desktop host launches full QEMU TCG for ARM64-to-x64 translation. It uses the
installed ARM64 QEMU executable by default, or an explicitly selected executable;
`scripts/build_windows_desktop.ps1 -BundleQemu` can provision the pinned portable
package. The earlier Unicorn adapter is retained as experimental source and is
not the desktop execution path.

WinUI owns the D3D11 presenter. RFB carries RAMFB pixels; QMP carries lifecycle
commands and physical keyboard/mouse events; a separate socket carries the UART.
All three connections use loopback. The presenter can reuse an uploaded frame
without a new CPU copy, and full-width RFB updates use one contiguous read.
This is still a 2D path, not a Neptune renderer.

## Completion gates

| Requirement | Evidence required | Current status |
| --- | --- | --- |
| VM configuration | Saved UI settings passed to QEMU and observed at runtime | RAM/cache/vCPUs/ISO/disk wired; QMP confirms vCPU topology and disk parameters |
| Raw and QCOW2 disks | Open/create, read-only protection, large-offset and concurrent I/O tests; NVMe guest detection | Import UI connected; RAW creation and QCOW2 format/read-only/capacity tests pass; guest writable-disk and Unicode-path work remains |
| Cross-architecture JIT | Full ARM64 firmware and Windows boot with TCG | Native Windows QEMU reaches ARM64 Windows installer; no OS installation |
| SMP, WFI, PSCI and invalidation | Multi-vCPU boot plus inter-CPU ordering/TLB/SMC tests | Full QEMU owns these; QMP confirms 4 vCPUs and boot reaches WinPE; no dedicated stress evidence yet |
| Firmware settings | Actual UEFI settings pixels displayed in WinUI | Displayed in WinUI; QMP USB Down/Enter/Escape regression passes |
| Windows ISO validation | Boot `G:\Windows11_Client_arm64_zh-cn_26300_9457.iso` to WinPE/setup; no installation | USB SCSI CD-ROM boot reaches the Chinese Windows 11 setup language page; no writable system disk and no installation |
| 120 Hz | Correct guest mode and measured display cadence under load | Native presenter cadence/pixel tests pass; guest unverified |
| UTM Neptune/Triton GPU | Native Windows renderer loaded, unchanged guest driver renders a real 3D workload | Native Neptune DLL command decoding/pixels/sharing/GPU-fences pass; QEMU and guest connection pending; default remains 2D |
| Physical input | Keyboard/mouse in guest, release on focus/capture loss, no virtual keyboard | USB keyboard navigation verified; mouse connected; full guest interaction and focus-loss verification remain |
| Logs and lifecycle | Live native/UART output, copy/export/follow, failed start/restart/close tests | UART/stderr/QMP logs connected; normal quit and abrupt-owner QEMU termination tested; UI restart/failure cases remain |
| Network and forwards | Guest connectivity and configured forwards | QEMU NAT and validated TCP/UDP forward rules wired; guest traffic unverified |
| Audio | Host playback/recording with guest devices | QEMU DirectSound output and Intel HDA codec wired; QMP confirms HDA PCI device; playback/recording unverified |
| Clipboard / guest agent | Actual host/guest transfer | Pending |
| Pause, snapshots and resume | Correct state restoration, including renderer/device state | QMP pause/continue verified; save/restore snapshots pending |
| Files/media, USB and display management | Existing non-root functionality ported and tested | Pending |
| Distribution | Reproducible build, dependency notices, self-contained launch on a clean host | Installed-QEMU build script and optional pinned bundle exist; clean-host verification pending |

## Evidence

- `build/desktop-port/qemu-native-iso-early-key/final.png`: inspected final native
  Windows QEMU frame showing the Chinese Windows 11 installer driver prompt.
- `build/desktop-port/qemu-usb-cd-iso-20261128/`: ISO now uses `usb-bot` plus
  `scsi-cd`; QMP confirms a removable read-only optical device. `progress.png`
  and `setup-preview.jpg` were inspected and show the Chinese Windows 11 setup language page. The test
  was stopped after confirming that page; no system disk was attached.
- `build/desktop-port/qemu-qcow-import-ascii-20261128-002645/`: a real 256 MiB
  QCOW2 container named `.img` is attached with the QCOW2 driver and read-only
  protection; original bytes preserved; no system installation.
- `build/desktop-port/qemu-job-controls-20261128/`: QMP pause/continue, CPU topology,
  HDA PCI presence, QCOW2 attachment and physical Down/Enter/Escape all pass.
- `build/desktop-port/qemu-final-controls2-20261128/`: the same controls and disk
  regression passes after the display and lifecycle changes. `jit.txt` reports
  `gen code size 12356927/268271616` for the configured 256 MiB TCG buffer.
- `build/desktop-port/qemu-owner-crash-20261128-004748/result.json`: an isolated
  QEMU test owner was forcibly terminated and its QEMU process also exited.
- `desktop/tests/lifecycle/`: normal job close and abrupt owner termination pass.
- `desktop/tests/display/`: fragmented full-frame reads, overlapping CopyRect,
  resize, partial updates, empty updates and bounds validation pass.
- `desktop/tests/configuration/`: 30 configuration/input/UART checks pass.

Windows QEMU currently fails to open some non-ASCII paths despite the host being
able to read the same files. A real Chinese-path QCOW2 test reproduces the failure;
using an ASCII path works. Escaping or unescaping JSON does not resolve it. Do not
claim Unicode import works until the runtime can open these paths.

Historical bring-up evidence (the earlier Unicorn route):

- `build/desktop-port/cross-jit-regression2.log`: 7 checks, no failures.
- `build/desktop-port/firmware-debug4.log`: UEFI shell, CD-ROM detected, framebuffer present.
- `build/desktop-port/iso-boot.png`: actual 800 x 600 UEFI shell framebuffer.
- `build/desktop-port/winui-functional-build2.log`: WinUI build passed.

Do not equate buffer copy count with guest FPS, metadata arena size with TCG code
cache size, or presenter shared-texture support with a connected 3D renderer.
All new test evidence must be tied to the current source and built bytes.

## Neptune Windows boundary

`desktop/tests/native/test_neptune_d3d11.c` compiles against the existing generated
`npt_protocol_directx_types.h` from the Neptune checkout and dynamically calls the
system hardware D3D11 implementation. Device creation, render-target creation,
GPU clear, staging copy and readback pass: all 768 RGBA pixels match, hardware
feature level 11.0. This validates the exercised generated types and COM calling
convention, not the complete Neptune command protocol or a guest GPU.

Build the optional probe by configuring `desktop/native` with
`-DNEPTUNE_PROTOCOL_ROOT=<checkout>/src/neptune/neptune-protocol`, then build and
run `windowsios_neptune_d3d11_test`. The normal presenter build does not require
the renderer checkout.

`desktop/neptune/` now builds the original Neptune renderer as a Windows DLL.
The staging script adapts owned build copies of source files, preserves the
shared Android checkout, and fails on unexpected source changes. It retains
the original protocol decoder, COM object tables, rings, feedback and queues.
Windows replacements load system D3D DLLs, enable native immediate-context
multithread protection, wait on kernel events, and manage native shared texture
handles. Generated IDs carry a generation so a closed ID cannot alias a new
handle. Shared texture exports retain their owning resource until all importing
references close.

Run `scripts/build_windows_neptune.ps1` against the existing UTM renderer checkout.
It builds `build/desktop/neptune-native/windowsios_neptune.dll`, runs the renderer
checks and records staged source/protocol hashes plus the DLL hash. These inputs
include local Android changes; an upstream commit ID alone is not sufficient to
reconstruct them.

Eleven checks now cover original-decoder hardware device creation and GPU pixels
from compiled vertex/pixel shaders and a wire `Draw` command (not just a clear),
SHM aliasing, a second context/device importing a texture after the source's
release, duplicate-blob rejection without handle leaks, native NT-handle
import/duplication, event/fence retirement, actual D3D11
GPU fence Signal/SetEventOnCompletion, and zero registered handles after teardown.
The desktop C ABI also rejects duplicate initialization/context/resource IDs,
supports independent resource references, and preserves mapped bytes after the
creating context and renderer are destroyed. QEMU BAR mappings can retain those
references until their MemoryRegion's final reference is released.
The exercised shared textures are single-mip, single-layer 8/10-bit color
surfaces. The opaque export describes logical image bytes; it is not a CPU-linear
mapping or a report of the driver's physical allocation layout.

Actual integration still requires the QEMU Neptune transport and scanout handoff,
matching GPU adapter selection and presenter synchronization, the remaining
texture/resource families, and GPU-importable guest buffers on Windows.
The current upstream optional host-memory implementation uses Linux DMA-BUF.
These remaining paths must not be silently replaced by a CPU renderer.
Driver-compatible guest output remains the completion gate; the app still uses
RAMFB and does not load the Neptune DLL by default.

The isolated native QEMU build is reproducible through
`scripts/build_windows_qemu.ps1`, pinned to UTM revision
`8ab298bc52158e52bbaf91b7f91b75d46d7384c9`. It applies
`patches/qemu-windows-native-build.patch` in the desktop source checkout:
Windows Python venv paths, trace group names and generated C filename escaping
are normalized. Dependency archives are hash locked in the isolated desktop
cache. This build remains experimental; it must not replace the installed
runtime until networking, boot and GPU integration are validated.
