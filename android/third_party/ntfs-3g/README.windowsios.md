Imported unmodified from https://github.com/tuxera/ntfs-3g at
7f0f841fc52cf719106c5c93bafe465004e36816.

Only libntfs-3g, its headers, and ntfsresize with its utility source are included.
The original GPL-2.0-or-later notices and COPYING are retained. No FUSE mount,
kernel driver, root permission, encryption bypass, or host block-device access
is used. Android supplies bounded image-file device operations and configuration
in android/native. The resize executable is packaged as libntfsresize.so solely
so Android installs it in the executable native-library directory.
