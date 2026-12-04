package dev.invar;

/** Pure-JDK unit tests for {@link GalleryTopN}. */
public final class GalleryTopNTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        long now = 1_796_400_000L;

        // 1. Bounded top-N selection over 20,000 items keeps exact newest N in (rank DESC, id DESC) order.
        GalleryTopN top = new GalleryTopN(64, now);
        for (int i = 1; i <= 20_000; i++) {
            long ts = now - 50_000L + (i % 10_000);
            top.offer(i, ts, ts, ts, (i % 7) == 0, 1080, 2400, 0);
        }
        check(top.size == 64, "expected size 64, got " + top.size);
        int[] order = top.sortedIndices();
        check(order.length == 64, "sorted order length");
        // Highest ts is now - 50000 + 9999 = now - 40001, shared by id=19999 and id=9999.
        check(top.ids[order[0]] == 19_999L, "newest must be id 19999, got " + top.ids[order[0]]);
        check(top.ids[order[1]] == 9_999L, "second must be id 9999, got " + top.ids[order[1]]);
        for (int k = 1; k < order.length; k++) {
            int prev = order[k - 1];
            int cur = order[k];
            check(GalleryTopN.better(top.ranks[prev], top.ids[prev], top.ranks[cur], top.ids[cur]),
                    "strict descending order at " + k);
        }

        // 2. Bogus future timestamps (> now + 60) are rejected; fallback to modified/taken works; ms -> s conversion works.
        GalleryTopN bogus = new GalleryTopN(5, now);
        bogus.offer(1L, now + 100_000L, now - 100L, -1L, false, 1000, 2000, 0); // far-future added -> falls back to modified (now-100)
        bogus.offer(2L, (now - 50L) * 1000L, -1L, -1L, false, 1000, 2000, 0);   // ms added -> now-50
        bogus.offer(3L, -1L, -1L, now - 10L, true, 1920, 1080, 90);             // taken -> now-10, 90 deg -> 1080x1920
        bogus.offer(4L, now + 9_999_999L, now + 9_999_999L, now + 9_999_999L, false, 500, 500, 0); // all future -> rank -1
        bogus.offer(5L, now - 200L, now - 200L, now - 200L, false, 800, 600, 270); // 270 deg -> 600x800
        // Timestamps in (now + 60, now + 86400] (e.g. NTP clock jump / timezone offset) must NOT be believed:
        // id=6 has added=now+61 (rejected) -> falls back to modified=now-150; id=7 has added=now+60 (believed).
        bogus.offer(6L, now + 61L, now - 150L, -1L, false, 900, 900, 0);
        bogus.offer(7L, now + 60L, now - 500L, -1L, false, 900, 900, 0);
        int[] bo = bogus.sortedIndices();
        check(bo.length == 5, "bogus capped at 5");
        check(bogus.ids[bo[0]] == 7L, "id 7 (added == now+60 boundary) must be first, got " + bogus.ids[bo[0]]);
        check(bogus.ids[bo[1]] == 3L && bogus.widths[bo[1]] == 1080 && bogus.heights[bo[1]] == 1920 && bogus.videos[bo[1]],
                "id 3 should be second with swapped 1080x1920");
        check(bogus.ids[bo[2]] == 2L, "id 2 (ms timestamp) should be third");
        check(bogus.ids[bo[3]] == 1L, "id 1 (fallback modified now-100) should be fourth");
        check(bogus.ids[bo[4]] == 6L, "id 6 (now+61 rejected -> fallback now-150) should be fifth, beating id 5 (now-200) and id 4");
        check(GalleryTopN.believed(now + 61L, now) == -1L, "now+61 must be rejected");
        check(GalleryTopN.believed(now + 3600L, now) == -1L, "now+3600 must be rejected");
        check(GalleryTopN.believed(now + 86_400L, now) == -1L, "now+86400 must be rejected");
        check(GalleryTopN.believed(now + 60L, now) == now + 60L, "now+60 must be believed");

        // 2b. Orientation 270 deg swap check.
        GalleryTopN rot = new GalleryTopN(1, now);
        rot.offer(5L, now - 200L, now - 200L, now - 200L, false, 800, 600, 270);
        check(rot.widths[0] == 600 && rot.heights[0] == 800, "270 deg must swap 800x600 -> 600x800");

        // 3. Invalid/zero dimensions normalize to 0x0.
        GalleryTopN dims = new GalleryTopN(2, now);
        dims.offer(10L, now, now, now, false, 0, 1000, 90);
        dims.offer(11L, now - 1L, now - 1L, now - 1L, false, -5, 500, 0);
        int[] dord = dims.sortedIndices();
        check(dims.widths[dord[0]] == 0 && dims.heights[dord[0]] == 0, "zero width normalizes to 0x0");
        check(dims.widths[dord[1]] == 0 && dims.heights[dord[1]] == 0, "negative width normalizes to 0x0");

        // 4. Duplicate IDs across multi-pass queries are deduplicated without evicting distinct items.
        GalleryTopN dedupe = new GalleryTopN(4, now);
        dedupe.offer(100L, now - 10L, -1L, -1L, false, 800, 600, 0);
        dedupe.offer(100L, now - 10L, -1L, -1L, false, 800, 600, 0); // duplicate before full
        dedupe.offer(101L, now - 20L, -1L, -1L, false, 800, 600, 0);
        dedupe.offer(102L, now - 30L, -1L, -1L, false, 800, 600, 0);
        dedupe.offer(103L, now - 40L, -1L, -1L, false, 800, 600, 0);
        dedupe.offer(100L, now - 10L, -1L, -1L, false, 800, 600, 0); // duplicate after full (beats worst!)
        dedupe.offer(101L, now - 20L, -1L, -1L, false, 800, 600, 0); // duplicate after full
        check(dedupe.size == 4, "dedupe size stays 4");
        int[] du = dedupe.sortedIndices();
        check(dedupe.ids[du[0]] == 100L && dedupe.ids[du[1]] == 101L
                && dedupe.ids[du[2]] == 102L && dedupe.ids[du[3]] == 103L,
                "duplicate offers must not duplicate entries or evict 103");

        // 5. maxBelievedSec / maxBelievedMs boundary checks match believed().
        long maxSec = GalleryTopN.maxBelievedSec(now);
        long maxMs = GalleryTopN.maxBelievedMs(now);
        check(maxSec == now + 60L, "maxBelievedSec == now + 60");
        check(GalleryTopN.believed(maxSec, now) == maxSec, "maxSec believed");
        check(GalleryTopN.believed(maxSec + 1L, now) == -1L, "maxSec + 1 rejected");
        check(GalleryTopN.believed(maxMs, now) == maxSec, "maxMs believed");
        check(GalleryTopN.believed(maxMs + 1L, now) == -1L, "maxMs + 1 rejected");

        // 6. Explicit per-column DESC sort order (regression guard against AOSP createSqlSortClause
        // appending DESC only to the last column of QUERY_ARG_SORT_COLUMNS).
        check("date_added DESC, _id DESC".equals(GalleryTopN.descSortOrder("date_added", "_id")),
                "multi-column descSortOrder must put DESC on every column");
        check("_id DESC".equals(GalleryTopN.descSortOrder("_id")),
                "single-column descSortOrder");

        System.out.println("GalleryTopNTest: all checks passed");
    }
}
