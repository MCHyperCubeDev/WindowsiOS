package org.windowsios.android;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;

public final class VmDiskDebug extends ContentProvider {
    @Override public boolean onCreate() { return true; }

    @Override public Bundle call(String method, String token, Bundle extras) {
        if (Binder.getCallingUid() != 2000) throw new SecurityException("ADB shell required");
        if (!"disk".equals(method) || token == null || !token.matches("[0-9a-f]{32}"))
            throw new IllegalArgumentException("Invalid disk debug request");

        Context context = getContext();
        File work = new File(context.getCacheDir(), "vm-disk-" + token);
        File request = new File(work, "request.json");
        JSONObject response = new JSONObject();
        try {
            if (!request.isFile() || request.length() > 32768)
                throw new IOException("Invalid disk request");
            JSONObject command = new JSONObject(new String(Files.readAllBytes(request.toPath()), StandardCharsets.UTF_8));
            Files.delete(request.toPath());
            response.put("data", execute(context, work, token, command));
        } catch (Exception failure) {
            try {
                response.put("error", failure.getMessage() != null ? failure.getMessage() : failure.toString());
            } catch (org.json.JSONException impossible) { throw new AssertionError(impossible); }
        }
        try {
            Files.write(new File(work, "response.json").toPath(), response.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException failure) {
            throw new IllegalStateException("Could not save disk debug response", failure);
        }
        return Bundle.EMPTY;
    }

    private static Object execute(Context context, File work, String token, JSONObject command) throws Exception {
        String action = command.getString("action");
        boolean writable;
        switch (action) {
            case "partitions": case "ls": case "get": writable = false; break;
            case "put": case "replace": case "mkdir": case "mv": case "rm": writable = true; break;
            default: throw new IllegalArgumentException("Unknown disk command: " + action);
        }
        File storage = context.getExternalFilesDir(null);
        File image = new File(new File(storage == null ? context.getFilesDir() : storage, "vm"), "windows.img");
        try (DiskFiles disk = new DiskFiles(image, writable ? LiveSnapshots.pauseFile(context) : null)) {
            if (DiskResize.pending(image).exists())
                throw new IOException("检测到未完成的分区调整。请先打开 App 的“浏览硬盘”完成恢复。");
            ArrayList<PartitionTable.Partition> partitions = PartitionTable.read(image);
            if ("partitions".equals(action)) {
                JSONArray result = new JSONArray();
                for (int index = 0; index < partitions.size(); index++) {
                    PartitionTable.Partition p = partitions.get(index);
                    result.put(new JSONObject().put("index", index + 1).put("name", p.name)
                        .put("filesystem", p.filesystem).put("type", p.type)
                        .put("offset", p.offset).put("bytes", p.length));
                }
                return result;
            }
            int index = command.getInt("partition");
            if (index < 1 || index > partitions.size()) throw new IOException("分区编号无效，请先列出分区。");
            String path = command.getString("path");
            disk.select(partitions.get(index - 1));
            switch (action) {
                case "ls": {
                    JSONArray result = new JSONArray();
                    for (DiskFiles.Entry entry : disk.list(path))
                        result.put(new JSONObject().put("name", entry.name).put("directory", entry.directory)
                            .put("bytes", entry.size));
                    return result;
                }
                case "get": {
                    File payload = new File(work, "data");
                    try (ParcelFileDescriptor output = ParcelFileDescriptor.open(payload,
                            ParcelFileDescriptor.MODE_WRITE_ONLY | ParcelFileDescriptor.MODE_CREATE |
                            ParcelFileDescriptor.MODE_TRUNCATE)) {
                        disk.exportFile(path, output.getFd(), null);
                    }
                    return payload.length();
                }
                case "put": case "replace": {
                    File payload = new File(work, "data");
                    if (!payload.isFile() || payload.length() != command.getLong("bytes"))
                        throw new IOException("上传文件不完整。");
                    try (ParcelFileDescriptor input = ParcelFileDescriptor.open(payload, ParcelFileDescriptor.MODE_READ_ONLY)) {
                        if ("replace".equals(action)) return replace(disk, path, token, input.getFd());
                        disk.importFile(path, input.getFd(), null);
                    }
                    break;
                }
                case "mkdir": disk.mkdir(path); break;
                case "mv": disk.rename(path, command.getString("destination")); break;
                case "rm": disk.delete(path); break;
                default: throw new AssertionError(action);
            }
            return path;
        }
    }

    private static String replace(DiskFiles disk, String path, String token, int input) throws IOException {
        String parent = DiskPath.parent(path);
        String name = DiskPath.name(path);
        if (!DiskPath.child(parent, name).equals(path)) throw new IOException("请输入完整的磁盘路径。");
        boolean file = false;
        for (DiskFiles.Entry entry : disk.list(parent))
            if (!entry.directory && entry.name.equalsIgnoreCase(name)) file = true;
        if (!file) throw new IOException("指定文件不存在，或目标是目录。");
        String staged = DiskPath.child(parent, ".windowsios-" + token + ".new");
        String backup = DiskPath.child(parent, ".windowsios-" + token + ".bak");
        disk.importFile(staged, input, null);
        try {
            disk.rename(path, backup);
            try {
                disk.rename(staged, path);
            } catch (IOException failure) {
                try { disk.rename(backup, path); }
                catch (IOException restoreFailure) { failure.addSuppressed(restoreFailure); }
                throw failure;
            }
        } catch (IOException failure) {
            // Keep both names discoverable if Windows must recover after an interrupted rename.
            throw new IOException(failure.getMessage() + "\n原文件备份位置 " + backup + "\n新文件暂存位置 " + staged,
                failure);
        }
        return backup;
    }

    @Override public Cursor query(Uri uri, String[] projection, String selection, String[] args, String order) {
        throw new UnsupportedOperationException();
    }
    @Override public String getType(Uri uri) { return null; }
    @Override public Uri insert(Uri uri, ContentValues values) { throw new UnsupportedOperationException(); }
    @Override public int delete(Uri uri, String selection, String[] args) { throw new UnsupportedOperationException(); }
    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) {
        throw new UnsupportedOperationException();
    }
}
