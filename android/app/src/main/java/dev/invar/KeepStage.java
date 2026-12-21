package dev.invar;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.LinkedBlockingQueue;

/** The worker owns the part until it closes the stream and hands it to onReady. */
final class KeepStage {
    interface Open {
        OutputStream open(File file) throws IOException;
    }

    private static final java.util.concurrent.Executor CLEANUP =
            java.util.concurrent.Executors.newSingleThreadExecutor(task -> {
                Thread thread = new Thread(task, "invar-keep-cleanup");
                thread.setDaemon(true);
                return thread;
            });

    static void runCleanup(Runnable task) {
        CLEANUP.execute(task);
    }

    private static final byte[] FINISH = new byte[0], CANCEL = new byte[0];
    final File part;
    private final Open open;
    private final LinkedBlockingQueue<byte[]> chunks = new LinkedBlockingQueue<>();
    private boolean workerDone;
    private boolean started;
    private volatile boolean cancelled, failed;
    private volatile long size;
    private Runnable ready, failure, cancellation;

    KeepStage(File part) {
        this(part, FileOutputStream::new);
    }

    KeepStage(File part, Open open) {
        this.part = part;
        this.open = open;
    }

    private void start() {
        if (started) return;
        Thread worker = new Thread(this::run, "invar-keep");
        worker.setDaemon(true);
        started = true;
        worker.start();
    }

    synchronized boolean append(byte[] data) {
        if (ready != null || cancelled || failed) return false;
        if (data != null && data.length != 0) {
            chunks.add(data); // JNI transfers a fresh array for each chunk.
            start();
        }
        return true;
    }

    void finish(Runnable onReady, Runnable onFail) {
        synchronized (this) {
            if (ready != null || cancelled) return;
            ready = onReady;
            if (!workerDone) {
                failure = onFail;
                chunks.add(FINISH);
                start();
                return;
            }
        }
        // An earlier write failed and the worker already cleaned up.
        if (onFail != null) runCleanup(onFail);
    }

    void cancel() {
        cancel(null);
    }

    void cancel(Runnable onCancelled) {
        final boolean wasStarted;
        synchronized (this) {
            // A successful hand-off transfers ownership to the reader (Keeps.end).
            if (cancelled || (workerDone && !failed && ready != null)) return;
            cancelled = true;
            if (started && !workerDone) {
                cancellation = onCancelled;
                chunks.add(CANCEL);
                return;
            }
            wasStarted = started;
        }
        runCleanup(() -> {
            if (wasStarted) discard();
            if (onCancelled != null) onCancelled.run();
        });
    }

    long size() { return size; }
    boolean failed() { return failed; }

    void discard() {
        part.delete();
        File dir = part.getParentFile();
        if (dir != null && dir.isDirectory()) dir.delete();
    }

    private void run() {
        try {
            File dir = part.getParentFile();
            if (dir != null && !dir.mkdirs() && !dir.isDirectory()) throw new IOException("No staging directory");
            try (OutputStream out = open.open(part)) {
                while (!cancelled) {
                    byte[] chunk = chunks.take();
                    if (chunk == FINISH || chunk == CANCEL || cancelled) break;
                    out.write(chunk);
                    size += chunk.length;
                }
                if (!cancelled) out.flush();
            }
        } catch (IOException | RuntimeException e) {
            failed = true;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            failed = true;
        }
        Runnable callback;
        synchronized (this) {
            callback = cancelled || failed ? null : ready;
            if (callback != null) workerDone = true;
        }
        if (callback != null) {
            callback.run();
            return;
        }
        discard();
        chunks.clear();
        synchronized (this) {
            workerDone = true;
            callback = cancelled ? cancellation : failure;
            cancellation = null;
            failure = null;
        }
        if (callback != null) callback.run();
    }
}
