FatFs R0.16, unmodified source from https://elm-chan.org/fsw/ff/arc/ff16.zip.
Archive SHA256: 99F7DC1F7E095356E4A9E3DBE29959090D8B948AFE2BBC5441E52FDF4B85449E.

Original notices are retained in ff.c, ff.h and ffunicode.c. Configuration is
provided separately by android/native/fatfs_config.h: UTF-8 long filenames,
FAT12/16/32 and exFAT, read/write, and sectors from 512 to 4096 bytes.
The application serializes operations on one selected partition at a time.
