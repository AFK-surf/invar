package dev.invar;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicLong;

/** Pure-JDK unit tests for {@link ImageUploadQueue}. */
public final class ImageUploadQueueTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        // 1. Respects maxCount cap and preserves FIFO order across frames.
        ImageUploadQueue q = new ImageUploadQueue();
        List<Integer> ran = new ArrayList<>();
        AtomicLong clock = new AtomicLong(1_000_000L);
        for (int i = 1; i <= 5; i++) {
            final int id = i;
            q.enqueue(() -> {
                ran.add(id);
                clock.addAndGet(400_000L); // 0.4 ms per upload
            });
        }
        check(!q.isEmpty() && q.size() == 5, "initial size 5");
        boolean more1 = q.drainBudget(2_000_000L, 2, clock::get, e -> { throw e; });
        check(more1, "should have remaining uploads after first 2");
        check(ran.equals(List.of(1, 2)), "first drain should run [1, 2], got " + ran);

        boolean more2 = q.drainBudget(2_000_000L, 2, clock::get, e -> { throw e; });
        check(more2, "should still have 1 remaining upload");
        check(ran.equals(List.of(1, 2, 3, 4)), "second drain should run [1, 2, 3, 4], got " + ran);

        boolean more3 = q.drainBudget(2_000_000L, 2, clock::get, e -> { throw e; });
        check(!more3 && q.isEmpty(), "third drain should empty queue");
        check(ran.equals(List.of(1, 2, 3, 4, 5)), "all 5 uploads ran in FIFO order");

        // 2. Stops after time budget is exceeded, while always making forward progress (at least 1 upload).
        ImageUploadQueue slow = new ImageUploadQueue();
        List<Integer> slowRan = new ArrayList<>();
        AtomicLong slowClock = new AtomicLong(0L);
        slow.enqueue(() -> {
            slowRan.add(10);
            slowClock.addAndGet(5_000_000L); // 5 ms > 2 ms budget
        });
        slow.enqueue(() -> {
            slowRan.add(20);
            slowClock.addAndGet(500_000L);
        });
        boolean moreSlow = slow.drainBudget(2_000_000L, 4, slowClock::get, e -> { throw e; });
        check(moreSlow, "slow first upload must defer second upload to next frame");
        check(slowRan.equals(List.of(10)), "exactly 1 slow upload ran, got " + slowRan);

        boolean moreSlow2 = slow.drainBudget(2_000_000L, 4, slowClock::get, e -> { throw e; });
        check(!moreSlow2 && slow.isEmpty(), "second frame drains remaining upload");
        check(slowRan.equals(List.of(10, 20)), "second upload ran next frame");

        // 3. Errors are reported via onError without aborting subsequent uploads, and drainAll empties everything.
        ImageUploadQueue errQ = new ImageUploadQueue();
        List<String> errs = new ArrayList<>();
        List<Integer> ok = new ArrayList<>();
        errQ.enqueue(() -> { throw new IllegalStateException("boom"); });
        errQ.enqueue(() -> ok.add(1));
        errQ.enqueue(() -> ok.add(2));
        errQ.drainAll(e -> errs.add(e.getMessage()));
        check(errQ.isEmpty(), "drainAll must empty queue");
        check(errs.equals(List.of("boom")), "error callback invoked");
        check(ok.equals(List.of(1, 2)), "subsequent uploads still ran after error");

        // 4. Pre-draw pacing policy: active animation (60Hz/120Hz) strictly defers to post-swap;
        // once swaps stop (>35ms) idle drains proceed at <= 1 slice per vsync (>=14ms).
        long t0 = 1_000_000_000L;
        // Idle with no prior swap/upload: allowed immediately.
        check(!ImageUploadQueue.shouldDeferPreDraw(t0, 0L, 0L, false), "idle start drains immediately");
        // Pending frame always defers.
        check(ImageUploadQueue.shouldDeferPreDraw(t0, 0L, 0L, true), "pending frame defers");
        // 120Hz (8.3ms) and 60Hz (16.6ms) active animation swaps defer pre-draw even when framePending is false.
        check(ImageUploadQueue.shouldDeferPreDraw(t0 + 8_333_333L, t0, t0, false), "120Hz active animation defers");
        check(ImageUploadQueue.shouldDeferPreDraw(t0 + 16_666_666L, t0, t0, false), "60Hz active animation defers");
        check(ImageUploadQueue.shouldDeferPreDraw(t0 + 34_999_999L, t0, 0L, false), "within active swap window defers");
        // Animation stopped (>35ms after last swap) and last upload was >14ms ago: idle drain resumes.
        check(!ImageUploadQueue.shouldDeferPreDraw(t0 + 35_000_000L, t0, t0, false), "past active swap window drains");
        // Rapid consecutive idle drains (<14ms apart) are paced to <= 1 slice per vsync.
        long idleStart = t0 + 50_000_000L;
        check(ImageUploadQueue.shouldDeferPreDraw(idleStart + 5_000_000L, t0, idleStart, false), "rapid idle slice defers");
        check(!ImageUploadQueue.shouldDeferPreDraw(idleStart + 14_000_000L, t0, idleStart, false), "next idle vsync drains");

        System.out.println("ImageUploadQueueTest: all checks passed");
    }
}
