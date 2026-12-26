# ARM64 VirtIO driver media

The bundled `virtio_win.iso` uses the ARM64-only virtio-win 0.1.302-1 repack
from [virtiso-arm](https://github.com/qemus/virtiso-arm/releases/tag/v0.1.302-1)
as its base. All files outside the old `drivers/viogpu3d` package were retained.

- GPU package: [UTM v0.6 signed ARM64X release](https://github.com/utmapp/viogpu-wddm/releases/download/v0.6/viogpu3d-arm64x-signed.zip), driver version `100.6.101.58000`.
- Original ZIP SHA-256: `723131a1d0a8b7f01037b7efe3b6ac7b90f034734460885fba0edd7d8c75425f`.
- All 13 files under `drivers/viogpu3d` are byte-identical to the official ZIP. The Microsoft WHCP catalog and the ARM64X companion binaries are unchanged.
- Final ISO size: 22,095,872 bytes. SHA-256: `db8ddce4c59c1b852cdd3e2ba50081096accf716bf00e5d3dc7a6df085284ef6`.
- Both the ISO9660/Joliet and UDF views contain the same files. Red Hat and UTM license notices are included on the disc.

The build verifies the ISO hash in the APK. At runtime, the app verifies the
size and hash before replacing its prepared copy and mounting it read-only.

In the running VM, tap “安装驱动” to attach the disc as a USB CD-ROM on xHCI
port 4. The installer disc, when present, remains separate on port 3. Reattach
this media after each VM stop; mounting does not execute drivers or programs.

In Windows, select `drivers/viogpu3d/viogpu3d.inf` for **UTM / Neptune** only.
For other VirtIO devices, browse to the matching `w11/ARM64` directory.
`viostor` and `vioscsi` are for their respective VirtIO controllers, not NVMe.
