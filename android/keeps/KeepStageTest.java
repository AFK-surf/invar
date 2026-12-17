package dev.invar;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public final class KeepStageTest {
    static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    static void await(CountDownLatch latch) {
        try {
            check(latch.await(10, TimeUnit.SECONDS), "timed out");
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
    }

    static void join(Thread thread) throws InterruptedException {
        thread.join(10000);
        check(!thread.isAlive(), "worker still running");
    }

    // Pause inside the first real write until the producer finishes or cancels.
    static void chunks(File part, boolean cancel) throws Exception {
        CountDownLatch writing = new CountDownLatch(1), resume = new CountDownLatch(1);
        CountDownLatch copying = new CountDownLatch(1), copied = new CountDownLatch(1);
        Thread[] writer = new Thread[1], reader = new Thread[1];
        boolean[] closed = new boolean[1];
        AtomicInteger ready = new AtomicInteger(), failed = new AtomicInteger();
        KeepStage stage = new KeepStage(part, file -> new FileOutputStream(file) {
            public void write(byte[] bytes) throws IOException {
                writer[0] = Thread.currentThread();
                writing.countDown();
                await(resume);
                super.write(bytes);
            }

            public void close() throws IOException {
                super.close();
                closed[0] = true;
            }
        });
        check(!part.getParentFile().exists(), "constructor touched storage");
        byte[] expected = new byte[8 << 20];
        new Random(17).nextBytes(expected);
        int chunk = 1 << 16;
        for (int i = 0; i < expected.length; i += chunk) {
            check(stage.append(Arrays.copyOfRange(expected, i, i + chunk)), "chunk rejected");
            if (i == 0) await(writing);
        }
        check(writer[0] != Thread.currentThread(), "write on producer");
        stage.finish(() -> {
            reader[0] = Thread.currentThread();
            ready.incrementAndGet();
            copying.countDown();
            await(copied);
        }, failed::incrementAndGet);
        stage.finish(failed::incrementAndGet, failed::incrementAndGet);
        check(!stage.append(new byte[] {42}), "append after finish");
        if (cancel) stage.cancel();
        resume.countDown();
        if (!cancel) {
            await(copying);
            stage.cancel();
            check(reader[0] == writer[0] && closed[0], "copy before close or on another thread");
            check(Arrays.equals(expected, Files.readAllBytes(part.toPath())), "wrong saved bytes");
            check(stage.size() == expected.length, "wrong size");
        }
        copied.countDown();
        join(writer[0]);
        check(closed[0] && ready.get() == (cancel ? 0 : 1) && failed.get() == 0, "completion");
        if (cancel) {
            check(stage.size() == chunk, "queued writes continued after cancel");
            check(!part.getParentFile().exists(), "cancel left files behind");
        } else {
            stage.discard();
        }
    }

    static void failure(File part, String operation, boolean lateFinish) throws Exception {
        AtomicInteger ready = new AtomicInteger(), failed = new AtomicInteger();
        CountDownLatch called = new CountDownLatch(1), opened = new CountDownLatch(1);
        Thread caller = Thread.currentThread();
        Thread[] writer = new Thread[1], callbackThread = new Thread[1];
        KeepStage stage = new KeepStage(part, file -> {
            writer[0] = Thread.currentThread();
            opened.countDown();
            if (operation.equals("open")) throw new IOException("open");
            return new FileOutputStream(file) {
                public void write(byte[] bytes) throws IOException {
                    if (operation.equals("write")) throw new IOException("write");
                    super.write(bytes);
                }
                public void close() throws IOException {
                    super.close();
                    if (operation.equals("close")) throw new IOException("close");
                }
            };
        });
        check(stage.append(new byte[] {1}), "first append");
        if (lateFinish) {
            await(opened);
            join(writer[0]);
            check(stage.failed() && !stage.append(new byte[] {2}), "failed without finish");
            check(!part.getParentFile().exists(), "worker exited before cleanup");
        }
        stage.finish(ready::incrementAndGet, () -> {
            callbackThread[0] = Thread.currentThread();
            failed.incrementAndGet();
            called.countDown();
        });
        await(called);
        if (lateFinish) {
            stage.finish(ready::incrementAndGet, failed::incrementAndGet);
            check(callbackThread[0] == caller, "late failure started another worker");
        }
        check(failed.get() == 1 && ready.get() == 0 && !stage.append(null), operation);
        check(!part.getParentFile().exists(), "failed stage remained");
    }

    static void cancelWithoutFinish(File part) throws Exception {
        CountDownLatch opened = new CountDownLatch(1);
        Thread[] writer = new Thread[1];
        boolean[] closed = new boolean[1];
        KeepStage stage = new KeepStage(part, file -> new FileOutputStream(file) {
            public void write(byte[] bytes) throws IOException {
                super.write(bytes);
                writer[0] = Thread.currentThread();
                opened.countDown();
            }
            public void close() throws IOException {
                super.close();
                closed[0] = true;
            }
        });
        check(stage.append(new byte[] {1}), "first append");
        await(opened);
        stage.cancel();
        join(writer[0]);
        check(closed[0] && !part.exists() && !part.getParentFile().exists(), "cancel cleanup");
    }

    static void empty(File part, boolean emptyChunks) throws Exception {
        KeepStage stage = new KeepStage(part);
        if (emptyChunks) check(stage.append(null) && stage.append(new byte[0]), "empty chunk rejected");
        CountDownLatch ready = new CountDownLatch(1);
        AtomicInteger failed = new AtomicInteger();
        stage.finish(ready::countDown, failed::incrementAndGet);
        await(ready);
        check(stage.size() == 0 && part.isFile() && Files.size(part.toPath()) == 0, "empty file");
        check(failed.get() == 0, "empty failed");
        stage.discard();
    }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("keep-stage");
        File part = root.resolve("stage/part").toFile();
        chunks(part, false);
        chunks(part, true);
        for (String op : new String[] {"open", "write", "close"}) failure(part, op, false);
        for (String op : new String[] {"open", "write"}) failure(part, op, true);
        cancelWithoutFinish(part);
        empty(part, false);
        empty(part, true);
        Files.delete(root);
        System.out.println("KeepStageTest passed");
    }
}
