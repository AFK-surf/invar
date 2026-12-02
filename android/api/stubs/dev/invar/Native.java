package dev.invar;

import java.util.concurrent.atomic.AtomicInteger;

/** Test-only pure-JDK stub for Native when running Natives unit tests outside Android. */
final class Native {
    static final int OUTSIDE_NATIVE = 7;
    static final AtomicInteger tellCount = new AtomicInteger();

    static void tell(int kind, int id, int value) {
        tellCount.incrementAndGet();
    }
}
