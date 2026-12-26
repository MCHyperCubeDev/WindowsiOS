package org.windowsios.android;

import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.text.format.Formatter;
import android.text.InputType;
import android.view.View;
import android.view.WindowManager;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class DiskBrowserActivity extends AppCompatActivity {
    private static final int IMPORT = 20, EXPORT = 21;
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final ArrayList<PartitionTable.Partition> partitions = new ArrayList<>();
    private final ArrayList<DiskFiles.Entry> entries = new ArrayList<>();
    private DiskFiles disk;
    private File image;
    private PartitionTable.Partition selected;
    private String path = "/", exportPath, importDirectory;
    private boolean writable, busy, updatingSwitch;
    private volatile boolean partitionChange;
    private android.view.MenuItem capacityMenu;
    private volatile boolean cancelled, destroyed;
    private TextView location, status;
    private ListView list;
    private MaterialSwitch mode;
    private MaterialButton up, importButton, mkdir, retry;
    private long lastProgress;

    interface Task { void run() throws Exception; }
    interface NamedTask { void run(String name) throws Exception; }
    interface LockedTask { void run(DiskFiles.Lock lock) throws Exception; }
    interface SizeTask { void run(long bytes) throws Exception; }

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        File storage = getExternalFilesDir(null);
        image = new File(new File(storage == null ? getFilesDir() : storage, "vm"), "windows.img");
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        setContentView(root);
        SystemBars.avoid(this, root);
        MaterialToolbar toolbar = new MaterialToolbar(this);
        toolbar.setTitle(R.string.browse_disk);
        toolbar.setSubtitle(R.string.disk_browser_subtitle);
        toolbar.setNavigationIcon(androidx.appcompat.R.drawable.abc_ic_ab_back_material);
        toolbar.setNavigationContentDescription(R.string.back);
        toolbar.setNavigationOnClickListener(view -> onBackPressed());
        capacityMenu = toolbar.getMenu().add(R.string.disk_capacity_manage);
        capacityMenu.setOnMenuItemClickListener(item -> { showCapacityMenu(); return true; });
        root.addView(toolbar);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int padding = (int)(16 * getResources().getDisplayMetrics().density);
        content.setPadding(padding, 0, padding, 0);
        root.addView(content);
        mode = new MaterialSwitch(this);
        mode.setText(R.string.disk_write_mode);
        content.addView(mode);
        location = new TextView(this);
        location.setTextIsSelectable(true);
        location.setPadding(0, padding / 2, 0, padding / 2);
        content.addView(location);
        LinearLayout actions = new LinearLayout(this);
        content.addView(actions);
        up = action(actions, R.string.disk_up, () -> navigateUp());
        importButton = action(actions, R.string.disk_import, () -> pickImport());
        mkdir = action(actions, R.string.disk_mkdir, () ->
            askName(getString(R.string.disk_mkdir), "", name -> disk.mkdir(DiskPath.child(path, name))));
        retry = action(actions, R.string.disk_refresh, () -> {
            if (disk == null) openDisk(false);
            else execute(getString(R.string.disk_loading), () -> reload());
        });
        status = new TextView(this);
        status.setPadding(0, padding / 2, 0, padding / 2);
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        content.addView(status);
        list = new ListView(this);
        list.setClipToPadding(false);
        list.setPadding(0, 0, 0, padding);
        root.addView(list, new LinearLayout.LayoutParams(-1, 0, 1));
        list.setOnItemClickListener((parent, view, position, id) -> openItem(position));
        list.setOnItemLongClickListener((parent, view, position, id) -> {
            if (!busy && selected != null) { showActions(entries.get(position)); return true; }
            return false;
        });
        mode.setOnCheckedChangeListener((button, checked) -> {
            if (updatingSwitch) return;
            updateSwitch();
            if (checked) {
                new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_enable_write)
                    .setMessage(R.string.disk_write_warning)
                    .setNegativeButton(R.string.cancel, null)
                    .setPositiveButton(R.string.disk_enable_write, (dialog, which) -> openDisk(true)).show();
            } else openDisk(false);
        });
        if (saved != null) {
            exportPath = saved.getString("exportPath");
            importDirectory = saved.getString("importDirectory");
        }
        openDisk(false);
    }

    private MaterialButton action(LinearLayout parent, int title, Runnable callback) {
        MaterialButton button = new MaterialButton(this);
        button.setText(title);
        button.setTextSize(13);
        button.setMinWidth(0);
        button.setPadding(0, 0, 0, 0);
        button.setOnClickListener(view -> callback.run());
        parent.addView(button, new LinearLayout.LayoutParams(0, -2, 1));
        return button;
    }

    private void openDisk(boolean targetWritable) {
        execute(getString(R.string.disk_loading), () -> {
            PartitionTable.Partition previous = selected;
            String previousPath = path;
            DiskFiles old = disk;
            disk = null;
            writable = false;
            if (old != null) old.close();
            try {
                if (SystemSnapshots.pending(image.getParentFile()).exists())
                    throw new IOException("上次快照恢复被中断，请先打开“系统快照”完成恢复保护。");
                if (DiskResize.pending(image).exists()) {
                    try (DiskFiles.Lock lock = new DiskFiles.Lock(image)) {
                        LiveSnapshots.requireUnpaused(this);
                        DiskResize.restore(image);
                    }
                }
                disk = new DiskFiles(image, targetWritable ? LiveSnapshots.pauseFile(this) : null);
                partitions.clear();
                partitions.addAll(PartitionTable.read(image));
                writable = targetWritable;
                if (previous != null) {
                    disk.select(previous);
                    selected = previous;
                    path = previousPath;
                }
                reload();
            } catch (Exception failure) {
                DiskFiles failed = disk;
                disk = null;
                writable = false;
                selected = null;
                path = "/";
                if (failed != null) failed.close();
                if (targetWritable && !destroyed) {
                    disk = new DiskFiles(image, null);
                    partitions.clear();
                    partitions.addAll(PartitionTable.read(image));
                    reload();
                }
                throw failure;
            }
        });
    }

    private void reload() throws IOException {
        entries.clear();
        if (selected != null) entries.addAll(disk.list(path));
    }

    private void execute(String message, Task task) {
        if (busy || destroyed) return;
        busy = true;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        cancelled = false;
        lastProgress = 0;
        status.setText(message);
        controls();
        worker.execute(() -> {
            String error = null;
            try { task.run(); }
            catch (Exception failure) {
                error = failure.getMessage() == null ? failure.toString() : failure.getMessage();
            }
            final String failure = error;
            runOnUiThread(() -> {
                if (destroyed) return;
                busy = false;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                render();
                if (failure != null) showError(failure);
            });
        });
    }

    private void render() {
        ArrayList<String> labels = new ArrayList<>();
        if (selected == null) {
            location.setText(R.string.disk_partition_list);
            for (PartitionTable.Partition partition : partitions)
                labels.add(partition.name + "\n" + partition.type + " · " +
                    (partition.filesystem.isEmpty() ? getString(R.string.disk_unknown_fs) : partition.filesystem) +
                    " · " + Formatter.formatFileSize(this, partition.length));
        } else {
            location.setText(selected.name + "  " + path);
            for (DiskFiles.Entry entry : entries)
                labels.add((entry.directory ? "▸ " : "") + entry.name + "\n" +
                    (entry.directory ? getString(R.string.disk_folder) :
                    entry.size < 0 ? "—" : Formatter.formatFileSize(this, entry.size)));
        }
        list.setAdapter(new ArrayAdapter<String>(this, android.R.layout.simple_list_item_2, android.R.id.text1, labels) {
            @Override public View getView(int position, View convertView, android.view.ViewGroup parent) {
                View view = super.getView(position, convertView, parent);
                String label = getItem(position);
                int separator = label.lastIndexOf('\n');
                ((TextView)view.findViewById(android.R.id.text1)).setText(label.substring(0, separator));
                ((TextView)view.findViewById(android.R.id.text2)).setText(label.substring(separator + 1));
                return view;
            }
        });
        status.setText(disk == null ? getString(R.string.disk_open_failed) :
            labels.isEmpty() ? getString(selected == null ? R.string.disk_no_partitions : R.string.disk_empty_folder) :
            getString(writable ? R.string.disk_writable_status : R.string.disk_readonly_status, labels.size()));
        controls();
    }

    private void controls() {
        boolean ready = !busy && disk != null;
        list.setEnabled(ready);
        mode.setEnabled(ready);
        capacityMenu.setEnabled(ready);
        up.setEnabled(ready && selected != null);
        retry.setEnabled(!busy);
        importButton.setEnabled(ready && writable && selected != null);
        mkdir.setEnabled(ready && writable && selected != null);
        updateSwitch();
    }

    private void updateSwitch() {
        updatingSwitch = true;
        mode.setChecked(writable);
        updatingSwitch = false;
    }

    private void openItem(int position) {
        if (busy) return;
        if (selected == null) {
            PartitionTable.Partition partition = partitions.get(position);
            execute(getString(R.string.disk_loading), () -> {
                disk.select(partition);
                ArrayList<DiskFiles.Entry> children = disk.list("/");
                selected = partition;
                path = "/";
                entries.clear();
                entries.addAll(children);
            });
        } else {
            DiskFiles.Entry entry = entries.get(position);
            if (!entry.directory) { showActions(entry); return; }
            String destination = child(entry.name);
            execute(getString(R.string.disk_loading), () -> {
                ArrayList<DiskFiles.Entry> children = disk.list(destination);
                path = destination;
                entries.clear();
                entries.addAll(children);
            });
        }
    }

    private String child(String name) { return "/".equals(path) ? "/" + name : path + "/" + name; }

    private void navigateUp() {
        if ("/".equals(path)) {
            selected = null;
            entries.clear();
            render();
        } else {
            String destination = DiskPath.parent(path);
            execute(getString(R.string.disk_loading), () -> {
                ArrayList<DiskFiles.Entry> children = disk.list(destination);
                path = destination;
                entries.clear();
                entries.addAll(children);
            });
        }
    }

    private void showActions(DiskFiles.Entry entry) {
        ArrayList<String> actions = new ArrayList<>();
        if (!entry.directory) actions.add(getString(R.string.disk_export));
        if (writable) {
            actions.add(getString(R.string.disk_rename));
            actions.add(getString(R.string.disk_delete));
        }
        if (actions.isEmpty()) return;
        new MaterialAlertDialogBuilder(this).setTitle(entry.name)
            .setItems(actions.toArray(new String[0]), (dialog, which) -> {
                String action = actions.get(which);
                String source = child(entry.name);
                if (action.equals(getString(R.string.disk_export))) {
                    exportPath = source;
                    Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
                    intent.addCategory(Intent.CATEGORY_OPENABLE);
                    intent.setType("application/octet-stream");
                    intent.putExtra(Intent.EXTRA_TITLE, entry.name);
                    startActivityForResult(intent, EXPORT);
                } else if (action.equals(getString(R.string.disk_rename))) {
                    askName(getString(R.string.disk_rename), entry.name,
                        name -> disk.rename(source, DiskPath.child(path, name)));
                } else {
                    new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_delete)
                        .setMessage(getString(R.string.disk_delete_warning, entry.name))
                        .setNegativeButton(R.string.cancel, null)
                        .setPositiveButton(R.string.disk_delete, (confirm, button) ->
                            execute(getString(R.string.disk_saving), () -> { disk.delete(source); reload(); })).show();
                }
            }).show();
    }

    private void askName(String title, String initial, NamedTask task) {
        TextInputLayout field = new TextInputLayout(this);
        int padding = (int)(24 * getResources().getDisplayMetrics().density);
        field.setPadding(padding, padding / 2, padding, 0);
        field.setHint(getString(R.string.disk_name));
        TextInputEditText input = new TextInputEditText(field.getContext());
        input.setSingleLine(true);
        input.setText(initial);
        field.addView(input);
        AlertDialog dialog = new MaterialAlertDialogBuilder(this).setTitle(title).setView(field)
            .setNegativeButton(R.string.cancel, null).setPositiveButton(R.string.ok, null).show();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
            String name = input.getText().toString();
            try { DiskPath.child(path, name); }
            catch (IllegalArgumentException failure) { field.setError(failure.getMessage()); return; }
            dialog.dismiss();
            execute(getString(R.string.disk_saving), () -> { task.run(name); reload(); });
        });
        input.selectAll();
    }

    private void pickImport() {
        importDirectory = path;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, IMPORT);
    }

    private void showCapacityMenu() {
        String[] options = {getString(R.string.disk_expand), getString(R.string.disk_resize_partition),
            getString(R.string.disk_restore_backup), getString(R.string.disk_delete_backup)};
        new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_capacity_manage)
            .setItems(options, (dialog, which) -> {
                if (!writable) { showError(getString(R.string.disk_write_required)); return; }
                if (which == 0) {
                    askSize(getString(R.string.disk_expand), getString(R.string.disk_expand_help,
                        Formatter.formatFileSize(this, image.length())), "GiB",
                        Long.toString((image.length() >> 30) + 16), bytes ->
                            diskOperation(lock -> DiskResize.expand(image, bytes)));
                } else if (which == 1) {
                    if (selected == null) { showError(getString(R.string.disk_select_partition_first)); return; }
                    PartitionTable.Partition partition = selected;
                    execute(getString(R.string.disk_loading), () -> {
                        long maximum = DiskResize.maximum(image, partition);
                        runOnUiThread(() -> {
                            if (!destroyed) askSize(getString(R.string.disk_resize_partition),
                                getString(R.string.disk_resize_help, Formatter.formatFileSize(this, partition.length),
                                    Long.toString(maximum >> 20)), "MiB", Long.toString(partition.length >> 20),
                                bytes -> diskOperation(lock -> resizePartition(lock, partition, bytes)));
                        });
                    });
                } else if (which == 2) {
                    if (!DiskResize.backup(image).exists()) { showError(getString(R.string.disk_no_backup)); return; }
                    new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_restore_backup)
                        .setMessage(R.string.disk_restore_warning).setNegativeButton(R.string.cancel, null)
                        .setPositiveButton(R.string.disk_restore_backup, (confirm, button) ->
                            diskOperation(lock -> DiskResize.restore(image))).show();
                } else {
                    if (!DiskResize.backup(image).exists()) { showError(getString(R.string.disk_no_backup)); return; }
                    new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_delete_backup)
                        .setMessage(R.string.disk_delete_backup_warning).setNegativeButton(R.string.cancel, null)
                        .setPositiveButton(R.string.disk_delete, (confirm, button) ->
                            diskOperation(lock -> java.nio.file.Files.delete(DiskResize.backup(image).toPath()))).show();
                }
            }).show();
    }

    private void askSize(String title, String description, String unit, String initial, SizeTask task) {
        TextInputLayout field = new TextInputLayout(this);
        int padding = (int)(24 * getResources().getDisplayMetrics().density);
        field.setPadding(padding, padding / 2, padding, 0);
        field.setHint(getString(R.string.disk_new_size));
        field.setSuffixText(unit);
        TextInputEditText input = new TextInputEditText(field.getContext());
        input.setInputType(InputType.TYPE_CLASS_NUMBER);
        input.setSingleLine(true);
        input.setText(initial);
        field.addView(input);
        AlertDialog dialog = new MaterialAlertDialogBuilder(this).setTitle(title).setMessage(description).setView(field)
            .setNegativeButton(R.string.cancel, null).setPositiveButton(R.string.disk_apply_size, null).show();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
            try {
                long amount = Long.parseLong(input.getText().toString().trim());
                if (amount <= 0) throw new IllegalArgumentException();
                long bytes = Math.multiplyExact(amount, "GiB".equals(unit) ? 1L << 30 : 1L << 20);
                dialog.dismiss();
                task.run(bytes);
            } catch (IllegalArgumentException | ArithmeticException failure) {
                field.setError(getString(R.string.disk_invalid_size));
            } catch (Exception failure) { showError(failure.getMessage()); }
        });
        input.selectAll();
    }

    private void diskOperation(LockedTask task) {
        partitionChange = true;
        execute(getString(R.string.disk_saving), () -> {
            DiskFiles old = disk;
            disk = null;
            writable = false;
            selected = null;
            path = "/";
            try {
                if (old != null) old.close();
                try (DiskFiles.Lock lock = new DiskFiles.Lock(image)) {
                    LiveSnapshots.requireUnpaused(this);
                    task.run(lock);
                }
            } finally {
                partitionChange = false;
                if (!destroyed && !DiskResize.pending(image).exists()) {
                    disk = new DiskFiles(image, null);
                    partitions.clear();
                    partitions.addAll(PartitionTable.read(image));
                    reload();
                }
            }
        });
    }

    private void resizePartition(DiskFiles.Lock lock, PartitionTable.Partition partition, long bytes) throws IOException {
        DiskResize.resize(image, partition, bytes,
            (source, destination) -> {
                updateStatus(R.string.disk_backing_up);
                DiskFiles.copyImage(source.getAbsolutePath(), destination.getAbsolutePath(), this::progress);
            },
            (offset, available, target, check) -> {
                updateStatus(check ? R.string.disk_checking_ntfs : R.string.disk_resizing);
                File log = new File(image.getParentFile(), "ntfsresize.log");
                int result = DiskFiles.runResizeTool(new File(getApplicationInfo().nativeLibraryDir, "libntfsresize.so").getAbsolutePath(),
                    image.getAbsolutePath(), offset, available, target, check, lock.descriptor(), log.getAbsolutePath());
                if (result != 0) {
                    String details = "";
                    if (log.isFile()) {
                        try (java.io.RandomAccessFile input = new java.io.RandomAccessFile(log, "r")) {
                            long start = Math.max(0, input.length() - 4096);
                            input.seek(start);
                            byte[] tail = new byte[(int)(input.length() - start)];
                            input.readFully(tail);
                            details = new String(tail, java.nio.charset.StandardCharsets.UTF_8);
                        }
                    }
                    throw new IOException(getString(R.string.disk_resize_failed) + "\n\n" + details);
                }
            });
        runOnUiThread(() -> {
            if (!destroyed) new MaterialAlertDialogBuilder(this).setTitle(R.string.disk_resize_done)
                .setMessage(R.string.disk_resize_done_help).setPositiveButton(R.string.ok, null).show();
        });
    }

    private void updateStatus(int text) {
        runOnUiThread(() -> { if (!destroyed) status.setText(text); });
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (request == IMPORT && importDirectory != null) {
            String name = "导入的文件";
            try (Cursor cursor = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0)) name = cursor.getString(0);
            } catch (Exception failure) { showError(failure.getMessage()); return; }
            final String destination = importDirectory;
            askName(getString(R.string.disk_import), name, chosenName -> {
                if (!writable || selected == null) throw new IOException(getString(R.string.disk_import_mode_required));
                try (ParcelFileDescriptor input = getContentResolver().openFileDescriptor(uri, "r")) {
                    if (input == null) throw new IOException(getString(R.string.file_unreadable));
                    disk.importFile(DiskPath.child(destination, chosenName), input.getFd(), this::progress);
                    runOnUiThread(() -> Toast.makeText(this, R.string.disk_import_done, Toast.LENGTH_LONG).show());
                }
            });
        } else if (request == EXPORT && exportPath != null) {
            final String source = exportPath;
            execute(getString(R.string.disk_exporting), () -> {
                boolean complete = false;
                try (ParcelFileDescriptor output = getContentResolver().openFileDescriptor(uri, "wt")) {
                    if (output == null) throw new IOException(getString(R.string.file_unreadable));
                    disk.exportFile(source, output.getFd(), this::progress);
                    output.checkError();
                    complete = true;
                } finally {
                    if (!complete) {
                        try { DocumentsContract.deleteDocument(getContentResolver(), uri); }
                        catch (Exception ignored) { }
                    }
                }
                runOnUiThread(() -> Toast.makeText(this, R.string.disk_export_done, Toast.LENGTH_LONG).show());
            });
        }
    }

    private boolean progress(long bytes) {
        if (destroyed || cancelled) return false;
        long now = SystemClock.uptimeMillis();
        if (now - lastProgress > 250) {
            lastProgress = now;
            runOnUiThread(() -> {
                if (!destroyed) status.setText(getString(R.string.disk_transfer_progress, Formatter.formatFileSize(this, bytes)));
            });
        }
        return true;
    }

    private void showError(String message) {
        new MaterialAlertDialogBuilder(this).setTitle(R.string.error_title).setMessage(message)
            .setPositiveButton(R.string.ok, null).show();
    }

    @Override public void onBackPressed() {
        if (busy && partitionChange) {
            Toast.makeText(this, R.string.disk_resize_wait, Toast.LENGTH_LONG).show();
        } else if (busy) {
            new MaterialAlertDialogBuilder(this).setMessage(R.string.disk_cancel_transfer)
                .setNegativeButton(R.string.cancel, null)
                .setPositiveButton(R.string.close, (dialog, which) -> { cancelled = true; finish(); }).show();
        } else if (selected != null) navigateUp();
        else finish();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        state.putString("exportPath", exportPath);
        state.putString("importDirectory", importDirectory);
        super.onSaveInstanceState(state);
    }

    @Override protected void onDestroy() {
        destroyed = true;
        cancelled = true;
        worker.execute(() -> {
            if (disk != null) {
                try { disk.close(); }
                catch (IOException failure) { android.util.Log.e("DiskBrowser", "Failed to close disk", failure); }
                disk = null;
            }
        });
        worker.shutdown();
        super.onDestroy();
    }
}
