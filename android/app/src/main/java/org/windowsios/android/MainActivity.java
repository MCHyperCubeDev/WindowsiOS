package org.windowsios.android;

import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Build;
import android.view.WindowManager;
import android.provider.OpenableColumns;
import android.text.format.Formatter;

import androidx.appcompat.app.AppCompatActivity;
import androidx.lifecycle.ViewModelProvider;
import android.app.ActivityManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigInteger;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.AtomicMoveNotSupportedException;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MainActivity extends AppCompatActivity {
    private static final int PICK_FILE = 10, EXPORT_FILE = 11;
    private static final String[] EXPORT_NAMES = {"windows.img", "vars.fd", "code.fd", "installer.iso"};
    private static final String OLD_BUNDLED_UEFI =
        "86493b7dc94bb917347116c600e7e94c12ee9b295aef990bed00a101237e0d69";
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private File directory;
    private String importName, exportName;
    private boolean exporting;
    private DiskExportViewModel diskExport;
    private HomeUiState home;
    private String gpuProtocol = GpuProtocol.DEFAULT;

    @Override public void onCreate(Bundle savedState) {
        super.onCreate(savedState);
        home = new HomeUiState();
        HomeScreenKt.installHome(this, home, this::homeAction);
        File storage = getExternalFilesDir(null);
        directory = new File(storage == null ? getFilesDir() : storage, "vm");
        if (!directory.isDirectory() && !directory.mkdirs()) {
            dialog().setMessage(R.string.storage_failed)
                .setPositiveButton(R.string.close, (dialog, which) -> finish()).show();
            return;
        }
        if (savedState != null) {
            importName = savedState.getString("importName");
            exportName = savedState.getString("exportName");
        }
        home.setMemory(getPreferences(MODE_PRIVATE).getString("memoryMiB", "4096"));
        home.setCores(getPreferences(MODE_PRIVATE).getString("cores", "4"));
        home.setJit(getPreferences(MODE_PRIVATE).getString("jitMiB", "512"));
        if (savedState != null) {
            home.setPage(Math.max(0, Math.min(2, savedState.getInt("homePage", 0))));
            home.setMemory(savedState.getString("homeMemory", home.getMemory()));
            home.setCores(savedState.getString("homeCores", home.getCores()));
            home.setJit(savedState.getString("homeJit", home.getJit()));
        }
        try {
            gpuProtocol = GpuProtocol.parse(getPreferences(MODE_PRIVATE).getString(GpuProtocol.EXTRA, null));
        } catch (IllegalArgumentException exception) {
            getPreferences(MODE_PRIVATE).edit().remove(GpuProtocol.EXTRA).apply();
            showError(exception.getMessage() + "已恢复 UTM / Neptune，请确认 Windows 驱动匹配。");
        }
        updateHardwareSettings();
        updateOverlayPermission();
        updateMemoryHint();
        refresh();
        diskExport = new ViewModelProvider(this).get(DiskExportViewModel.class);
        DiskExportViewModel.Status exportStatus = diskExport.status().getValue();
        if (exportStatus != null && exportStatus.running) {
            exporting = true;
            setBusy(true);
            home.setStatus(exportStatus.message);
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
        diskExport.status().observe(this, status -> {
            if (status == null) return;
            exporting = status.running;
            setBusy(exporting);
            if (exporting) {
                getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                home.setStatus(status.message);
            } else {
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                refresh();
                diskExport.consumeResult();
                if (status.error != null) showError(status.error);
                else dialog().setTitle(R.string.export_done)
                    .setMessage(status.message).setPositiveButton(R.string.ok, null).show();
            }
        });
        File firmware = new File(directory, "code.fd");
        if (!exporting && (!firmware.exists() || firmware.length() == (3L << 20))) copy(null, "code.fd");
    }

    private void homeAction(String action) {
        if (home.getBusy()) return;
        switch (action) {
            case "start": startWindows(); break;
            case "uefi": startVm(true, null); break;
            case "live-snapshots": LiveSnapshots.choose(this, home, name -> startVm(false, name)); break;
            case "create-disk": chooseDiskSize(); break;
            case "browse": startActivity(new Intent(this, DiskBrowserActivity.class)); break;
            case "snapshots": startActivity(new Intent(this, SnapshotActivity.class)); break;
            case "import-firmware": pick("code.fd"); break;
            case "import-disk": pick("windows.img"); break;
            case "export": chooseExport(); break;
            case "import-nvram": pick("vars.fd"); break;
            case "import-iso": pick("installer.iso"); break;
            case "remove-iso":
                try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                    LiveSnapshots.requireUnpaused(this);
                    File image = new File(directory, "installer.iso");
                    if (image.exists() && !image.delete()) throw new IOException(getString(R.string.remove_failed));
                } catch (IOException exception) { showError(exception.getMessage()); }
                refresh();
                break;
            case "gpu": chooseGpuProtocol(); break;
            case "refresh-rate": chooseRefreshRate(); break;
            case "gunyah-check": checkGunyah(); break;
            case "gunyah": startActivity(new Intent(this, GunyahActivity.class)); break;
            case "affinity": chooseCpuAffinity(); break;
            case "overlay": requestOverlayPermission(); break;
            case "fusion":
                if (android.provider.Settings.canDrawOverlays(this))
                    startActivity(new Intent(this, FusionLaunchActivity.class));
                else requestOverlayPermission();
                break;
            case "save-settings": updateMemoryHint(); saveSettings(); break;
            default: throw new IllegalArgumentException("Unknown home action: " + action);
        }
    }

    private void updateHardwareSettings() {
        home.setGpuLabel(GpuProtocol.label(gpuProtocol));
        home.setRefreshHz(guestRefreshHz());
        String selected = getPreferences(MODE_PRIVATE).getString("jitCpuAffinity", "");
        home.setAffinityLabel(selected.isEmpty() ? "自动选核（默认）" : "Root CPU：" + selected);
    }

    private void chooseGpuProtocol() {
            String[] values = {GpuProtocol.DEFAULT, "venus"};
            String[] labels = {"UTM / Neptune（默认）", "DroidVM / Venus（需对应 Windows 驱动）"};
            dialog().setTitle("GPU 协议 · 下次启动生效")
                .setSingleChoiceItems(labels, GpuProtocol.DEFAULT.equals(gpuProtocol) ? 0 : 1)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton("应用", (dialog, which) -> {
                    gpuProtocol = GpuProtocol.parse(values[((HomeDialogModel)dialog).getSelectedIndex()]);
                    getPreferences(MODE_PRIVATE).edit().putString(GpuProtocol.EXTRA, gpuProtocol).apply();
                    updateHardwareSettings();
                }).show();
    }

    private void chooseRefreshRate() {
        dialog()
            .setTitle("客体首选刷新率 · 下次冷启动生效")
            .setSingleChoiceItems(new String[]{"60 Hz", "120 Hz"}, guestRefreshHz() == 60 ? 0 : 1)
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("应用", (dialog, which) -> {
                int hz = ((HomeDialogModel)dialog).getSelectedIndex() == 0 ? 60 : 120;
                getPreferences(MODE_PRIVATE).edit().putInt("guestRefreshHz", hz).apply();
                updateHardwareSettings();
            }).show();
    }

    private void checkGunyah() {
            if (home.getCheckingGunyah()) return;
            home.setCheckingGunyah(true);
            new Thread(() -> {
                String report;
                String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : Build.HARDWARE;
                try {
                    File helper = new File(getApplicationInfo().nativeLibraryDir, "libgunyah_helper.so");
                    if (!helper.isFile()) throw new IOException("此安装包尚未包含 Gunyah 辅助程序。");
                    RootGunyah.Result result = RootGunyah.probe(helper, 30000);
                    report = result.available() ?
                        "Root 辅助进程已成功创建并释放空 Gunyah VM。\n"
                            + "这尚未验证 Windows 启动、来宾内存和中断。" :
                        "检测结果：" + result.state + "\n" + result.stdout + "\n" + result.stderr;
                } catch (InterruptedException exception) {
                    Thread.currentThread().interrupt();
                    report = "Gunyah 检查已中断。";
                } catch (IOException | RuntimeException exception) {
                    report = "Gunyah 检查结束：" + exception.getMessage();
                }
                final String message = report + "\n\n" + GunyahCompatibility.deviceNotice(soc);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    home.setCheckingGunyah(false);
                    dialog().setTitle("Gunyah 检查")
                        .setMessage(message).setPositiveButton(R.string.ok, null).show();
                });
            }, "Gunyah-root-probe").start();
    }

    private void chooseCpuAffinity() {
            worker.execute(() -> {
                final java.util.List<CpuAffinity.Core> found = CpuAffinity.discover();
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    if (found.isEmpty()) { showError("未能读取在线 CPU 列表，保留当前设置。"); return; }
                    String selected;
                    try { selected = CpuAffinity.normalized(getPreferences(MODE_PRIVATE).getString("jitCpuAffinity", "")); }
                    catch (IllegalArgumentException invalid) { selected = ""; }
                    java.util.Set<Integer> chosen = new java.util.HashSet<>();
                    for (int cpu : CpuAffinity.parse(selected)) chosen.add(cpu);
                    CharSequence[] labels = new CharSequence[found.size()];
                    boolean[] checked = new boolean[found.size()];
                    for (int i = 0; i < found.size(); i++) {
                        CpuAffinity.Core core = found.get(i);
                        labels[i] = "CPU " + core.id + (core.capacity > 0 ? " · capacity " + core.capacity : "")
                            + (core.maxFrequencyKhz > 0 ? String.format(java.util.Locale.ROOT,
                                " · %.2f GHz", core.maxFrequencyKhz / 1000000.0) : "");
                        checked[i] = chosen.contains(core.id);
                    }
                    dialog()
                        .setTitle("JIT 允许使用的宿主 CPU · 下次启动生效")
                        .setMultiChoiceItems(labels, checked, (choice, index, enabled) -> checked[index] = enabled)
                        .setNeutralButton("恢复自动", (choice, which) -> {
                            getPreferences(MODE_PRIVATE).edit().putString("jitCpuAffinity", "").apply(); updateHardwareSettings();
                        })
                        .setNegativeButton(android.R.string.cancel, null)
                        .setValidatedPositiveButton("保存 Root 设置", (selection, which) -> {
                        java.util.List<Integer> ids = new java.util.ArrayList<>();
                        for (int i = 0; i < checked.length; i++) if (checked[i]) ids.add(found.get(i).id);
                        if (ids.isEmpty()) {
                            selection.setError("至少选择一个 CPU，或使用“恢复自动”。");
                            return false;
                        }
                        int[] values = new int[ids.size()];
                        for (int i = 0; i < values.length; i++) values[i] = ids.get(i);
                        String mask = CpuAffinity.format(values);
                        dialog().setTitle("应用于 JIT vCPU 线程")
                            .setMessage("下次启动将请求 Root，把所有 vCPU 限制在 CPU " + mask
                                + "。选择少于虚拟核心数的宿主 CPU 会让它们共享这些核，可能变慢。\n"
                                + "设置不改变全局 cpuset、频率或温控；实际结果见虚拟机性能页。")
                            .setNegativeButton(android.R.string.cancel, (confirm, button) -> {
                                home.setDialog(selection);
                            })
                            .setPositiveButton("保存", (confirm, button) -> {
                                getPreferences(MODE_PRIVATE).edit().putString("jitCpuAffinity", mask).apply();
                                updateHardwareSettings();
                            }).show();
                        return true;
                    }).show();
                });
            });
    }

    private int guestRefreshHz() {
        return getPreferences(MODE_PRIVATE).getInt("guestRefreshHz", 120) == 60 ? 60 : 120;
    }

    private void requestOverlayPermission() {
            try {
                startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + getPackageName())));
            } catch (android.content.ActivityNotFoundException error) {
                showError("当前系统没有提供悬浮窗授权页面，请在应用设置中开启“显示在其他应用上层”。");
            }
    }

    private void updateOverlayPermission() {
        if (home != null) home.setOverlayGranted(android.provider.Settings.canDrawOverlays(this));
    }

    private String fileLabel(String name) {
        switch (name) {
            case "code.fd": return getString(R.string.file_firmware);
            case "windows.img": return getString(R.string.file_disk);
            case "vars.fd": return getString(R.string.file_nvram);
            default: return getString(R.string.file_iso);
        }
    }

    private void refresh() {
        StringBuilder text = new StringBuilder(getString(R.string.storage_location, directory.getAbsolutePath()));
        for (String name : new String[]{"code.fd", "windows.img", "vars.fd", "installer.iso"}) {
            File file = new File(directory, name);
            text.append(getString(R.string.file_status, fileLabel(name),
                file.isFile() ? Formatter.formatFileSize(this, file.length()) : getString(R.string.not_imported))).append('\n');
        }
        home.setStatus(text.toString());
        File disk = new File(directory, "windows.img");
        home.setHasDisk(disk.isFile() && disk.length() > 0);
        home.setDiskSize(home.getHasDisk() ? Formatter.formatFileSize(this, disk.length()) : "");
    }

    private void setBusy(boolean busy) {
        home.setBusy(busy);
    }

    private void chooseDiskSize() {
        if (new File(directory, "windows.img").exists()) {
            showError(getString(R.string.disk_exists));
            return;
        }
        dialog()
            .setTitle(R.string.create_disk)
            .setMessage(R.string.create_disk_description)
            .setInput(getString(R.string.disk_capacity) + " · GiB", "64")
            .setNegativeButton(R.string.cancel, null)
            .setValidatedPositiveButton(R.string.create, (input, which) -> {
                try {
                    long bytes = DiskImages.bytesForGiB(input.getInput());
                    createDisk(bytes);
                    return true;
                } catch (IllegalArgumentException exception) {
                    input.setError(exception.getMessage());
                    return false;
                }
            }).show();
    }

    private void createDisk(long bytes) {
        setBusy(true);
        home.setStatus(getString(R.string.creating_disk));
        worker.execute(() -> {
            String failure = null;
            try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                LiveSnapshots.requireUnpaused(this);
                SystemSnapshots.requireReady(directory);
                DiskImages.createBlank(new File(directory, "windows.img"), bytes);
            } catch (IOException exception) {
                failure = exception.getMessage();
            }
            final String message = failure;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                setBusy(false);
                refresh();
                if (message != null) showError(message);
                else dialog()
                    .setTitle(R.string.disk_created)
                    .setMessage(R.string.disk_created_description)
                    .setPositiveButton(R.string.ok, null).show();
            });
        });
    }

    private void pick(String name) {
        importName = name;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.setType("*/*");
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        startActivityForResult(intent, PICK_FILE);
    }

    private void chooseExport() {
        List<String> names = new ArrayList<>();
        List<String> labels = new ArrayList<>();
        for (String name : EXPORT_NAMES) {
            File source = new File(directory, name);
            if (!source.isFile() || source.length() == 0) continue;
            names.add(name);
            labels.add(fileLabel(name) + " · " + name + " · " + Formatter.formatFileSize(this, source.length()));
        }
        if (names.isEmpty()) {
            showError(getString(R.string.export_missing));
            return;
        }
        dialog().setTitle(R.string.export_disk)
            .setItems(labels.toArray(new String[0]), (dialog, index) -> {
                String name = names.get(index);
                dialog().setTitle(fileLabel(name))
                    .setMessage(getString(R.string.export_help, name,
                        Formatter.formatFileSize(this, new File(directory, name).length())))
                    .setNegativeButton(R.string.cancel, null)
                    .setPositiveButton(R.string.export_choose_location, (confirmation, which) -> {
                        try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                            LiveSnapshots.requireUnpaused(this);
                            SystemSnapshots.requireReady(directory);
                        } catch (IOException exception) {
                            showError(exception.getMessage());
                            return;
                        }
                        exportName = name;
                        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
                        intent.setType("application/octet-stream");
                        intent.addCategory(Intent.CATEGORY_OPENABLE);
                        intent.putExtra(Intent.EXTRA_TITLE, name);
                        startActivityForResult(intent, EXPORT_FILE);
                    }).show();
            }).setNegativeButton(R.string.cancel, null).show();
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request == EXPORT_FILE) {
            String name = exportName;
            exportName = null;
            if (result == RESULT_OK && data != null && data.getData() != null &&
                java.util.Arrays.asList(EXPORT_NAMES).contains(name)) diskExport.start(directory, data.getData(), name);
            return;
        }
        if (request != PICK_FILE || result != RESULT_OK || data == null || data.getData() == null || importName == null) return;
        final Uri uri = data.getData();
        final String name = importName;
        File destination = new File(directory, name);
        if (destination.exists()) {
            dialog().setTitle(R.string.replace_title)
                .setMessage(getString(R.string.replace_message, fileLabel(name)))
                .setNegativeButton(R.string.cancel, null)
                .setPositiveButton(R.string.replace, (dialog, which) -> copy(uri, name)).show();
        } else {
            copy(uri, name);
        }
    }

    private void copy(Uri uri, String name) {
        setBusy(true);
        home.setStatus(getString(R.string.importing, fileLabel(name)));
        worker.execute(() -> {
            File temporary = new File(directory, name + ".importing");
            String failure = null;
            File destination = new File(directory, name);
            try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                if (uri == null && destination.exists()) {
                    File checkpoints = LiveSnapshots.directory(this);
                    if (checkpoints.exists()) {
                        String[] saved = checkpoints.list((folder, file) -> file.endsWith(".hvs"));
                        if (saved == null || saved.length != 0) return;
                    }
                    if (destination.length() != (3L << 20)) return;
                    byte[] hash = MessageDigest.getInstance("SHA-256").digest(Files.readAllBytes(destination.toPath()));
                    if (!OLD_BUNDLED_UEFI.equals(String.format(Locale.ROOT, "%064x", new BigInteger(1, hash))))
                        return;
                }
                LiveSnapshots.requireUnpaused(this);
                SystemSnapshots.requireReady(directory);
                if ("windows.img".equals(name) && DiskResize.pending(new File(directory, name)).exists())
                    throw new IOException("上次分区调整被中断，请先打开“浏览硬盘”恢复备份。");
                long size = -1;
                if (uri != null) {
                    try (Cursor cursor = getContentResolver().query(uri, new String[]{OpenableColumns.SIZE}, null, null, null)) {
                        if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0)) size = cursor.getLong(0);
                    }
                }
                if (size >= 0 && size > directory.getUsableSpace() - (64L << 20))
                    throw new IOException(getString(R.string.storage_insufficient));
                if ("code.fd".equals(name) && size > (64L << 20))
                    throw new IOException(getString(R.string.firmware_too_large));
                long copied = 0;
                long lastUpdate = 0;
                try (InputStream input = uri == null ? getAssets().open("firmware/QEMU_EFI.fd") : getContentResolver().openInputStream(uri);
                     FileOutputStream output = new FileOutputStream(temporary)) {
                    if (input == null) throw new IOException(getString(R.string.file_unreadable));
                    byte[] buffer = new byte[1 << 20];
                    int count;
                    while ((count = input.read(buffer)) != -1) {
                        if (Thread.currentThread().isInterrupted()) throw new IOException(getString(R.string.import_interrupted));
                        output.write(buffer, 0, count);
                        copied += count;
                        if ("code.fd".equals(name) && copied > (64L << 20))
                            throw new IOException(getString(R.string.firmware_too_large));
                        if (copied - lastUpdate >= (64L << 20)) {
                            lastUpdate = copied;
                            final long megabytes = copied >> 20;
                            runOnUiThread(() -> home.setStatus(getString(R.string.import_progress, fileLabel(name), megabytes)));
                        }
                    }
                    output.getFD().sync();
                }
                if (copied == 0) throw new IOException(getString(R.string.file_empty));
                try {
                    Files.move(temporary.toPath(), destination.toPath(),
                        StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                } catch (AtomicMoveNotSupportedException exception) {
                    Files.move(temporary.toPath(), destination.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
            } catch (Exception exception) {
                failure = exception.getMessage() == null ? exception.toString() : exception.getMessage();
                temporary.delete();
            } finally {
                final String message = failure;
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    setBusy(false);
                    refresh();
                    if (message != null) showError(message);
                });
            }
        });
    }

    private void startWindows() {
        File slot = LiveSnapshots.pauseFile(this);
        if (!slot.isFile()) {
            startVm(false, null);
            return;
        }
        dialog().setTitle(R.string.vm_paused_checkpoint)
            .setMessage(getString(R.string.vm_pause_saved_at, java.text.DateFormat.getDateTimeInstance().format(new java.util.Date(slot.lastModified()))))
            .setPositiveButton(R.string.vm_continue, (dialog, which) -> startVm(false, LiveSnapshots.PAUSE_SLOT))
            .setNeutralButton(R.string.vm_discard_pause, (dialog, which) ->
                dialog().setMessage(R.string.vm_discard_pause_help)
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.vm_discard_pause, (confirm, button) -> {
                        try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                            if (!slot.delete() && slot.exists())
                                throw new IOException(getString(R.string.remove_failed));
                            DiskFiles.syncDirectory(slot.getParent());
                        } catch (IOException exception) {
                            showError(exception.getMessage());
                            return;
                        }
                        startVm(false, null);
                    }).show())
            .setNegativeButton(android.R.string.cancel, null).show();
    }

    private void startVm(boolean firmwareOnly, String restore) {
        try { SystemSnapshots.requireReady(directory); }
        catch (IOException exception) { showError(exception.getMessage()); return; }
        boolean arm64 = false;
        for (String abi : Build.SUPPORTED_ABIS) arm64 |= "arm64-v8a".equals(abi);
        if (!arm64) {
            showError(getString(R.string.arm64_required));
            return;
        }
        int availableCores = CoreCount.maximum(Runtime.getRuntime().availableProcessors());
        if (availableCores < 4) {
            showError(getString(R.string.cpu_cores_required));
            return;
        }
        if (!new File(directory, "code.fd").isFile() ||
            (!firmwareOnly && !new File(directory, "windows.img").isFile())) {
            showError(getString(R.string.disk_required));
            return;
        }
        File checkpoints = LiveSnapshots.directory(this);
        if (!firmwareOnly && !checkpoints.isDirectory() && !checkpoints.mkdirs() && !checkpoints.isDirectory()) {
            showError(getString(R.string.storage_failed));
            return;
        }
        long megabytes = 1024;
        if (!firmwareOnly && restore == null) {
            try { megabytes = MemorySize.parse(home.getMemory()); }
            catch (IllegalArgumentException exception) {
                home.setMemoryError(getString(R.string.memory_invalid));
                home.setPage(1);
                return;
            }
            home.setMemoryError(null);
        }
        int coreCount;
        try {
            coreCount = restore == null ? CoreCount.parse(home.getCores(), availableCores) : 4;
        } catch (IllegalArgumentException exception) {
            home.setCoresError(getString(R.string.cpu_cores_range, 4, availableCores));
            home.setPage(1);
            return;
        }
        home.setCoresError(null);
        int jitMiB;
        try { jitMiB = JitSize.parse(home.getJit()); }
        catch (IllegalArgumentException exception) {
            home.setJitError(getString(R.string.jit_invalid));
            home.setPage(1);
            return;
        }
        home.setJitError(null);
        saveSettings();
        Intent intent = new Intent(this, VmActivity.class);
        intent.putExtra("directory", directory.getAbsolutePath());
        intent.putExtra("memory", megabytes);
        intent.putExtra("cores", coreCount);
        intent.putExtra("jitMiB", jitMiB);
        try {
            intent.putExtra("jitCpuAffinity", CpuAffinity.normalized(
                getPreferences(MODE_PRIVATE).getString("jitCpuAffinity", "")));
        } catch (IllegalArgumentException invalid) { showError(invalid.getMessage()); return; }
        intent.putExtra("firmwareOnly", firmwareOnly);
        intent.putExtra("restoreSnapshot", restore);
        intent.putExtra(GpuProtocol.EXTRA, GpuProtocol.parse(gpuProtocol));
        intent.putExtra("guestRefreshHz", guestRefreshHz());
        startActivity(intent);
    }

    private void updateMemoryHint() {
        ActivityManager.MemoryInfo info = new ActivityManager.MemoryInfo();
        getSystemService(ActivityManager.class).getMemoryInfo(info);
        String capacity = "";
        try { capacity = String.format(Locale.getDefault(), "%.2f GiB · ", MemorySize.parse(home.getMemory()) / 1024.0); }
        catch (IllegalArgumentException ignored) {}
        home.setMemoryHint(capacity + getString(R.string.memory_available,
            Formatter.formatFileSize(this, info.availMem), Formatter.formatFileSize(this, info.totalMem)));
    }

    private void saveSettings() {
        if (home == null) return;
        android.content.SharedPreferences saved = getPreferences(MODE_PRIVATE);
        android.content.SharedPreferences.Editor editor = saved.edit();
        String[] keys = {"memoryMiB", "cores", "jitMiB"};
        String[] inputs = {home.getMemory(), home.getCores(), home.getJit()};
        boolean changed = false;
        for (int i = 0; i < keys.length; i++) {
            try {
                String text = inputs[i];
                long value = i == 0 ? MemorySize.parse(text) :
                    i == 1 ? CoreCount.parse(text, 8) : JitSize.parse(text);
                String normalized = Long.toString(value);
                if (!normalized.equals(saved.getString(keys[i], null))) {
                    editor.putString(keys[i], normalized);
                    changed = true;
                }
            } catch (IllegalArgumentException ignored) {}
        }
        if (changed) editor.apply();
    }

    @Override protected void onPause() {
        saveSettings();
        super.onPause();
    }

    @Override protected void onResume() {
        super.onResume();
        updateOverlayPermission();
        if (home != null) {
            if (!exporting) refresh();
            updateMemoryHint();
        }
    }

    @Override protected void onSaveInstanceState(Bundle saved) {
        if (home != null) {
            saved.putInt("homePage", home.getPage());
            saved.putString("homeMemory", home.getMemory());
            saved.putString("homeCores", home.getCores());
            saved.putString("homeJit", home.getJit());
        }
        saved.putString("importName", importName);
        saved.putString("exportName", exportName);
        super.onSaveInstanceState(saved);
    }

    @Override public void onBackPressed() {
        if (!exporting) { super.onBackPressed(); return; }
        dialog().setMessage(R.string.export_cancel_question)
            .setNegativeButton(R.string.export_keep_waiting, null)
            .setPositiveButton(R.string.export_cancel, (dialog, which) -> diskExport.cancel()).show();
    }

    private void showError(String message) {
        dialog().setTitle(R.string.error_title).setMessage(message)
            .setPositiveButton(R.string.ok, null).show();
    }

    private HomeDialogBuilder dialog() {
        return new HomeDialogBuilder(this, home);
    }

    @Override protected void onDestroy() {
        worker.shutdownNow();
        super.onDestroy();
    }
}
