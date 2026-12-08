package org.windowsios.android;

import android.content.Context;
import androidx.appcompat.app.AppCompatActivity;
import java.io.File;
import java.io.IOException;
import java.text.DateFormat;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.function.Consumer;

final class LiveSnapshots {
    static final String PAUSE_SLOT = "paused";

    static File directory(Context context) {
        return new File(context.getFilesDir(), "live-snapshots");
    }

    static File pauseFile(Context context) {
        return new File(directory(context), PAUSE_SLOT + ".hvs");
    }

    // Call with the system disk lock held.
    static void requireUnpaused(Context context) throws IOException {
        if (pauseFile(context).exists())
            throw new IOException(context.getString(R.string.vm_pause_disk_protected));
    }

    static void choose(AppCompatActivity activity, HomeUiState home, Consumer<String> restore) {
        File[] files = directory(activity).listFiles((dir, name) ->
            name.matches("[0-9a-f-]{36}\\.hvs"));
        if (files == null || files.length == 0) {
            new HomeDialogBuilder(activity, home).setMessage(R.string.live_snapshot_empty)
                .setPositiveButton(R.string.ok, null).show();
            return;
        }
        Arrays.sort(files, Comparator.comparingLong(File::lastModified).reversed());
        DateFormat format = DateFormat.getDateTimeInstance(DateFormat.MEDIUM, DateFormat.MEDIUM);
        String[] labels = Arrays.stream(files).map(file ->
            format.format(new Date(file.lastModified()))).toArray(String[]::new);
        new HomeDialogBuilder(activity, home).setTitle(R.string.live_snapshot_restore)
            .setItems(labels, (dialog, index) -> {
                File file = files[index];
                HomeDialogBuilder action = new HomeDialogBuilder(activity, home)
                    .setTitle(labels[index])
                    .setPositiveButton(R.string.live_snapshot_restore, (confirmation, which) ->
                        restore.accept(file.getName().substring(0, 36)))
                    .setNegativeButton(android.R.string.cancel, null)
                    .setNeutralButton(R.string.disk_delete, (confirmation, which) ->
                        new HomeDialogBuilder(activity, home).setMessage(
                            activity.getString(R.string.snapshot_delete_warning, labels[index]))
                            .setNegativeButton(android.R.string.cancel, null)
                            .setPositiveButton(R.string.disk_delete, (confirmed, button) -> {
                                if (!file.delete()) new HomeDialogBuilder(activity, home)
                                    .setMessage(R.string.remove_failed).setPositiveButton(R.string.ok, null).show();
                            }).show());
                action.show();
            }).setNegativeButton(android.R.string.cancel, null).show();
    }
}
