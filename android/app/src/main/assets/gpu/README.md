# Android graphics libraries

- DXVK native: https://github.com/osy/dxvk,
  revision `389d26b360b0080f4ffe816779960745434aef6a`, version 2.7.1.
  Android builds use an unversioned library name and the WindowsiOS Vulkan loader.
  DXVK translates Direct3D 9/10/11; this build enables Direct3D 11.
- AdrenoTools: https://github.com/bylaws/libadrenotools,
  revision `8fae8ce254dfc1344527e05301e43f37dea2df80`.
  Its pinned linkernsbypass submodule is included in the build.
- Mesa Turnip: https://github.com/K11MCH1/AdrenoToolsDrivers/releases/tag/v26.0.0-rc08,
  `Turnip_v26.0.0_R8.zip`, based on Mesa commit `e9a83d530cce`.
  Archive SHA256:
  `e634db0f929e2205e95511c769071817d0390180ec72c8e690bc76375e813715`.
  The archive's `vulkan.ad07xx.so` is packaged as `libvulkan_turnip.so`.
  This is an upstream community binary with downstream patches.
  Mesa source: https://gitlab.freedesktop.org/mesa/mesa/-/tree/e9a83d530cce.
  The packaged Mesa license texts cover the source tree; they do not imply that
  every licensed component is linked into the Turnip binary.
- directx-native: https://github.com/osy/directx-native,
  used by the native DX11 and Neptune shared-resource ABI.

The accompanying license files retain upstream notices. Turnip is loaded only
inside this application's process; no system driver is replaced.
