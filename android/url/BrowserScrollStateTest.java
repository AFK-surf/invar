package dev.invar;

import java.util.ArrayList;
import java.util.List;

/** Unit tests for BrowserScrollState coalescing, dragging edges, deduplication, and close suppression. */
public final class BrowserScrollStateTest {
    private static final class RecordingSink implements BrowserScrollState.Sink {
        final List<String> emitted = new ArrayList<>();
        boolean scheduled;
        int scheduleCalls;
        int cancelCalls;

        @Override
        public void emit(double y, double ch, double vh, boolean dragging) {
            emitted.add(y + ":" + ch + ":" + vh + ":" + dragging);
        }

        @Override
        public void scheduleFlush() {
            scheduled = true;
            scheduleCalls++;
        }

        @Override
        public void cancelFlush() {
            if (scheduled) {
                scheduled = false;
                cancelCalls++;
            }
        }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        // 1. Tap without scrolling emits nothing.
        BrowserScrollState s = new BrowserScrollState();
        RecordingSink sink = new RecordingSink();
        s.onTouchDown();
        s.onTouchEnd(0.0, 2000.0, 800.0, sink);
        check(sink.emitted.isEmpty(), "tap without scroll emits nothing");

        // 2. First drag scroll emits dragging=true immediately; subsequent same-frame updates coalesce.
        s.onTouchDown();
        s.onScroll(10.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 1 && sink.emitted.get(0).equals("10.0:2000.0:800.0:true"),
                "drag start edge emits immediately");
        s.onScroll(20.0, 2000.0, 800.0, sink);
        s.onScroll(35.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 1 && sink.scheduled, "same-frame drag updates wait for frame flush");
        s.flush(sink);
        check(sink.emitted.size() == 2 && sink.emitted.get(1).equals("35.0:2000.0:800.0:true"),
                "frame flush delivers coalesced latest position");

        // 3. Duplicate position is suppressed.
        s.onScroll(35.0, 2000.0, 800.0, sink);
        s.flush(sink);
        check(sink.emitted.size() == 2, "duplicate position suppressed");

        // 3b. A -> B -> A before flush cancels pending B and never emits stale B.
        s.onScroll(60.0, 2000.0, 800.0, sink);
        check(sink.scheduled, "B scheduled for flush");
        s.onScroll(35.0, 2000.0, 800.0, sink);
        check(!sink.scheduled, "returning to A cancels pending B");
        s.flush(sink);
        check(sink.emitted.size() == 2, "A -> B -> A emits nothing on flush");

        // 3c. content_height 2000 -> 2400 -> 2000 before flush cancels pending 2400.
        s.onScroll(35.0, 2400.0, 800.0, sink);
        check(sink.scheduled, "content_height 2400 scheduled for flush");
        s.onScroll(35.0, 2000.0, 800.0, sink);
        check(!sink.scheduled, "content_height returning to 2000 cancels pending 2400");
        s.flush(sink);
        check(sink.emitted.size() == 2, "content_height 2000 -> 2400 -> 2000 emits nothing on flush");

        // 4. Touch end emits dragging=false immediately, cancelling pending flush and preserving final stop position.
        s.onScroll(50.0, 2000.0, 800.0, sink);
        check(sink.scheduled, "pending update scheduled before lift");
        s.onTouchEnd(50.0, 2000.0, 800.0, sink);
        check(!sink.scheduled && sink.cancelCalls >= 1, "drag end cancels stale pending flush");
        check(sink.emitted.size() == 3 && sink.emitted.get(2).equals("50.0:2000.0:800.0:false"),
                "drag end edge emits immediately with stop position");

        // 5. Deceleration updates coalesce per frame and flush final resting position.
        s.onScroll(70.0, 2000.0, 800.0, sink);
        s.onScroll(90.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 3, "deceleration coalesced until frame flush");
        s.flush(sink);
        check(sink.emitted.size() == 4 && sink.emitted.get(3).equals("90.0:2000.0:800.0:false"),
                "deceleration flush emits resting position");

        // 6. Touch handoff mid-drag (e.g. Touch::Through / PinchOut) clears dragging via onTouchEnd;
        //    subsequent programmatic scroll reports dragging=false (never stuck true).
        s.onTouchDown();
        s.onScroll(95.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 5 && sink.emitted.get(4).equals("95.0:2000.0:800.0:true"),
                "second drag starts with dragging=true");
        s.onTouchEnd(95.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 6 && sink.emitted.get(5).equals("95.0:2000.0:800.0:false"),
                "touch handoff clears dragging to false immediately");
        s.onScroll(105.0, 2000.0, 800.0, sink);
        s.flush(sink);
        check(sink.emitted.size() == 7 && sink.emitted.get(6).equals("105.0:2000.0:800.0:false"),
                "programmatic scroll after touch handoff stays dragging=false");

        // 7. pxToScreenDp converts WebView pixels to screen logical dp across set_scale values.
        check(Math.abs(BrowserScrollState.pxToScreenDp(600.0, 2.0f, 1.0f) - 300.0) < 1e-6, "scale=1.0 conversion");
        check(Math.abs(BrowserScrollState.pxToScreenDp(2400.0, 2.0f, 0.5f) - 600.0) < 1e-6, "scale=0.5 viewport matches screen dp");
        check(Math.abs(BrowserScrollState.pxToScreenDp(18000.0, 2.0f, 0.5f) - 4500.0) < 1e-6, "scale=0.5 content_height matches screen dp");
        check(Math.abs(BrowserScrollState.pxToScreenDp(2020.0, 2.0f, 0.5f) - 505.0) < 1e-6, "scale=0.5 y matches screen dp");
        check(Math.abs(BrowserScrollState.pxToScreenDp(300.0, 2.0f, 2.0f) - 300.0) < 1e-6, "scale=2.0 conversion");
        check(Math.abs(BrowserScrollState.pxToScreenDp(300.0, 2.0f, 0.0f) - 150.0) < 1e-6, "non-positive scale falls back to 1.0");

        // 8. Close cancels pending flush and suppresses all subsequent callbacks.
        s.onScroll(110.0, 2000.0, 800.0, sink);
        s.close(sink);
        check(!sink.scheduled, "close cancels scheduled flush");
        s.flush(sink);
        s.onTouchDown();
        s.onScroll(150.0, 2000.0, 800.0, sink);
        s.onTouchEnd(150.0, 2000.0, 800.0, sink);
        check(sink.emitted.size() == 7, "no callbacks after close");

        System.out.println("BrowserScrollStateTest: all assertions passed");
    }
}
