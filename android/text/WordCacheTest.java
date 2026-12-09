package dev.invar;

import java.text.BreakIterator;
import java.util.Locale;

/**
 * Pure-JDK unit test for {@link WordCache}: verifies BreakIterator reuse, warm setText avoidance,
 * O(1) intra-span hits (both word and non-word spans), locale invalidation, oversized-string
 * eviction, and exact parity against uncached {@link BreakIterator#getWordInstance(Locale)}.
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
        final String[] lastSetText = {null};

        WordCache cache = new WordCache(loc -> {
            factoryCalls[0]++;
            BreakIterator it = BreakIterator.getWordInstance(loc);
            return new WordCache.Backend() {
                private String cur = "";
                private int curEnd = BreakIterator.DONE;

                @Override public void setText(String text) {
                    setTextCalls[0]++;
                    lastSetText[0] = text;
                    cur = text;
                    it.setText(text);
                }
                @Override public int following(int off) {
                    followingCalls[0]++;
                    curEnd = it.following(off);
                    return curEnd;
                }
                @Override public int previous() { return it.previous(); }
                @Override public int ruleStatus() {
                    return curEnd == BreakIterator.DONE ? 0 : 1;
                }
                @Override public boolean isWord(int status) {
                    int start = it.current();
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

        // 4. Non-word gap ("   " at 5..8) resolves once and caches -1 across offsets 5..7
        double gap0 = cache.wordAt(para, 5, en);
        check(gap0 == -1.0, "space span must return -1");
        check(setTextCalls[0] == 1 && followingCalls[0] == 2,
                "same paragraph new span must keep setText warm: s=" + setTextCalls[0] + " q=" + followingCalls[0]);
        check(cache.wordAt(para, 6, en) == -1.0 && cache.wordAt(para, 7, en) == -1.0,
                "intra-gap hits must return -1");
        check(followingCalls[0] == 2, "intra-gap hits must not re-query following");

        // 5. Full offset-by-offset parity across entire paragraph with zero extra setText calls
        for (int off = 0; off < para.length(); off++) {
            double got = cache.wordAt(para, off, en);
            double exp = oracleWordAt(para, off, en);
            check(got == exp, "parity mismatch at off=" + off + " got=" + got + " exp=" + exp);
        }
        check(factoryCalls[0] == 1 && setTextCalls[0] == 1,
                "scanning whole paragraph must reuse BreakIterator and call setText only once: f="
                        + factoryCalls[0] + " s=" + setTextCalls[0]);

        // 6. Different paragraph reuses BreakIterator (factoryCalls stays 1, setTextCalls becomes 2)
        String para2 = "Second paragraph here";
        check(cache.wordAt(para2, 7, en) == oracleWordAt(para2, 7, en), "para2 parity");
        check(factoryCalls[0] == 1 && setTextCalls[0] == 2, "new paragraph reuses BreakIterator");

        // 7. Locale switch recreates BreakIterator and invalidates cached text/span
        check(cache.wordAt(para2, 7, Locale.CHINA) == oracleWordAt(para2, 7, Locale.CHINA), "locale switch parity");
        check(factoryCalls[0] == 2 && setTextCalls[0] == 3, "locale switch recreates BreakIterator");

        // 8. Oversized string (> MAX_CACHED_TEXT_LEN) is not retained in cache or BreakIterator
        StringBuilder sb = new StringBuilder(WordCache.MAX_CACHED_TEXT_LEN + 64);
        for (int i = 0; i < (WordCache.MAX_CACHED_TEXT_LEN + 64) / 8; i++) sb.append("word123 ");
        String huge = sb.toString();
        check(cache.wordAt(huge, 0, Locale.CHINA) == 7.0, "huge string query should still work");
        check("".equals(lastSetText[0]), "huge string must clear BreakIterator text to empty string");

        // 9. Boundary guards
        check(cache.wordAt(null, 0, en) == -1.0, "null text");
        check(cache.wordAt("", 0, en) == -1.0, "empty text");
        check(cache.wordAt("abc", -1, en) == -1.0, "negative off");
        check(cache.wordAt("abc", 3, en) == -1.0, "off == len");

        System.out.println("WordCacheTest: OK");
    }
}
