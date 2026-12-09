package dev.invar;

import java.util.Locale;

/**
 * Thread-safe reusable word-boundary lookup cache for {@link Host#wordAt(String, int)}.
 *
 * <p>Reuses a single {@code BreakIterator} per {@link Locale} and avoids calling {@code setText}
 * repeatedly on the same paragraph so ICU's internal CJK dictionary break cache stays hot across
 * word-by-word drag selection, while also answering repeated queries inside the last resolved span
 * in O(1). Plain Java (zero Android dependencies) so {@code WordCacheTest} runs on a plain JVM.
 */
final class WordCache {
    static final int MAX_CACHED_TEXT_LEN = 65536;

    interface Backend {
        void setText(String text);
        int following(int off);
        int previous();
        int ruleStatus();
        boolean isWord(int status);
        int done();
    }

    interface Factory {
        Backend create(Locale locale);
    }

    private final Factory factory;
    private Locale lastLocale;
    private Backend backend;
    private String lastText;
    private int lastStart = -1;
    private int lastEnd = -1;
    private double lastResult = -1;

    WordCache(Factory factory) {
        this.factory = factory;
    }

    synchronized double wordAt(String text, int off, Locale locale) {
        if (text == null || text.isEmpty() || off < 0 || off >= text.length()) {
            return -1;
        }
        Locale loc = locale != null ? locale : Locale.ROOT;
        if (backend == null || !loc.equals(lastLocale)) {
            backend = factory.create(loc);
            lastLocale = loc;
            lastText = null;
            lastStart = -1;
            lastEnd = -1;
            lastResult = -1;
        }
        boolean sameText = lastText != null && lastText.equals(text);
        if (sameText && off >= lastStart && off < lastEnd) {
            return lastResult;
        }
        if (!sameText) {
            backend.setText(text);
        }
        int done = backend.done();
        int end = backend.following(off);
        int status = backend.ruleStatus();
        int start = backend.previous();
        double res;
        if (end == done || start == done || !backend.isWord(status)) {
            res = -1;
        } else {
            res = start * 4294967296.0 + end;
        }
        if (text.length() <= MAX_CACHED_TEXT_LEN) {
            lastText = text;
            if (end != done && start != done && start <= off && off < end) {
                lastStart = start;
                lastEnd = end;
                lastResult = res;
            } else {
                lastStart = -1;
                lastEnd = -1;
                lastResult = -1;
            }
        } else {
            // Avoid pinning very large strings inside this cache or the underlying BreakIterator.
            backend.setText("");
            lastText = null;
            lastStart = -1;
            lastEnd = -1;
            lastResult = -1;
        }
        return res;
    }
}
