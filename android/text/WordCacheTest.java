package dev.invar;

import java.text.BreakIterator;
import java.util.Locale;

/**
 * Pure-JDK unit test for {@link WordCache}: verifies BreakIterator reuse, warm setText avoidance,
 * O(1) intra-span hits (both word and non-word spans), sequential {@code next()} fast-path reuse,
 * locale invalidation, bounded window caching for >65536 strings, surrogate-pair preservation at
 * window boundaries, and exact parity against uncached {@link BreakIterator#getWordInstance(Locale)}.
 */
public final class WordCacheTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("WordCacheTest failed: " + msg);
    }

    private static boolean isWordSlice(String s, int start, int end) {
        for (int i = start; i < end; ) {
            int cp = s.codePointAt(i);
            if (Character.isLetterOrDigit(cp)) return true;
            i += Character.charCount(cp);
        }
        return false;
    }

    private static double oracleWordAt(String text, int off, Locale loc) {
        if (text == null || text.isEmpty() || off < 0 || off >= text.length()) return -1;
        BreakIterator it = BreakIterator.getWordInstance(loc);
        it.setText(text);
        int end = it.following(off);
        int start = it.previous();
        if (end == BreakIterator.DONE || start == BreakIterator.DONE) return -1;
        if (!isWordSlice(text, start, end)) return -1;
        return start * 4294967296.0 + end;
    }

    public static void main(String[] args) {
        final int[] factoryCalls = {0};
        final int[] setTextCalls = {0};
        final int[] followingCalls = {0};
        final int[] nextCalls = {0};
        final String[] lastSetText = {null};

        WordCache cache = new WordCache(loc -> {
            factoryCalls[0]++;
            BreakIterator it = BreakIterator.getWordInstance(loc);
            return new WordCache.Backend() {
                private String cur = "";
                private int curStart = BreakIterator.DONE;
                private int curEnd = BreakIterator.DONE;

                @Override public void setText(String text) {
                    setTextCalls[0]++;
                    lastSetText[0] = text;
                    cur = text;
                    curStart = BreakIterator.DONE;
                    curEnd = BreakIterator.DONE;
                    it.setText(text);
                }
                @Override public int following(int off) {
                    followingCalls[0]++;
                    curEnd = it.following(off);
                    curStart = BreakIterator.DONE;
                    return curEnd;
                }
                @Override public int next() {
                    nextCalls[0]++;
                    int prev = it.current();
                    int end = it.next();
                    curStart = prev;
                    curEnd = end;
                    return end;
                }
                @Override public int previous() {
                    int start = it.previous();
                    curStart = start;
                    return start;
                }
                @Override public int ruleStatus() {
                    return curEnd == BreakIterator.DONE ? 0 : 1;
                }
                @Override public boolean isWord(int status) {
                    int start = curStart;
                    if (start == BreakIterator.DONE) start = it.current();
                    return status > 0 && curEnd != BreakIterator.DONE && start != BreakIterator.DONE
                            && start < curEnd && isWordSlice(cur, start, curEnd);
                }
                @Override public int done() { return BreakIterator.DONE; }
            };
        });

        String para = "Hello   world, 安卓范围选择测试 12345!";
        Locale en = Locale.US;

        // 1. First query in "Hello" -> 1 factory, 1 setText, 1 following
        double r0 = cache.wordAt(para, 0, en);
        check(r0 == oracleWordAt(para, 0, en) && r0 == 5.0, "Hello[0] should be [0,5), got " + r0);
        check(factoryCalls[0] == 1 && setTextCalls[0] == 1 && followingCalls[0] == 1,
                "initial query counts: f=" + factoryCalls[0] + " s=" + setTextCalls[0] + " q=" + followingCalls[0]);

        // 2. Intra-word offsets 1..4 hit O(1) span cache (0 extra setText, 0 extra following)
        for (int off = 1; off < 5; off++) {
            double r = cache.wordAt(para, off, en);
            check(r == r0, "intra-word offset " + off + " mismatch: " + r);
        }
        check(factoryCalls[0] == 1 && setTextCalls[0] == 1 && followingCalls[0] == 1,
                "intra-word hits must not invoke setText/following");

        // 3. New String instance with identical content still hits O(1) span cache
        String paraCopy = new String(para);
        check(cache.wordAt(paraCopy, 3, en) == r0, "equal-content string must hit span cache");
        check(setTextCalls[0] == 1 && followingCalls[0] == 1, "equal-content hit must not invoke setText/following");

        // 4. Non-word gap ("   " at 5..8) advances via next() fast path and caches -1 across offsets 5..7
        int nextBeforeGap = nextCalls[0];
        double gap0 = cache.wordAt(para, 5, en);
        check(gap0 == -1.0, "space span must return -1");
        check(setTextCalls[0] == 1 && followingCalls[0] == 1 && nextCalls[0] > nextBeforeGap,
                "sequential step at lastEnd must use next() fast path: s=" + setTextCalls[0]
                        + " f=" + followingCalls[0] + " n=" + nextCalls[0]);
        int nextAfterGap = nextCalls[0];
        check(cache.wordAt(para, 6, en) == -1.0 && cache.wordAt(para, 7, en) == -1.0,
                "intra-gap hits must return -1");
        check(followingCalls[0] == 1 && nextCalls[0] == nextAfterGap, "intra-gap hits must not re-query iterator");

        // 5. Full offset-by-offset parity across entire paragraph with zero extra setText calls
        int folBeforeScan = followingCalls[0];
        int nextBeforeScan = nextCalls[0];
        for (int off = 0; off < para.length(); off++) {
            double got = cache.wordAt(para, off, en);
            double exp = oracleWordAt(para, off, en);
            check(got == exp, "parity mismatch at off=" + off + " got=" + got + " exp=" + exp);
        }
        check(factoryCalls[0] == 1 && setTextCalls[0] == 1,
                "scanning whole paragraph must reuse BreakIterator and call setText only once: f="
                        + factoryCalls[0] + " s=" + setTextCalls[0]);
        check(nextCalls[0] > nextBeforeScan && followingCalls[0] == folBeforeScan + 1,
                "forward scan must advance via next() after jumping back to 0: fol="
                        + (followingCalls[0] - folBeforeScan) + " next=" + (nextCalls[0] - nextBeforeScan));

        // 6. Different paragraph reuses BreakIterator (factoryCalls stays 1, setTextCalls becomes 2)
        String para2 = "Second paragraph here";
        check(cache.wordAt(para2, 7, en) == oracleWordAt(para2, 7, en), "para2 parity");
        check(factoryCalls[0] == 1 && setTextCalls[0] == 2, "new paragraph reuses BreakIterator");

        // 7. Locale switch recreates BreakIterator and invalidates cached text/span
        check(cache.wordAt(para2, 7, Locale.CHINA) == oracleWordAt(para2, 7, Locale.CHINA), "locale switch parity");
        check(factoryCalls[0] == 2 && setTextCalls[0] == 3, "locale switch recreates BreakIterator");

        // 8. Oversized string (> 65536) uses bounded <= WIN_MAX window caching and sequential next()
        int hugeTarget = 65536 + 8192;
        StringBuilder sb = new StringBuilder(hugeTarget + 16);
        while (sb.length() < hugeTarget) sb.append("word123 ");
        String huge = sb.toString();
        int setBeforeHuge = setTextCalls[0];
        int folBeforeHuge = followingCalls[0];
        int nextBeforeHuge = nextCalls[0];
        int pos = 0;
        int hugeWords = 0;
        while (pos < huge.length()) {
            double r = cache.wordAt(huge, pos, Locale.CHINA);
            if (r < 0) {
                pos++;
                continue;
            }
            int s = (int) ((long) r >>> 32);
            int e = (int) ((long) r & 0xFFFFFFFFL);
            check(s == pos && e > s && e <= huge.length(),
                    "huge span mismatch at pos=" + pos + " got=[" + s + "," + e + ")");
            check(lastSetText[0] != null && lastSetText[0].length() <= WordCache.WIN_MAX,
                    "cached window exceeded WIN_MAX: " + (lastSetText[0] == null ? -1 : lastSetText[0].length()));
            // Immediate intra-word hit must avoid both setText and iterator calls.
            if (e - s > 1) {
                int setNow = setTextCalls[0];
                int folNow = followingCalls[0];
                int nextNow = nextCalls[0];
                check(cache.wordAt(huge, s + 1, Locale.CHINA) == r, "huge intra-word hit mismatch");
                check(setTextCalls[0] == setNow && followingCalls[0] == folNow && nextCalls[0] == nextNow,
                        "huge intra-word hit must not touch backend");
            }
            pos = e;
            hugeWords++;
        }
        int hugeSetCalls = setTextCalls[0] - setBeforeHuge;
        int hugeFolCalls = followingCalls[0] - folBeforeHuge;
        int hugeNextCalls = nextCalls[0] - nextBeforeHuge;
        check(hugeWords == huge.length() / 8, "expected " + (huge.length() / 8) + " words, got " + hugeWords);
        check(hugeSetCalls > 1 && hugeSetCalls <= 40,
                "expected bounded window reloads across 73k string, got " + hugeSetCalls);
        check(hugeFolCalls <= hugeSetCalls + 2,
                "expected sequential scan to use next() rather than following(): fol=" + hugeFolCalls
                        + " set=" + hugeSetCalls);
        check(hugeNextCalls > hugeWords, "expected next() fast path to drive sequential scan, got " + hugeNextCalls);

        // 9. Continuous CJK + surrogate-pair emojis spanning window boundaries (> 8192 units)
        StringBuilder eb = new StringBuilder(10000);
        for (int i = 0; i < 4500; i++) eb.append(i % 7 == 0 ? "\uD83D\uDE00" : "中");
        String cjkEmoji = eb.toString();
        int epos = 0;
        while (epos < cjkEmoji.length()) {
            double r = cache.wordAt(cjkEmoji, epos, Locale.CHINA);
            check(lastSetText[0] != null && lastSetText[0].length() <= WordCache.WIN_MAX,
                    "cjk/emoji window exceeded WIN_MAX");
            check(!Character.isLowSurrogate(lastSetText[0].charAt(0)), "window started on low surrogate");
            check(!Character.isHighSurrogate(lastSetText[0].charAt(lastSetText[0].length() - 1)),
                    "window ended on high surrogate");
            if (r < 0) {
                if (Character.isHighSurrogate(cjkEmoji.charAt(epos)) && epos + 1 < cjkEmoji.length()) {
                    epos += 2;
                } else {
                    epos++;
                }
                continue;
            }
            int s = (int) ((long) r >>> 32);
            int e = (int) ((long) r & 0xFFFFFFFFL);
            check(s == epos && e > s && e <= cjkEmoji.length(),
                    "cjk/emoji span gap/overlap at pos=" + epos + " got=[" + s + "," + e + ")");
            check(!Character.isLowSurrogate(cjkEmoji.charAt(s)), "word start split surrogate pair at " + s);
            check(!(e < cjkEmoji.length() && Character.isLowSurrogate(cjkEmoji.charAt(e))),
                    "word end split surrogate pair at " + e);
            epos = e;
        }

        // 10. Boundary guards
        check(cache.wordAt(null, 0, en) == -1.0, "null text");
        check(cache.wordAt("", 0, en) == -1.0, "empty text");
        check(cache.wordAt("abc", -1, en) == -1.0, "negative off");
        check(cache.wordAt("abc", 3, en) == -1.0, "off == len");

        System.out.println("WordCacheTest: OK (hugeSet=" + hugeSetCalls + " hugeFol=" + hugeFolCalls
                + " hugeNext=" + hugeNextCalls + ")");
    }
}
