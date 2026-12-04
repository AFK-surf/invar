package dev.invar;

import java.util.Arrays;

/**
 * Bounded Top-N selector for device gallery rows on a background thread.
 * Ranks photos and videos by the exact same believed-timestamp rule used by downstream UI
 * ({@code [1, nowSec + 60]}, converting millisecond values {@code > 1e11} to seconds;
 * {@code added} preferred, else {@code max(modified, taken)}, tie-broken by higher {@code id}),
 * keeping only the newest {@code limit} entries with zero per-row object or String allocations
 * while scanning a MediaStore cursor.
 */
final class GalleryTopN {
    static final int DEFAULT_LIMIT = 64;
    static final long MS_THRESHOLD = 100_000_000_000L;
    static final long FUTURE_SLACK_SEC = 60L;

    static long maxBelievedSec(long nowSec) {
        return nowSec > Long.MAX_VALUE - FUTURE_SLACK_SEC ? Long.MAX_VALUE : nowSec + FUTURE_SLACK_SEC;
    }

    static long maxBelievedMs(long nowSec) {
        long maxSec = maxBelievedSec(nowSec);
        return maxSec > (Long.MAX_VALUE - 999L) / 1000L ? Long.MAX_VALUE : maxSec * 1000L + 999L;
    }

    /**
     * Builds an explicit per-column descending SQL ORDER BY clause (e.g. {@code "date_added DESC, _id DESC"}).
     * Android's {@code ContentResolver.createSqlSortClause} joins {@code QUERY_ARG_SORT_COLUMNS} with {@code ", "}
     * and appends {@code " DESC"} only once at the end, which SQLite evaluates as {@code col1 ASC, col2 DESC}.
     */
    static String descSortOrder(String... cols) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < cols.length; i++) {
            if (i > 0) sb.append(", ");
            sb.append(cols[i]).append(" DESC");
        }
        return sb.toString();
    }

    final int limit;
    final long nowSec;
    final long[] ids;
    final long[] addeds;
    final long[] modifieds;
    final long[] takens;
    final long[] ranks;
    final boolean[] videos;
    final int[] widths;
    final int[] heights;
    int size;
    private int worstIdx;

    GalleryTopN(int limit, long nowSec) {
        this.limit = Math.max(1, limit);
        this.nowSec = nowSec;
        this.ids = new long[this.limit];
        this.addeds = new long[this.limit];
        this.modifieds = new long[this.limit];
        this.takens = new long[this.limit];
        this.ranks = new long[this.limit];
        this.videos = new boolean[this.limit];
        this.widths = new int[this.limit];
        this.heights = new int[this.limit];
    }

    static long believed(long t, long nowSec) {
        if (t <= 0L) return -1L;
        long s = t > MS_THRESHOLD ? t / 1000L : t;
        return (s < 1L || s > nowSec + FUTURE_SLACK_SEC) ? -1L : s;
    }

    static long rankOf(long added, long modified, long taken, long nowSec) {
        long a = believed(added, nowSec);
        if (a > 0L) return a;
        long m = believed(modified, nowSec);
        long t = believed(taken, nowSec);
        return Math.max(m, t);
    }

    static boolean better(long rankA, long idA, long rankB, long idB) {
        return rankA > rankB || (rankA == rankB && idA > idB);
    }

    void offer(long id, long added, long modified, long taken, boolean video, int width, int height, int orientation) {
        long rank = rankOf(added, modified, taken, nowSec);
        if (size == limit && !better(rank, id, ranks[worstIdx], ids[worstIdx])) {
            return;
        }
        for (int i = 0; i < size; i++) {
            if (ids[i] == id) return;
        }
        if (size < limit) {
            int slot = size++;
            put(slot, id, added, modified, taken, rank, video, width, height, orientation);
            if (size == limit) {
                recomputeWorst();
            }
            return;
        }
        put(worstIdx, id, added, modified, taken, rank, video, width, height, orientation);
        recomputeWorst();
    }

    private void put(int slot, long id, long added, long modified, long taken, long rank, boolean video, int width, int height, int orientation) {
        int ow = width > 0 && height > 0 ? width : 0;
        int oh = width > 0 && height > 0 ? height : 0;
        int normOrient = ((orientation % 360) + 360) % 360;
        if (normOrient == 90 || normOrient == 270) {
            int tmp = ow;
            ow = oh;
            oh = tmp;
        }
        ids[slot] = id;
        addeds[slot] = added;
        modifieds[slot] = modified;
        takens[slot] = taken;
        ranks[slot] = rank;
        videos[slot] = video;
        widths[slot] = ow;
        heights[slot] = oh;
    }

    private void recomputeWorst() {
        int w = 0;
        for (int i = 1; i < size; i++) {
            if (better(ranks[w], ids[w], ranks[i], ids[i])) {
                w = i;
            }
        }
        worstIdx = w;
    }

    /** Returns indices into the parallel arrays sorted newest-first by {@code (rank DESC, id DESC)}. */
    int[] sortedIndices() {
        Integer[] order = new Integer[size];
        for (int i = 0; i < size; i++) order[i] = i;
        Arrays.sort(order, (a, b) -> {
            int cmp = Long.compare(ranks[b], ranks[a]);
            if (cmp != 0) return cmp;
            return Long.compare(ids[b], ids[a]);
        });
        int[] out = new int[size];
        for (int i = 0; i < size; i++) out[i] = order[i];
        return out;
    }
}
