package org.windowsios.android;

import android.app.Application;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.text.format.Formatter;

import androidx.lifecycle.AndroidViewModel;
import androidx.lifecycle.LiveData;
import androidx.lifecycle.MutableLiveData;

import java.io.File;
import java.io.IOException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class DiskExportViewModel extends AndroidViewModel {
    static final class Status {
        final boolean running;
        final String message, error;

        Status(boolean running, String message, String error) {
            this.running = running;
            this.message = message;
            this.error = error;
        }
    }

    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final MutableLiveData<Status> status = new MutableLiveData<>();
    private final ExecutorService closer = Executors.newSingleThreadExecutor();
    private volatile boolean cancelled;
    private volatile ParcelFileDescriptor activeOutput;

    public DiskExportViewModel(Application application) { super(application); }

    LiveData<Status> status() { return status; }
    void cancel() {
        cancelled = true;
        ParcelFileDescriptor descriptor = activeOutput;
        if (descriptor != null) closer.execute(() -> {
            try { descriptor.closeWithError(getApplication().getString(R.string.export_cancelled)); }
            catch (IOException ignored) {}
        });
    }
    void consumeResult() { status.setValue(null); }

    void start(File directory, Uri uri, String name) {
        Status current = status.getValue();
        if (current != null && current.running) return;
        Application context = getApplication();
        cancelled = false;
        status.setValue(new Status(true, context.getString(R.string.exporting_file, name), null));
        worker.execute(() -> {
            String failure = null;
            try (DiskFiles.Lock lock = new DiskFiles.Lock(new File(directory, "windows.img"))) {
                LiveSnapshots.requireUnpaused(context);
                SystemSnapshots.requireReady(directory);
                File source = new File(directory, name);
                if (!source.isFile() || source.length() == 0)
                    throw new IOException(context.getString(R.string.export_missing));
                long[] lastUpdate = {0};
                ParcelFileDescriptor descriptor = context.getContentResolver().openFileDescriptor(uri, "wt");
                if (descriptor == null) throw new IOException(context.getString(R.string.export_not_writable));
                try (ParcelFileDescriptor.AutoCloseOutputStream output =
                         new ParcelFileDescriptor.AutoCloseOutputStream(descriptor)) {
                    activeOutput = descriptor;
                    if (cancelled) throw new IOException(context.getString(R.string.export_cancelled));
                    DiskImages.export(source, output, (copied, total) -> {
                        if (cancelled) throw new IOException(context.getString(R.string.export_cancelled));
                        long now = SystemClock.elapsedRealtime();
                        if (copied != total && copied != 0 && now - lastUpdate[0] < 250) return;
                        lastUpdate[0] = now;
                        String progress = context.getString(R.string.export_progress, name,
                            Formatter.formatFileSize(context, copied), Formatter.formatFileSize(context, total),
                            (int)(100.0 * copied / total));
                        status.postValue(new Status(true, progress, null));
                    });
                    if (cancelled) throw new IOException(context.getString(R.string.export_cancelled));
                    if (descriptor.canDetectErrors()) descriptor.checkError();
                } finally { activeOutput = null; }
            } catch (Exception exception) {
                failure = cancelled ? context.getString(R.string.export_cancelled) :
                    exception.getMessage() == null ? exception.toString() : exception.getMessage();
                boolean deleted = false;
                try { deleted = DocumentsContract.deleteDocument(context.getContentResolver(), uri); }
                catch (Exception ignored) {}
                if (!deleted) failure += "\n\n" + context.getString(R.string.export_partial, uri.toString());
            }
            status.postValue(new Status(false,
                context.getString(R.string.export_done_help, name, uri.toString()), failure));
        });
    }

    @Override protected void onCleared() {
        cancel();
        worker.shutdownNow();
        closer.shutdown();
    }
}
