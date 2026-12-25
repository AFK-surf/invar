package dev.invar;

import java.util.Locale;

/**
 * Thread-safe reusable word-boundary lookup cache for {@link Host#wordAt(String, int)}.
 *
 * <p>Reuses a single {@code BreakIterator} per {@link Locale} over a bounded UTF-16 window
 * ({@code <= WIN_MAX} chars, never splitting surrogate pairs and never pinning oversized input
 * strings), avoids calling {@code setText} while queries remain inside the cached window so ICU's
 * internal CJK/Thai dictionary cache stays hot, answers repeated intra-span queries in O(1), and
 * advances sequentially via {@link Backend#next()} when stepping directly to the next token.
 * Plain Java (zero Android dependencies) so {@code WordCacheTest} runs on a plain JVM.
 */
final class WordCache {
    static final int WIN_MAX = 4096;
    static final int WIN_CORE = 4094;
    static final int WIN_HALF = 2048;
    static final int WIN_MARGIN = 256;
    static final int WIN_KEEP_CTX = 384;

    interface Backend {
        void setText(String text);
        int following(int off);
        int next();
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
    private String lastWindow;
    private int lastWinStart = -1;
    private int lastWinLen = 0;
    private int lastStart = -1;
    private int lastEnd = -1;
    private boolean lastIsWord = false;
    private boolean cursorAtEnd = false;

    WordCache(Factory factory) {
        this.factory = factory;
    }

    private static boolean isBreak(char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\u3000';
    }

    private void resetWindow() {
        lastWindow = null;
        lastWinStart = -1;
        lastWinLen = 0;
        lastStart = -1;
        lastEnd = -1;
        lastIsWord = false;
        cursorAtEnd = false;
    }

    synchronized double wordAt(String text, int off, Locale locale) {
        if (text == null || text.isEmpty() || off < 0 || off >= text.length()) {
            return -1;
        }
        int len = text.length();
        Locale loc = locale != null ? locale : Locale.ROOT;
        if (backend == null || !loc.equals(lastLocale)) {
            backend = factory.create(loc);
            lastLocale = loc;
            resetWindow();
        }

        int cwinStart = lastWinStart;
        int cwinLen = lastWinLen;
        int cwinEnd = cwinStart + cwinLen;
        boolean winCoversBounds = lastWindow != null && cwinLen > 0 && cwinStart >= 0 && cwinEnd <= len;
        int candLocal = off - cwinStart;
        boolean inCachedSpan = winCoversBounds && lastStart >= 0 && lastEnd > lastStart
                && candLocal >= lastStart && candLocal < lastEnd
                && (cwinStart == 0 || lastStart > 0)
                && (cwinEnd == len || lastEnd < cwinLen);
        boolean inSafeWindow = winCoversBounds
                && (cwinStart == 0 || off >= cwinStart + WIN_MARGIN)
                && (cwinEnd == len || off < cwinEnd - WIN_MARGIN);
        boolean winSame = (inCachedSpan || inSafeWindow)
                && (text == lastWindow && cwinStart == 0 && cwinLen == len
                    || text.regionMatches(cwinStart, lastWindow, 0, cwinLen));
        if (winSame && inCachedSpan) {
            return lastIsWord ? (cwinStart + lastStart) * 4294967296.0 + (cwinStart + lastEnd) : -1;
        }

        int winStart = cwinStart;
        int winLen = cwinLen;
        if (!winSame) {
            int winEnd;
            if (len <= WIN_MAX) {
                winStart = 0;
                winEnd = len;
            } else {
                int rawStart;
                int rawEnd;
                if (cwinLen > 0 && cwinStart >= 0 && cwinEnd <= len
                        && off >= cwinEnd - WIN_MARGIN && off <= cwinEnd + 512) {
                    rawStart = Math.max(0, off - WIN_KEEP_CTX);
                    rawEnd = Math.min(len, rawStart + WIN_CORE);
                    if (rawEnd == len) {
                        rawStart = Math.max(0, len - WIN_CORE);
                    }
                } else if (cwinLen > 0 && cwinStart >= 0 && cwinEnd <= len
                        && off < cwinStart + WIN_MARGIN && off + 512 >= cwinStart) {
                    rawEnd = Math.min(len, off + WIN_KEEP_CTX);
                    rawStart = Math.max(0, rawEnd - WIN_CORE);
                } else {
                    rawStart = Math.max(0, off - (WIN_HALF - 1));
                    rawEnd = Math.min(len, rawStart + WIN_CORE);
                    if (rawEnd == len) {
                        rawStart = Math.max(0, len - WIN_CORE);
                    }
                }
                winStart = rawStart;
                if (winStart > 0) {
                    int hi = off - WIN_MARGIN - 1;
                    for (int k = rawStart; k <= hi; k++) {
                        if (isBreak(text.charAt(k))) {
                            winStart = k + 1;
                            break;
                        }
                    }
                }
                winEnd = rawEnd;
                if (winEnd < len) {
                    int lo = off + WIN_MARGIN + 1;
                    for (int k = rawEnd - 1; k >= lo; k--) {
                        if (isBreak(text.charAt(k))) {
                            winEnd = k;
                            break;
                        }
                    }
                }
                if (winStart > 0 && Character.isLowSurrogate(text.charAt(winStart))) {
                    winStart--;
                }
                if (winEnd < len && Character.isHighSurrogate(text.charAt(winEnd - 1))) {
                    winEnd++;
                }
            }
            winLen = winEnd - winStart;
            String slice = (winStart == 0 && winEnd == len) ? text : text.substring(winStart, winEnd);
            lastWindow = slice;
            lastWinStart = winStart;
            lastWinLen = winLen;
            lastStart = -1;
            lastEnd = -1;
            lastIsWord = false;
            cursorAtEnd = false;
            backend.setText(slice);
        }

        int localOff = off - winStart;
        int done = backend.done();
        int start = -1;
        int end = done;
        int status = 0;
        boolean usedNext = false;

        if (winSame && lastEnd >= 0 && localOff == lastEnd) {
            if (!cursorAtEnd) {
                int synced = backend.next();
                cursorAtEnd = (synced == lastEnd);
            }
            if (cursorAtEnd) {
                int nextEnd = backend.next();
                if (nextEnd != done && nextEnd > localOff) {
                    start = localOff;
                    end = nextEnd;
                    status = backend.ruleStatus();
                    usedNext = true;
                } else {
                    cursorAtEnd = false;
                }
            }
        }
        if (!usedNext) {
            end = backend.following(localOff);
            status = backend.ruleStatus();
            start = backend.previous();
            cursorAtEnd = false;
        }

        boolean isWord = end != done && start != done && start < end && backend.isWord(status);
        double res = isWord ? (winStart + start) * 4294967296.0 + (winStart + end) : -1;
        if (end != done && start != done && start <= localOff && localOff < end) {
            lastStart = start;
            lastEnd = end;
            lastIsWord = isWord;
        } else {
            lastStart = -1;
            lastEnd = -1;
            lastIsWord = false;
            cursorAtEnd = false;
        }
        return res;
    }
}
