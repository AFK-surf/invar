package dev.invar;

import java.util.ArrayList;
import java.util.List;

/** Pure-JDK unit tests for BrowserSnapshotState (parsing, clamping, scaling, concurrency, close cancellation). */
public final class BrowserSnapshotStateTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        // 1. max_dim clamping.
        check(BrowserSnapshotState.clampMaxDim(-5) == 1, "negative clamps to 1");
        check(BrowserSnapshotState.clampMaxDim(0) == 1, "0 clamps to 1");
        check(BrowserSnapshotState.clampMaxDim(1) == 1, "1 preserved");
        check(BrowserSnapshotState.clampMaxDim(480) == 480, "480 preserved");
        check(BrowserSnapshotState.clampMaxDim(1200) == 1200, "1200 preserved");
        check(BrowserSnapshotState.clampMaxDim(5000) == 1200, "5000 clamps to 1200");

        // 2. Request parsing.
        int[] p1 = BrowserSnapshotState.parseRequest("7:480");
        check(p1 != null && p1[0] == 7 && p1[1] == 480, "valid parse");
        int[] p2 = BrowserSnapshotState.parseRequest("12:9999");
        check(p2 != null && p2[0] == 12 && p2[1] == 1200, "parse clamps high dim");
        int[] p3 = BrowserSnapshotState.parseRequest("13:0");
        check(p3 != null && p3[0] == 13 && p3[1] == 1, "parse clamps 0 dim");
        check(BrowserSnapshotState.parseRequest(null) == null, "null rejected");
        check(BrowserSnapshotState.parseRequest("") == null, "empty rejected");
        check(BrowserSnapshotState.parseRequest("0:480") == null, "req_id 0 rejected");
        check(BrowserSnapshotState.parseRequest("-1:480") == null, "negative req_id rejected");
        check(BrowserSnapshotState.parseRequest("1:480:99") == null, "extra colon rejected");
        check(BrowserSnapshotState.parseRequest("abc:480") == null, "non-digit rejected");

        // 3. Aspect-preserving scaledSize.
        check(BrowserSnapshotState.scaledSize(0, 100, 480) == null, "zero width -> null");
        check(BrowserSnapshotState.scaledSize(100, -1, 480) == null, "negative height -> null");
        int[] s1 = BrowserSnapshotState.scaledSize(1080, 2400, 480);
        check(s1 != null && s1[0] == 216 && s1[1] == 480, "portrait downscale 1080x2400 -> 216x480");
        int[] s2 = BrowserSnapshotState.scaledSize(2000, 1000, 480);
        check(s2 != null && s2[0] == 480 && s2[1] == 240, "landscape downscale 2000x1000 -> 480x240");
        int[] s3 = BrowserSnapshotState.scaledSize(300, 200, 480);
        check(s3 != null && s3[0] == 300 && s3[1] == 200, "smaller than maxDim not upscaled");
        int[] s4 = BrowserSnapshotState.scaledSize(10000, 1, 480);
        check(s4 != null && s4[0] == 480 && s4[1] == 1, "extreme aspect ratio keeps min 1px");

        // 4. JSON formatting.
        check("{\"browser_snapshot\":{\"id\":9,\"ok\":true}}".equals(BrowserSnapshotState.resultJson(9, true)), "ok true json");
        check("{\"browser_snapshot\":{\"id\":9,\"ok\":false}}".equals(BrowserSnapshotState.resultJson(9, false)), "ok false json");

        // 5. Lifecycle: concurrent requests, at-most-once completion, empty bytes -> null, close cancellation.
        List<String> events = new ArrayList<>();
        BrowserSnapshotState.Sink sink = (reqId, bytes) ->
                events.add(reqId + ":" + (bytes == null ? "null" : bytes.length));
        BrowserSnapshotState st = new BrowserSnapshotState();
        check(st.begin(1, sink), "begin 1");
        check(st.begin(2, sink), "begin 2");
        check(st.begin(3, sink), "begin 3");
        check(st.pendingCount() == 3, "3 pending");

        st.complete(2, new byte[]{1, 2, 3, 4}, sink);
        st.complete(2, new byte[]{9, 9}, sink); // duplicate ignored
        st.complete(1, new byte[0], sink); // empty normalized to null
        check(events.size() == 2 && "2:4".equals(events.get(0)) && "1:null".equals(events.get(1)), "out-of-order + empty");
        check(st.pendingCount() == 1, "only req 3 pending");

        // Close drains req 3 once; late complete for req 3 is suppressed; post-close begin immediately fails.
        st.close(sink);
        check(st.isClosed() && st.pendingCount() == 0, "closed and drained");
        check(events.size() == 3 && "3:null".equals(events.get(2)), "req 3 cancelled on close");
        st.complete(3, new byte[]{7, 8}, sink);
        check(events.size() == 3, "late completion after close suppressed");
        check(!st.begin(4, sink), "begin after close rejected");
        check(events.size() == 4 && "4:null".equals(events.get(3)), "begin after close emits null once");

        System.out.println("BrowserSnapshotStateTest: OK");
    }
}
