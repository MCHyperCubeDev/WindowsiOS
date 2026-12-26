package org.windowsios.android;

import android.os.Bundle;
import android.os.SystemClock;
import android.text.InputType;
import android.text.format.Formatter;
import android.view.View;
import android.view.WindowManager;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;
import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.io.File;
import java.io.IOException;
import java.text.DateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class SnapshotActivity extends AppCompatActivity {
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final ArrayList<SystemSnapshots.Entry> entries = new ArrayList<>();
    private File directory;
    private SystemSnapshots snapshots;
    private TextView status;
    private ListView list;
    private MaterialButton create, refresh;
    private boolean busy;
    private volatile boolean destroyed;
    private long lastProgress;

    interface Task { void run() throws IOException; }

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        File storage = getExternalFilesDir(null);
        directory = new File(storage == null ? getFilesDir() : storage, "vm");
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        setContentView(root);
        SystemBars.avoid(this, root);
        MaterialToolbar toolbar = new MaterialToolbar(this);
        toolbar.setTitle(R.string.system_snapshots);
        toolbar.setSubtitle(R.string.snapshot_subtitle);
        toolbar.setNavigationIcon(androidx.appcompat.R.drawable.abc_ic_ab_back_material);
        toolbar.setNavigationContentDescription(R.string.back);
        toolbar.setNavigationOnClickListener(view -> onBackPressed());
        root.addView(toolbar);
        int padding = (int)(16 * getResources().getDisplayMetrics().density);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(padding, 0, padding, 0);
        root.addView(content);
        TextView description = new TextView(this);
        description.setText(R.string.snapshot_help);
        content.addView(description);
        LinearLayout actions = new LinearLayout(this);
        content.addView(actions);
        create = new MaterialButton(this);
        create.setText(R.string.snapshot_create);
        create.setOnClickListener(view -> askName());
        actions.addView(create, new LinearLayout.LayoutParams(0, -2, 1));
        refresh = new MaterialButton(this, null, com.google.android.material.R.attr.materialButtonOutlinedStyle);
        refresh.setText(R.string.disk_refresh);
        refresh.setOnClickListener(view -> execute(this::recover, null));
        actions.addView(refresh, new LinearLayout.LayoutParams(0, -2, 1));
        status = new TextView(this);
        status.setPadding(0, padding / 2, 0, padding / 2);
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        content.addView(status);
        list = new ListView(this);
        root.addView(list, new LinearLayout.LayoutParams(-1, 0, 1));
        list.setOnItemClickListener((parent, view, position, id) -> choose(entries.get(position)));
        snapshots = new SystemSnapshots(directory, new SystemSnapshots.Storage() {
            @Override public void copy(File source, File destination) throws IOException {
                DiskFiles.copyImage(source.getAbsolutePath(), destination.getAbsolutePath(), bytes -> {
                    progressText(getString(R.string.snapshot_copying), bytes);
                    return false;
                });
            }
            @Override public void sync(File folder) throws IOException { DiskFiles.syncDirectory(folder.getAbsolutePath()); }
            @Override public void progress(String operation, long bytes) { progressText(operation, bytes); }
        });
        execute(this::recover, null);
    }

    private void recover() throws IOException {
        if (SystemSnapshots.pending(directory).exists()) LiveSnapshots.requireUnpaused(this);
        snapshots.recover();
    }

    private void progressText(String operation, long bytes) {
        long now = SystemClock.uptimeMillis();
        if (now - lastProgress < 300) return;
        lastProgress = now;
        String text = operation + " · " + Formatter.formatFileSize(this, bytes);
        runOnUiThread(() -> { if (!destroyed) status.setText(text); });
    }

    private void askName() {
        if (busy) return;
        TextInputLayout field = new TextInputLayout(this);
        int padding = (int)(24 * getResources().getDisplayMetrics().density);
        field.setPadding(padding, 0, padding, 0);
        field.setHint(getString(R.string.snapshot_name));
        TextInputEditText name = new TextInputEditText(field.getContext());
        name.setInputType(InputType.TYPE_CLASS_TEXT);
        name.setSingleLine(true);
        name.setText(DateFormat.getDateTimeInstance().format(new Date()));
        field.addView(name);
        androidx.appcompat.app.AlertDialog dialog = new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.snapshot_create).setMessage(R.string.snapshot_create_help).setView(field)
            .setNegativeButton(R.string.cancel, null).setPositiveButton(R.string.create, null).show();
        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener(view -> {
            String text = name.getText().toString().trim();
            if (text.isEmpty() || text.length() > 100) { field.setError(getString(R.string.snapshot_invalid_name)); return; }
            dialog.dismiss();
            execute(() -> snapshots.create(text), getString(R.string.snapshot_created));
        });
    }

    private void choose(SystemSnapshots.Entry entry) {
        if (busy) return;
        new MaterialAlertDialogBuilder(this).setTitle(entry.name)
            .setItems(new String[]{getString(R.string.snapshot_restore), getString(R.string.disk_delete)}, (dialog, choice) ->
                new MaterialAlertDialogBuilder(this).setTitle(choice == 0 ? R.string.snapshot_restore : R.string.disk_delete)
                    .setMessage(getString(choice == 0 ? R.string.snapshot_restore_warning : R.string.snapshot_delete_warning, entry.name))
                    .setNegativeButton(R.string.cancel, null)
                    .setPositiveButton(choice == 0 ? R.string.snapshot_restore : R.string.disk_delete, (confirmation, which) ->
                        execute(() -> {
                            if (choice == 0) {
                                LiveSnapshots.requireUnpaused(this);
                                snapshots.restore(entry);
                            } else snapshots.delete(entry);
                        }, getString(choice == 0 ? R.string.snapshot_restored : R.string.snapshot_deleted))).show())
            .show();
    }

    private void execute(Task task, String success) {
        if (busy || destroyed) return;
        busy = true;
        create.setEnabled(false);
        refresh.setEnabled(false);
        list.setEnabled(false);
        status.setText(R.string.snapshot_working);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        worker.execute(() -> {
            String failure = null;
            ArrayList<SystemSnapshots.Entry> result = new ArrayList<>();
            try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                task.run();
                result.addAll(snapshots.list());
            } catch (IOException | RuntimeException exception) {
                failure = exception.getMessage() == null ? exception.toString() : exception.getMessage();
            }
            final String error = failure;
            runOnUiThread(() -> {
                if (destroyed) return;
                busy = false;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                create.setEnabled(error == null);
                refresh.setEnabled(true);
                list.setEnabled(error == null);
                entries.clear();
                entries.addAll(result);
                ArrayList<String> labels = new ArrayList<>();
                for (SystemSnapshots.Entry entry : entries)
                    labels.add(entry.name + "\n" + DateFormat.getDateTimeInstance().format(new Date(entry.created))
                        + " · " + Formatter.formatFileSize(this, entry.bytes));
                list.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_list_item_1, labels));
                status.setText(error != null ? error : success != null ? success :
                    getString(entries.isEmpty() ? R.string.snapshot_empty : R.string.snapshot_ready));
                if (error != null) new MaterialAlertDialogBuilder(this).setTitle(R.string.error_title)
                    .setMessage(error).setPositiveButton(R.string.ok, null).show();
            });
        });
    }

    @Override public void onBackPressed() {
        if (busy) Toast.makeText(this, R.string.snapshot_wait, Toast.LENGTH_LONG).show();
        else super.onBackPressed();
    }

    @Override protected void onDestroy() {
        destroyed = true;
        worker.shutdown();
        super.onDestroy();
    }
}
