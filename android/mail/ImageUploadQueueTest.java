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

        System.out.println("ImageUploadQueueTest: all checks passed");
    }
}
