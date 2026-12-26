"""Apply Windows host adaptations to owned build copies of Neptune sources."""
from pathlib import Path
import sys
import re

source, root = Path(sys.argv[1]), Path(sys.argv[2])
files = {path.name: path.read_text(encoding="utf-8")
         for path in source.iterdir() if path.suffix in (".c", ".h")}


def edit(name, before, after):
    text = files[name]
    if text.count(before) != 1:
        raise RuntimeError(f"{name}: expected one occurrence of {before[:70]!r}")
    files[name] = text.replace(before, after, 1)


def windows_body(name, function, body):
    text = files[name]
    start = text.index("\n" + function + "(")
    opening = text.index("\n{", start) + 2
    end = text.index("\n}\n", opening)
    original = text[opening:end]
    text = text[:opening] + "\n#if defined(_WIN32)\n" + body + "\n#else" + original + "\n#endif" + text[end:]
    files[name] = text


edit("npt_event.h", "#if defined(__linux__)", "#if defined(__linux__) || defined(_WIN32)")
edit("npt_context.c", "#if defined(__linux__)", "#if defined(__linux__) || defined(_WIN32)")
edit("npt_heap12.c", "   const long page_size = sysconf(_SC_PAGESIZE);",
     "   SYSTEM_INFO page_info;\n   GetSystemInfo(&page_info);\n   const long page_size = page_info.dwPageSize;")
edit("npt_ring.c", "thrd_equal(ring->thread, thrd_current())",
     "GetThreadId(ring->thread) == GetCurrentThreadId()")
windows_body("npt_event.c", "event_fd_create", "   out->fd = npt_win32_event_create();\n   return out->fd < 0 ? -1 : 0;")
windows_body("npt_event.c", "event_fd_destroy", "   if (fd->fd >= 0) { close(fd->fd); fd->fd = -1; }")
windows_body("npt_event.c", "event_fd_signal_handle", "   return npt_win32_event_handle(fd->fd);")
windows_body("npt_event.c", "event_fd_dup_wait_fd", "   return npt_win32_event_dup(fd->fd);")
windows_body("npt_event.c", "event_fd_init_invalid", "   fd->fd = -1;")
windows_body("npt_event.c", "event_fd_is_valid", "   return fd->fd >= 0;")
edit("npt_queue.c", "#include <poll.h>", "#ifndef _WIN32\n#include <poll.h>\n#endif")
edit("npt_renderer.c", '#include "drm-uapi/virtgpu_drm.h"', "/* Capset ID is generated from the upstream DRM header by CMake. */")
windows_body("npt_queue.c", "npt_queue_drain_wakeups", "   return npt_win32_event_drain(fd);")
windows_body("npt_queue.c", "npt_wait_sync_fd", "   return npt_win32_event_wait(fd, timeout_ms);")
edit("npt_renderer.c", "#ifdef HAVE_DLFCN_H\n   const char *path", """#if defined(_WIN32)
   HMODULE handle = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
   if (!handle) return false;
   bool found = GetProcAddress(handle, "D3D12CreateDevice") != NULL;
   FreeLibrary(handle);
   return found;
#elif defined(HAVE_DLFCN_H)
   const char *path""")
edit("npt_renderer.c", "#if defined(__APPLE__)\n   /* D3DMetal", """#if defined(_WIN32)
   return 0; /* Native external-buffer/texture capabilities need their Windows transport. */
#elif defined(__APPLE__)
   /* D3DMetal""")
edit("npt_renderer.c", "   npt_library_init(&npt_state.library);",
     "   if (!npt_library_init(&npt_state.library)) return false;")
edit("npt_renderer.c", "static struct npt_context *\nnpt_renderer_lookup_context(",
     "struct npt_context *\nnpt_renderer_lookup_context(")
edit("npt_context.c", """   mtx_lock(&ctx->pending_blob_mutex);
   _mesa_hash_table_insert(ctx->pending_blob_table, &pb->blob_id, pb);""",
     """   mtx_lock(&ctx->pending_blob_mutex);
   if (_mesa_hash_table_search(ctx->pending_blob_table, &pb->blob_id)) {
      mtx_unlock(&ctx->pending_blob_mutex);
      free(pb);
      return false;
   }
   _mesa_hash_table_insert(ctx->pending_blob_table, &pb->blob_id, pb);""")

# Event descriptors name owned Win32 HANDLEs, never CRT file descriptors.
for name in ("npt_event.c", "npt_queue.c"):
    text = files[name]
    text = re.sub(r"\bclose\(", "npt_win32_event_close(", text)
    files[name] = text
edit("npt_context.c", "         close(sync_fd);", "         npt_win32_event_close(sync_fd);")
edit("npt_shared.h", "#ifdef __APPLE__", "#if defined(_WIN32)\n#define NPT_SHARED_FD_TYPE VIRGL_RESOURCE_FD_OPAQUE\n#elif defined(__APPLE__)")
for name in list(files):
    if not name.endswith(".c"):
        continue
    text = files[name]
    text = re.sub(r"\bclose\(", "npt_win32_fd_close(", text)
    text = re.sub(r"\bdup\(", "npt_win32_fd_dup(", text)
    text = re.sub(r"\bmmap\(", "npt_win32_mmap(", text)
    files[name] = text

for name, text in files.items():
    path = root / name
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8", newline="\n")
