package dev.invar;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * MBView's two threads' hand-over (FrameMail) step by step, the two threads' turns said by the test, the native frame
 * waiting (android_host.c, frame_mail.h) as a pending flag: what the GL thread takes, in what order the GL context's
 * tasks run, when what lets go of a frame's pictures runs, and what of the frames made for a GL context gone is drawn.
 * Nothing reads a clock or starts a thread. Run: scripts/framemail_test.sh.
 */
public final class FrameMailTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("FrameMailTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    /** The native side and the rest, as a log of what was asked of them. */
    static final class Native implements FrameMail.Frames<String> {
        boolean made, pending, opsOnly;
        /** The frame made shows nothing new (frame_mail.h fm_quiet's say: told no part, the surface showing it whole). */
        boolean still;
        int published, takenShown, takenUnshown, droppedPending, frames, droppedMade;
        final List<String> glyphsDropped = new ArrayList<>();
        final List<String> merges = new ArrayList<>();
        final List<String> log;

        Native(List<String> log) {
            this.log = log;
        }

        /** The app's thread made a frame that presents (mb_host_present). */
        void present() {
            made = true;
        }

        @Override public boolean publish() {
            if (!made) return false;
            made = false;
            pending = true;
            published++;
            return true;
        }

        @Override public boolean quiet() {
            return made && still;
        }

        @Override public void dropMade() {
            made = false;
            droppedMade++;
        }

        @Override public boolean take(boolean shown) {
            if (!pending) return false;
            if (!shown && opsOnly) return false;
            pending = false;
            if (shown) takenShown++;
            else takenUnshown++;
            return true;
        }

        @Override public void dropPending() {
            pending = false;
            droppedPending++;
        }

        @Override public int built() {
            return frames++;
        }

        @Override public void merged(int from, int to) {
            merges.add(from + ">" + to);
        }

        @Override public String frameName() {
            return null;
        }

        @Override public void dropped(List<String> glyphs) {
            glyphsDropped.addAll(glyphs);
        }

        @Override public void failed(RuntimeException e) {
            log.add("failed " + e.getMessage());
        }
    }

    private static List<String> glyphs(String... g) {
        return new ArrayList<>(Arrays.asList(g));
    }

    /** A frame the app made and handed over. */
    private static boolean frame(FrameMail<String> m, Native n, long shows, String... g) {
        n.present();
        return m.handOver(shows, glyphs(g), false);
    }

    /** The GL thread draws (MBView.drawOnGl): tasks before the frame, the frame, what it retires, the tasks after. */
    private static FrameMail.Taken<String> draw(FrameMail<String> m, List<String> log) {
        FrameMail.Taken<String> t = m.take();
        if (t.took) m.runTasks(t.seq);
        log.add(t.took ? "draw" : "redraw");
        m.runAll(t.retire);
        m.runTasks(m.pendingSeqNow());
        return t;
    }

    /** Two frames handed over before the GL thread takes one: one drawn, the newest, with both's glyphs in order. */
    static void newestDrawn() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        check(frame(m, n, 10, "a", "b"), "the first handed over");
        check(frame(m, n, 20, "c"), "the second handed over");
        check(n.merges.equals(List.of("0>1")), "the first's latency frame merged into the second's: " + n.merges);
        FrameMail.Taken<String> t = m.take();
        check(t.took && n.takenShown == 1, "one taken");
        check(t.glyphs.equals(List.of("a", "b", "c")), "both's glyphs, in order: " + t.glyphs);
        check(t.shows == 20 && t.lat == 1, "shown when the second is, its latency frame");
        check(!m.take().took, "none left");
        check(m.takeDropped() == 1, "the first, never drawn, counted dropped");
        check(m.takeDropped() == 0, "read once: none since");
        // (one that presents nothing: no frame, its glyphs left for the next, counted as made)
        long made = m.made();
        List<String> placed = glyphs("d");
        check(!m.handOver(30, placed, false), "nothing presented, nothing handed over");
        check(placed.equals(List.of("d")) && m.made() == made + 1, "its glyphs kept for the next, a frame made");
    }

    /** The GL context's tasks in their order among the frames. */
    static void tasksAmongFrames() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        m.task(() -> log.add("t1"));
        frame(m, n, 0, "a");
        m.task(() -> log.add("t2"));
        m.runTasks(m.pendingSeqNow());
        check(log.equals(List.of("t1")), "before the frame pending, at once; not after it: " + log);
        draw(m, log);
        check(log.equals(List.of("t1", "draw", "t2")), "the one after it once it is drawn: " + log);
        m.task(() -> {
            throw new RuntimeException("t3");
        });
        m.task(() -> log.add("t4"));
        m.runTasks(m.pendingSeqNow());
        check(log.equals(List.of("t1", "draw", "t2", "failed t3", "t4")), "a task's failure said, the next run: " + log);
    }

    /**
     * What lets go of a frame's pictures (a picture freed, a native view dropped, a stream closed) runs only once a frame
     * made after it is on the screen: not while the frame kept is drawn again, nor as the GL thread's queue runs, nor
     * as a frame is taken only to read back.
     */
    static void retiredOnceShown() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        frame(m, n, 0);
        draw(m, log);
        // frame 1 on the screen; frame 2 being made frees what 1 draws
        m.retire(() -> log.add("free 42"));
        m.task(() -> log.add("t"));
        m.runTasks(m.pendingSeqNow());
        draw(m, log);
        check(m.redrawAsked(5, false), "a native view's picture changed");
        draw(m, log);
        check(log.equals(List.of("draw", "t", "redraw", "redraw")), "not while frame 1 is drawn again: " + log);
        // (and not with a frame that presents nothing)
        m.handOver(6, glyphs(), false);
        draw(m, log);
        check(!log.contains("free 42"), "not with a frame that presents nothing: " + log);
        frame(m, n, 7);
        draw(m, log);
        check(log.subList(log.size() - 2, log.size()).equals(List.of("draw", "free 42")),
                "once frame 2 is drawn, after it: " + log);

        // frame 3, made after a let go, taken to read back: not on the screen till drawn; then let go, whether it is
        // drawn again (the read back's frame owed) or the next is taken
        log.clear();
        m.retire(() -> log.add("free 43"));
        frame(m, n, 8);
        FrameMail.Taken<String> s = m.takeForSync();
        check(s.took && n.takenUnshown == 1 && m.redrawOwed(), "taken to read back, owed a drawing");
        m.runTasks(m.pendingSeqNow());
        check(log.isEmpty(), "not as it is read back: " + log);
        FrameMail.Taken<String> t = draw(m, log);
        check(!t.took && t.redraw && t.shows == 8, "drawn as the frame owed, when it was to be shown");
        check(log.equals(List.of("redraw", "free 43")), "let go once it is drawn: " + log);
        log.clear();
        m.retire(() -> log.add("free 44"));
        frame(m, n, 9);
        m.takeForSync();
        m.retire(() -> log.add("free 45"));
        frame(m, n, 10);
        draw(m, log);
        check(log.equals(List.of("draw", "free 44", "free 45")), "or the next taken: " + log);
    }

    /**
     * A GL context made anew: the frame waiting, made with glyphs in the atlas gone, let go undrawn, and so is each the
     * app's thread hands over till it is told; none of them counts as made for the new one; the first after is drawn.
     */
    static void contextAnew() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        frame(m, n, 0, "a");
        long made = m.made();
        check(m.redrawAsked(1, false), "a redraw owed");
        long gen = m.contextMade();
        check(!m.pending() && n.droppedPending == 1, "the frame waiting let go");
        check(!m.redrawOwed(), "the frame kept owed nothing");
        check(n.glyphsDropped.equals(List.of("a")), "its glyphs let go: " + n.glyphsDropped);
        // (the app's thread, not told yet, hands over a frame it laid out for the old atlas)
        check(!frame(m, n, 2, "b"), "a frame made before it was told not handed over");
        check(!m.pending() && n.droppedPending == 2 && n.glyphsDropped.equals(List.of("a", "b")), "let go, its glyphs too");
        check(!m.redrawAsked(3, false), "the frame kept not drawn again for it");
        check(m.made() == made + 1, "none counted made for the new context");
        check(!m.take().took, "nothing for the GL thread");
        m.contextTold(gen);
        check(frame(m, n, 4, "c"), "the first made after it was told handed over");
        check(m.made() == made + 2, "counted");
        FrameMail.Taken<String> t = m.take();
        check(t.took && t.glyphs.equals(List.of("c")) && t.shows == 4, "and drawn");
    }

    /**
     * The frames never drawn, each's place taken by a newer one while it waited, counted as they are: not one taken to
     * read back, nor one that presents nothing, nor a redraw of the frame kept; read and put back at once.
     */
    static void droppedCounted() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        frame(m, n, 0);
        draw(m, log);
        check(m.takeDropped() == 0, "one handed over, drawn: none dropped");
        // three handed over while the GL thread draws none of them: the first two's places taken
        frame(m, n, 1);
        frame(m, n, 2);
        frame(m, n, 3);
        check(m.takeDropped() == 2, "two never drawn");
        draw(m, log);
        check(m.takeDropped() == 0, "the newest drawn: none more");
        // (nor one presenting nothing, a redraw of the frame kept, one taken to read back and drawn as owed)
        m.handOver(4, glyphs(), false);
        check(m.redrawAsked(5, false), "a redraw");
        frame(m, n, 6);
        m.takeForSync();
        frame(m, n, 7);
        draw(m, log);
        check(m.takeDropped() == 0, "none of those dropped");
    }

    /**
     * Per-frame paced flag ownership: newer handOver overwrites older pendingPaced (no OR), redrawAsked carries its own
     * redrawPaced, takeForSync transfers pendingPaced to redrawPaced, took overwrites redrawPaced, and contextMade clears both.
     */
    static void pacedOwnership() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());

        // A=true overwritten by B=false -> draw B sees paced=false.
        n.present();
        check(m.handOver(10, glyphs("a"), true), "A handed over paced=true");
        n.present();
        check(m.handOver(20, glyphs("b"), false), "B handed over paced=false");
        FrameMail.Taken<String> t1 = m.take();
        check(t1.took && !t1.paced, "A=true overwritten by B=false -> paced=false");

        // A=false overwritten by B=true -> draw B sees paced=true.
        n.present();
        check(m.handOver(30, glyphs("c"), false), "A handed over paced=false");
        n.present();
        check(m.handOver(40, glyphs("d"), true), "B handed over paced=true");
        FrameMail.Taken<String> t2 = m.take();
        check(t2.took && t2.paced, "A=false overwritten by B=true -> paced=true");

        // redrawAsked(true) and redrawAsked(false).
        check(m.redrawAsked(50, true), "redrawAsked true");
        FrameMail.Taken<String> t3 = m.take();
        check(!t3.took && t3.redraw && t3.paced, "redraw takes redrawPaced=true");
        check(m.redrawAsked(60, false), "redrawAsked false");
        FrameMail.Taken<String> t4 = m.take();
        check(!t4.took && t4.redraw && !t4.paced, "redraw takes redrawPaced=false");
        // Plain expose (!took && !redraw) has paced=false.
        FrameMail.Taken<String> tIdle = m.take();
        check(!tIdle.took && !tIdle.redraw && !tIdle.paced, "idle take has paced=false");

        // takeForSync transfers pendingPaced -> redrawPaced.
        n.present();
        check(m.handOver(70, glyphs("e"), true), "handed over paced=true for sync");
        FrameMail.Taken<String> sync = m.takeForSync();
        check(sync.took, "takeForSync took pending");
        FrameMail.Taken<String> t5 = m.take();
        check(!t5.took && t5.redraw && t5.paced, "owed redraw after takeForSync inherits paced=true");

        // took overwrites redrawPaced (redrawPaced=true, then handOver(..., false) -> take sees paced=false).
        check(m.redrawAsked(80, true), "redrawAsked true before newer frame");
        n.present();
        check(m.handOver(90, glyphs("f"), false), "newer non-paced frame");
        FrameMail.Taken<String> t6 = m.take();
        check(t6.took && !t6.paced, "took overwrites redrawPaced");
        check(t6.redraw, "newer frame still owes a surface redraw");
        check(m.redrawAsked(91, false), "another redraw before a newer frame");
        n.present();
        check(m.handOver(92, glyphs("g"), false), "second newer frame");
        FrameMail.Taken<String> again = m.take();
        check(again.took && again.redraw, "consecutive frames can both owe a redraw");
        FrameMail.Taken<String> t7 = m.take();
        check(!t7.took && !t7.redraw && !t7.paced, "redrawPaced cleared after took");

        // contextMade drops the pending paced=true frame and redraw; subsequent take() neither takes nor redraws, with paced=false.
        n.present();
        check(m.handOver(100, glyphs("g"), true), "pending paced=true before contextMade");
        check(m.redrawAsked(110, true), "redraw paced=true before contextMade");
        long gen = m.contextMade();
        m.contextTold(gen);
        FrameMail.Taken<String> t8 = m.take();
        check(!t8.took && !t8.redraw && !t8.paced, "contextMade dropped pending paced frame and redraw (paced=false)");
    }

    /**
     * How a frame was made (Motion, PresentTracker's) goes with it alone: the newest handed over's taken (never the one
     * whose place it took), none for the frame kept drawn again, none after a read back or a GL context made anew; the
     * three-argument handOver says none.
     */
    static void motionOwnership() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        FrameMail.Motion a = new FrameMail.Motion(true, true, false, false, 3, 8_333_333L, 120f);
        FrameMail.Motion b = new FrameMail.Motion(false, false, true, true, 4, 16_666_667L, 120f, true, true);
        check(!a.voteTop && !a.settling, "old motion defaults");
        n.present();
        check(m.handOver(10, glyphs("a"), false, a), "A handed over with its motion");
        n.present();
        check(m.handOver(20, glyphs("b"), false, b), "B takes A's place");
        FrameMail.Taken<String> t1 = m.take();
        check(t1.took && t1.motion == b, "B's motion, not A's");
        check(t1.motion.voteTop && t1.motion.settling, "vote and glass state kept");
        check(t1.motion.following && t1.motion.paced && !t1.motion.active && t1.motion.continuityGen == 4 && t1.motion.periodNs == 16_666_667L,
                "its fields kept");
        check(t1.replaced, "B took the place of A, never drawn");
        check(a.vsyncNs == 0 && a.deadlineNs == 0, "neither said");
        FrameMail.Taken<String> t2 = m.take();
        check(!t2.took && t2.motion == null && !t2.replaced, "nothing taken: none");
        check(m.redrawAsked(30, false), "a picture changed");
        FrameMail.Taken<String> t3 = m.take();
        check(t3.redraw && t3.motion == null, "the frame kept drawn again: none");
        n.present();
        check(m.handOver(40, glyphs("c"), false), "three-argument handOver");
        FrameMail.Taken<String> t4 = m.take();
        check(t4.took && t4.motion == null, "none said: none");
        n.present();
        check(m.handOver(50, glyphs("d"), false, a), "D for a read back");
        FrameMail.Taken<String> s = m.takeForSync();
        check(s.took && s.motion == null, "a read back carries none");
        FrameMail.Taken<String> t5 = m.take();
        check(t5.redraw && t5.motion == null, "nor the frame drawn after it");
        n.present();
        check(m.handOver(60, glyphs("e"), false, a), "E pending");
        m.contextTold(m.contextMade());
        n.present();
        check(m.handOver(70, glyphs("f"), false), "F after a context made anew, none said");
        FrameMail.Taken<String> t6 = m.take();
        check(t6.took && t6.motion == null, "E's motion let go with it");
    }

    /**
     * Glyphs handed over with no frame after them (an atlas's pages given back as the app rests: MBView.glyphsOnly): taken
     * alone by the GL thread where no frame waits, else with the frame waiting, after its own, in the order put; let go
     * with a context gone, and not taken at all where the app's thread was not told of the context now.
     */
    static void glyphsAlone() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        List<String> placed = glyphs("a", "b");
        check(m.glyphsOnly(placed), "glyphs alone handed over");
        check(placed.isEmpty(), "the list handed over cleared");
        check(!m.pending(), "no frame pending for them");
        check(m.takeGlyphs().equals(List.of("a", "b")), "taken alone, in order");
        check(m.takeGlyphs().isEmpty(), "taken once");
        // a frame waiting: the glyphs go with it, after its own, none taken alone
        frame(m, n, 1, "c");
        check(m.glyphsOnly(glyphs("d")), "glyphs alone after a frame handed over");
        check(m.takeGlyphs().isEmpty(), "none taken alone while a frame waits");
        FrameMail.Taken<String> t = m.take();
        check(t.took && t.glyphs.equals(List.of("c", "d")), "with the frame, after its own: " + t.glyphs);
        // glyphs alone, then a frame: the frame takes them first
        check(m.glyphsOnly(glyphs("e")), "glyphs alone again");
        frame(m, n, 2, "f");
        FrameMail.Taken<String> t2 = m.take();
        check(t2.took && t2.glyphs.equals(List.of("e", "f")), "a frame after them takes them first: " + t2.glyphs);
        // a context made anew: glyphs waiting alone let go with the atlas gone
        check(m.glyphsOnly(glyphs("g")), "glyphs alone before the context goes");
        long gen = m.contextMade();
        check(n.glyphsDropped.equals(List.of("g")), "let go with the context: " + n.glyphsDropped);
        check(m.takeGlyphs().isEmpty(), "none left to take");
        // the app's thread not yet told of the context now: not taken, let go at once
        List<String> stale = glyphs("h");
        check(!m.glyphsOnly(stale), "not taken for a context the app's thread was not told of");
        check(stale.isEmpty() && n.glyphsDropped.equals(List.of("g", "h")), "let go: " + n.glyphsDropped);
        m.contextTold(gen);
        check(m.glyphsOnly(glyphs("i")) && m.takeGlyphs().equals(List.of("i")), "told: taken again");
    }

    /**
     * cancelWait() immediately unblocks a GL thread waiting in awaitFresh() (preventing onPause / surfaceDestroyed
     * main-thread ANR deadlocks), and resumeWait() restores normal waiting when the surface resumes.
     */
    static void cancelAwaitFresh() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        final long[] elapsedMs = {-1L};
        Thread waiter = new Thread(() -> {
            long t0 = System.nanoTime();
            m.awaitFresh(5000, () -> fail("nothing asked"));
            elapsedMs[0] = (System.nanoTime() - t0) / 1_000_000L;
        });
        waiter.start();
        try {
            long deadline = System.nanoTime() + 1_000_000_000L;
            while (waiter.getState() != Thread.State.TIMED_WAITING && System.nanoTime() < deadline) {
                Thread.sleep(1);
            }
            check(waiter.getState() == Thread.State.TIMED_WAITING, "awaitFresh entered TIMED_WAITING before cancel");
            m.cancelWait();
            waiter.join(1000);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        check(!waiter.isAlive() && elapsedMs[0] >= 0 && elapsedMs[0] < 500,
                "cancelWait unblocked awaitFresh promptly: elapsed=" + elapsedMs[0] + "ms");

        // While cancelled (surfaceDestroyed / onPause), awaitFresh returns immediately without sleeping.
        long t1 = System.nanoTime();
        m.awaitFresh(1000, () -> fail("nothing asked"));
        long immediateMs = (System.nanoTime() - t1) / 1_000_000L;
        check(immediateMs < 100, "cancelled awaitFresh returned immediately: " + immediateMs + "ms");

        // Repeated pause -> surfaceDestroyed -> resume -> surfaceCreated cycles remain idempotent and resume cleanly.
        m.cancelWait();
        m.resumeWait();
        m.resumeWait();
        final boolean[] wokeAfterHandOver = {false};
        final boolean[] handedOver = {false};
        final long[] elapsed2 = {-1L};
        Thread waiter2 = new Thread(() -> {
            long t0 = System.nanoTime();
            m.awaitFresh(2000, () -> fail("nothing asked"));
            elapsed2[0] = (System.nanoTime() - t0) / 1_000_000L;
            synchronized (m) {
                wokeAfterHandOver[0] = handedOver[0];
            }
        });
        waiter2.start();
        try {
            long deadline = System.nanoTime() + 1_000_000_000L;
            while (waiter2.getState() != Thread.State.TIMED_WAITING && System.nanoTime() < deadline) {
                Thread.sleep(1);
            }
            check(waiter2.getState() == Thread.State.TIMED_WAITING, "resumed awaitFresh entered TIMED_WAITING");
            n.present();
            synchronized (m) {
                handedOver[0] = true;
                m.handOver(1, glyphs("x"), false);
            }
            waiter2.join(1000);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        check(!waiter2.isAlive() && wokeAfterHandOver[0] && elapsed2[0] >= 0 && elapsed2[0] < 500,
                "resumed awaitFresh woke on handOver: elapsed=" + elapsed2[0] + "ms");
    }

    /**
     * Frames overwritten during eglSwapBuffers() are drained by finishSwap() and attributed to the stalled swap
     * rather than spilling onto the next healthy frame.
     */
    static void swapPhaseDropsAttributedToSameFrame() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());

        // Frame 1 handed over and taken by GL thread (drawOnGl drains pre-swap drops -> 0).
        check(frame(m, n, 10, "f1"), "frame 1 handed over");
        FrameMail.Taken<String> t1 = m.take();
        check(t1.took && m.takeDropped() == 0, "frame 1 starts with 0 pre-swap drops");

        // While Frame 1 blocks in eglSwapBuffers(), app thread hands over 5 frames (4 overwrites).
        for (int i = 2; i <= 6; i++) {
            check(frame(m, n, i * 10L, "f" + i), "swap-phase frame " + i + " handed over");
        }
        // finishSwap() drains swap-phase overwrites into Frame 1's single glDrawn() report.
        int frame1Dropped = m.takeDropped();
        check(frame1Dropped == 4, "all 4 swap-phase overwrites attributed to Frame 1: " + frame1Dropped);

        // Next healthy frame (Frame 6) draws cleanly with 0 spilled drops.
        FrameMail.Taken<String> t6 = m.take();
        check(t6.took && t6.shows == 60L, "newest pending frame 6 taken next");
        int frame6Dropped = m.takeDropped();
        check(frame6Dropped == 0, "next healthy frame sees 0 spilled drops: " + frame6Dropped);
    }

    /** Whether a frame took the place of one never drawn (PresentTracker's): said to the first taken after, once. */
    static void replacedOwnership() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        FrameMail.Motion said = new FrameMail.Motion(true, true, false, false, 3, 8_333_333L, 120f, false, false, 120f, 40, 50);
        check(said.vsyncNs == 40 && said.deadlineNs == 50, "its vsync and deadline");
        n.present();
        m.handOver(10, glyphs("a"), false, said);
        check(!m.take().replaced, "none waiting before it");
        for (int k = 0; k < 3; k++) {
            n.present();
            m.handOver(20 + k, glyphs("b"), false, said);
        }
        FrameMail.Taken<String> t = m.take();
        check(t.replaced && t.motion == said, "two before it never drawn");
        n.present();
        m.handOver(30, glyphs("c"), false, said);
        check(!m.take().replaced, "said once");
        // (the one taken for a read back is drawn as a redraw: what it replaced is not the next's)
        for (int k = 0; k < 2; k++) {
            n.present();
            m.handOver(40 + k, glyphs("d"), false, said);
        }
        check(m.takeForSync().took, "read back");
        n.present();
        m.handOver(50, glyphs("e"), false, said);
        check(!m.take().replaced, "nothing waiting as it was handed over");
        for (int k = 0; k < 2; k++) {
            n.present();
            m.handOver(60 + k, glyphs("f"), false, said);
        }
        m.contextTold(m.contextMade());
        n.present();
        m.handOver(70, glyphs("g"), false, said);
        check(!m.take().replaced, "nor across a context made anew");
    }

    /** A frame the app made and handed over, its view saying it may be let go as showing nothing new. */
    private static boolean frameQ(FrameMail<String> m, Native n, long shows, String... g) {
        n.present();
        return m.handOver(shows, glyphs(g), false, null, true);
    }

    /** A frame made that shows nothing new (quiet): let go, never handed over, with nothing else riding on a frame drawn. */
    static void quietFrames() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        check(frameQ(m, n, 10, "a"), "a frame handed over");
        FrameMail.Taken<String> t = draw(m, log);
        check(t.took && !t.afterQuiet, "drawn, after nothing let go");
        // (a spinner between its steps: said to differ nowhere)
        n.still = true;
        long made = m.made();
        int published = n.published;
        for (int k = 0; k < 5; k++) check(!frameQ(m, n, 20 + k), "quiet frame " + k + " not handed over (no swap)");
        check(n.published == published && n.droppedMade == 5 && m.quiet() == 5, "let go, none published");
        check(m.made() == made + 5, "each counted as made (awaitFresh)");
        check(!m.pending() && !m.take().took, "nothing to draw");
        // (the step: what is shown after them is not chained to the frame shown before)
        n.still = false;
        check(frameQ(m, n, 30, "b"), "the next that differs handed over");
        t = draw(m, log);
        check(t.took && t.afterQuiet, "taken after quiet frames: PresentTracker not to chain it");
        check(frameQ(m, n, 40, "c"), "one after it");
        t = draw(m, log);
        check(t.took && !t.afterQuiet, "said once, to the first taken after them");

        // what rides on a frame drawn keeps a quiet frame handed over (drawn as any)
        n.still = true;
        check(frameQ(m, n, 50, "g"), "glyphs to put in the atlases: handed over");
        draw(m, log);
        m.task(() -> log.add("t"));
        check(frameQ(m, n, 51), "a GL task waiting: handed over");
        draw(m, log);
        m.retire(() -> log.add("free"));
        check(frameQ(m, n, 52), "something to let go once a frame is shown: handed over");
        draw(m, log);
        check(log.contains("t") && log.contains("free"), "the task and the retire done with it: " + log);
        n.still = false;
        check(frameQ(m, n, 53), "a frame waiting");
        n.still = true;
        check(frameQ(m, n, 54), "one made while another waits: handed over in its place");
        check(m.takeDropped() == 1, "the one waiting replaced");
        draw(m, log);
        check(m.redrawAsked(55, false), "the frame kept owed a drawing");
        check(frameQ(m, n, 56), "a redraw owed: handed over");
        draw(m, log);
        // (glyphs handed over alone, no frame to take them yet)
        check(m.glyphsOnly(glyphs("p")), "glyphs alone");
        check(frameQ(m, n, 57), "glyphs waiting for a frame: handed over");
        t = draw(m, log);
        check(t.glyphs.equals(List.of("p")), "they go with it: " + t.glyphs);
        check(!frameQ(m, n, 58), "with none of those: let go");

        // (read back: the frame taken for it is not shown, what was let go before the next taken's to be after)
        n.still = false;
        check(frameQ(m, n, 60), "a frame");
        draw(m, log);
        n.still = true;
        check(!frameQ(m, n, 61), "quiet");
        n.still = false;
        check(frameQ(m, n, 62), "handed over");
        FrameMail.Taken<String> s = m.takeForSync();
        check(s.took && !s.afterQuiet, "taken for a read back: never swapped itself");
        check(frameQ(m, n, 63), "the next");
        t = draw(m, log);
        check(t.took && t.afterQuiet, "the next taken after the quiet frames, read back between: " + t.afterQuiet);

        // (a GL context made anew: the frames let go before it are not the new surface's)
        n.still = true;
        check(!frameQ(m, n, 70), "quiet");
        m.contextTold(m.contextMade());
        n.still = false;
        check(frameQ(m, n, 71), "the first for the new context");
        t = draw(m, log);
        check(t.took && !t.afterQuiet, "nothing let go since the context was made");

        // what its view says: a native view's picture came with it (it reaches the surface only as a frame is drawn,
        // NativeViews.latch), or the view's drawing not the one set up or not the last drawn (another view's GL
        // context): handed over, drawn
        n.still = true;
        check(!frameQ(m, n, 80), "quiet, as its view may");
        long q = m.quiet();
        n.present();
        check(m.handOver(81, glyphs(), false, null, FrameMail.mayQuiet(true, 3, 3, 3)), "a picture with it: handed over");
        t = draw(m, log);
        check(t.took && m.quiet() == q, "drawn (its picture latched), not let go");
        n.present();
        check(m.handOver(82, glyphs(), false, null, FrameMail.mayQuiet(false, 3, 4, 3)), "another view set up since: handed over");
        draw(m, log);
        n.present();
        check(m.handOver(83, glyphs(), false, null, FrameMail.mayQuiet(false, 3, 3, 4)), "another view drew last: handed over");
        draw(m, log);
        n.present();
        check(m.handOver(84, glyphs(), false, null, FrameMail.mayQuiet(false, 0, 0, 0)), "a view never set up: handed over");
        draw(m, log);
        n.present();
        check(!m.handOver(85, glyphs(), false, null, FrameMail.mayQuiet(false, 3, 3, 3)), "its own, set up, the last drawn: let go");
        n.present();
        check(m.handOver(86, glyphs(), false), "handed over where its view says nothing (mayQuiet false)");
        draw(m, log);
    }

    /** A read back with a frame waiting: the tasks before it and every texture, never a stream's later frame. */
    private static void readBackTextures() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.task(() -> log.add("before"));
        n.present();
        m.handOver(1, glyphs(), false);
        m.task(() -> log.add("stream"));
        m.texture(() -> log.add("icon"));
        FrameMail.Taken<String> t = m.takeForSync();
        check(t.took, "the frame waiting taken to read back");
        log.clear();
        m.runForRead(t);
        check(log.equals(Arrays.asList("before", "icon")), "the icon made, the later stream's frame not latched: " + log);
        n.present();
        m.handOver(2, glyphs(), false);
        log.clear();
        m.runTasks(m.take().seq);
        check(log.contains("stream") && !log.contains("icon"), "the stream's frame with the frame after it: " + log);
        // (no frame waiting: the textures still)
        m.texture(() -> log.add("alone"));
        m.runForRead(m.takeForSync());
        check(log.contains("alone"), "a texture made with no frame waiting");
        // (a texture among the frames as any task is)
        log.clear();
        m.texture(() -> log.add("first"));
        n.present();
        m.handOver(3, glyphs(), false);
        m.texture(() -> log.add("second"));
        long seq = m.take().seq;
        log.clear();
        m.runTasks(seq);
        check(log.equals(Arrays.asList("first")), "textures before the frame they were asked before: " + log);
    }

    /** If a glSync times out before starting, glyphs handed via glyphsOnly keep strict order after pending frames. */
    private static void glSyncTimeoutKeepsGlyphOrder() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        final java.util.concurrent.atomic.AtomicInteger skipped = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicReference<Runnable> queued =
                new java.util.concurrent.atomic.AtomicReference<>();
        final GlSyncCoordinator coord = new GlSyncCoordinator();

        // Case 1: Frame N waiting with older glyph A, then sync adds newer glyph B (e.g. after atlas growth) and times out.
        n.present();
        m.handOver(1, new ArrayList<>(Arrays.asList("A")), false);
        ArrayList<String> placedB = new ArrayList<>(Arrays.asList("B"));
        check(m.glyphsOnly(placedB) && placedB.isEmpty(), "glyphsOnly takes newer glyphs");
        int rc = coord.submit(() -> true, 50L, r -> { queued.set(r); return true; },
                () -> { fail("timed-out glSync must not run"); return true; },
                skipped::incrementAndGet, null, null, null);
        check(rc == GlSyncCoordinator.TIMED_OUT, "glSync timed out before GL drained");
        queued.get().run();
        check(skipped.get() == 1, "skip ran on cancelled glSync");
        // Recovery path mirrors MBView.glSyncJob: runForRead(t) then MBText.upload(t.glyphs).
        FrameMail.Taken<String> t1 = m.takeForSync();
        m.runForRead(t1);
        check(t1.took && t1.glyphs.equals(Arrays.asList("A", "B")),
                "older pending glyph A must upload before newer sync glyph B: " + t1.glyphs);
        check(m.takeGlyphs().isEmpty(), "glyphs uploaded exactly once");

        // Case 2: No pending frame; sync adds C and times out -> takeForSync moves C into t.glyphs once.
        ArrayList<String> placedC = new ArrayList<>(Arrays.asList("C"));
        check(m.glyphsOnly(placedC) && placedC.isEmpty(), "glyphsOnly takes C without pending frame");
        FrameMail.Taken<String> t2 = m.takeForSync();
        m.runForRead(t2);
        check(!t2.took && t2.glyphs.equals(Arrays.asList("C")), "idle sync glyph C uploaded once: " + t2.glyphs);
        check(m.takeGlyphs().isEmpty(), "C not uploaded twice");

        // Case 2b: Ops-only 3D hand-off (pendingSeq stays set because take(false) returns false):
        // takeForSync must still carry glyphs added by glyphsOnly so GL uploads them before draining ops.
        Native opsOnlyNative = new Native(new ArrayList<>());
        opsOnlyNative.opsOnly = true;
        FrameMail<String> mo = new FrameMail<>(opsOnlyNative);
        opsOnlyNative.present();
        check(mo.handOver(10, new ArrayList<>(), false), "ops-only hand-off published");
        ArrayList<String> placedD = new ArrayList<>(Arrays.asList("D"));
        check(mo.glyphsOnly(placedD) && placedD.isEmpty(), "glyphsOnly accepts D during ops-only hand-off");
        FrameMail.Taken<String> t3 = mo.takeForSync();
        mo.runForRead(t3);
        check(!t3.took && t3.glyphs.equals(Arrays.asList("D")),
                "ops-only hand-off must still upload sync glyph D: " + t3.glyphs);
        check(mo.takeGlyphs().isEmpty() && mo.takeForSync().glyphs.isEmpty(), "D uploaded exactly once");
        FrameMail.Taken<String> t3Draw = mo.take();
        check(t3Draw.took && t3Draw.glyphs.isEmpty(), "subsequent draw takes ops-only hand-off without duplicating D");

        // Case 3: Old-context glyphs are rejected by glyphsOnly.
        m.contextMade();
        ArrayList<String> stale = new ArrayList<>(Arrays.asList("stale"));
        check(!m.glyphsOnly(stale) && stale.isEmpty(), "glyphsOnly drops glyphs from old context");

        // Slot contract: abort() after tryFinish() must be a no-op so await() still returns true.
        GlSyncCoordinator.Slot doneSlot = new GlSyncCoordinator.Slot(null);
        check(doneSlot.tryBegin() && doneSlot.tryFinish(), "slot committed");
        doneSlot.abort();
        check(doneSlot.await(1000L, System::nanoTime), "abort after tryFinish must still observe COMPLETED");

        // Reverse contract: tryFinish() after abort() returns false and await() returns false.
        GlSyncCoordinator.Slot abortedSlot = new GlSyncCoordinator.Slot(null);
        abortedSlot.abort();
        check(!abortedSlot.tryFinish() && !abortedSlot.await(1000L, System::nanoTime),
                "tryFinish after abort must observe ABORTED");
    }

    static void glSyncCoordinatorAbortDoesNotWaitForGl() {
        final java.util.concurrent.CountDownLatch entered = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch release = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch glDone = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.atomic.AtomicInteger skipped = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicInteger undone = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicInteger committed = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicInteger afterRuns = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicReference<Runnable> queued =
                new java.util.concurrent.atomic.AtomicReference<>();
        final GlSyncCoordinator coord = new GlSyncCoordinator();

        // 1) Dead/paused view rejects without enqueuing.
        int notQueued = coord.submit(() -> false, 2000L, r -> { queued.set(r); return true; },
                () -> true, skipped::incrementAndGet, undone::incrementAndGet,
                committed::incrementAndGet, afterRuns::incrementAndGet);
        check(notQueued == GlSyncCoordinator.NOT_ENQUEUED && queued.get() == null, "paused returns NOT_ENQUEUED");

        // 2) AliveCheck evaluated inside lock: pause racing before lock entry returns NOT_ENQUEUED immediately.
        final java.util.concurrent.atomic.AtomicBoolean alive = new java.util.concurrent.atomic.AtomicBoolean(true);
        long t0 = System.nanoTime();
        int raceRc = coord.submit(() -> {
            alive.set(false);
            coord.abortAll();
            return alive.get();
        }, 2000L, r -> { queued.set(r); return true; },
                () -> true, skipped::incrementAndGet, undone::incrementAndGet,
                committed::incrementAndGet, afterRuns::incrementAndGet);
        long raceMs = (System.nanoTime() - t0) / 1_000_000L;
        check(raceRc == GlSyncCoordinator.NOT_ENQUEUED && raceMs < 500L, "aliveCheck under lock prevents missed abort");

        // 3) Abort before GL starts skips work and fires onSkip exactly once.
        queued.set(null);
        Thread preAbortWaiter = new Thread(() -> {
            int rc = coord.submit(() -> true, 2000L, r -> { queued.set(r); return true; },
                    () -> { fail("must not run after pre-abort"); return true; },
                    skipped::incrementAndGet, undone::incrementAndGet,
                    committed::incrementAndGet, afterRuns::incrementAndGet);
            check(rc == GlSyncCoordinator.ABORTED, "pre-abort wakes waiter");
        });
        preAbortWaiter.start();
        while (queued.get() == null) Thread.yield();
        coord.abortAll();
        try { preAbortWaiter.join(2000L); } catch (InterruptedException e) { throw new RuntimeException(e); }
        check(!preAbortWaiter.isAlive(), "pre-abort waiter returned");
        queued.get().run();
        check(skipped.get() == 1 && undone.get() == 0 && committed.get() == 0 && afterRuns.get() == 0,
                "pre-aborted job skipped cleanly");

        // 4) Unstarted timeout fires when GL queue never drains.
        queued.set(null);
        t0 = System.nanoTime();
        int timeoutRc = coord.submit(() -> true, 60L, r -> { queued.set(r); return true; },
                () -> { fail("must not run after pre-start timeout"); return true; },
                skipped::incrementAndGet, undone::incrementAndGet,
                committed::incrementAndGet, afterRuns::incrementAndGet);
        long timeoutMs = (System.nanoTime() - t0) / 1_000_000L;
        check(timeoutRc == GlSyncCoordinator.TIMED_OUT && timeoutMs < 1000L, "unstarted job times out");
        // Simulate GL thread exiting without running queued runnable -> discardUnstarted releases once.
        coord.discardUnstarted();
        coord.discardUnstarted();
        check(skipped.get() == 2, "discardUnstarted releases dropped unstarted job exactly once");
        queued.get().run();
        check(skipped.get() == 2, "late runnable after discardUnstarted does not double-skip");

        // 5) Started GL work outlasting timeout does NOT time out (cold shader compile succeeds).
        final java.util.concurrent.atomic.AtomicReference<Thread> slowGlRef =
                new java.util.concurrent.atomic.AtomicReference<>();
        int slowRc = coord.submit(() -> true, 50L, r -> {
            Thread gt = new Thread(r);
            slowGlRef.set(gt);
            gt.start();
            return true;
        }, () -> {
            try { Thread.sleep(150L); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            return true;
        }, skipped::incrementAndGet, undone::incrementAndGet,
                committed::incrementAndGet, afterRuns::incrementAndGet);
        try { slowGlRef.get().join(2000L); } catch (InterruptedException e) { throw new RuntimeException(e); }
        check(slowRc == GlSyncCoordinator.COMPLETED && committed.get() == 1 && undone.get() == 0,
                "started job longer than timeout completes without abort or undo");

        // 6) Slow GL call already running: abortAll() runs on its OWN thread with bounded join so holding
        //    the slot monitor across GL work fails instead of deadlocking. Waiter returns immediately AND
        //    GL calls onUndo once it finishes.
        final java.util.concurrent.atomic.AtomicInteger result = new java.util.concurrent.atomic.AtomicInteger(-1);
        final java.util.concurrent.atomic.AtomicReference<Thread> glThreadRef =
                new java.util.concurrent.atomic.AtomicReference<>();
        Thread waiter = new Thread(() -> {
            int rc = coord.submit(() -> true, 2000L, r -> {
                Thread gt = new Thread(r);
                glThreadRef.set(gt);
                gt.start();
                return true;
            }, () -> {
                entered.countDown();
                try { release.await(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
                glDone.countDown();
                return true;
            }, skipped::incrementAndGet, undone::incrementAndGet,
                    committed::incrementAndGet, afterRuns::incrementAndGet);
            result.set(rc);
        });
        waiter.start();
        try {
            check(entered.await(2L, java.util.concurrent.TimeUnit.SECONDS), "GL task started");
            Thread aborter = new Thread(coord::abortAll);
            aborter.start();
            aborter.join(1000L);
            check(!aborter.isAlive(), "abortAll returned immediately without waiting on GL work");
            waiter.join(1000L);
            check(!waiter.isAlive() && result.get() == GlSyncCoordinator.ABORTED,
                    "waiter returned immediately while GL task still blocked");
            check(glDone.getCount() == 1, "GL task still blocked when abort and waiter already returned");
            release.countDown();
            glThreadRef.get().join(2000L);
            check(glDone.getCount() == 0 && undone.get() == 1 && committed.get() == 1,
                    "aborted started job triggers onUndo instead of onCommit");
        } catch (InterruptedException e) {
            throw new RuntimeException(e);
        }

        // 7) Concurrent callers do not overwrite each other's slot.
        final java.util.concurrent.CountDownLatch bothEntered = new java.util.concurrent.CountDownLatch(2);
        final java.util.concurrent.CountDownLatch releaseBoth = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.atomic.AtomicInteger rcA = new java.util.concurrent.atomic.AtomicInteger(-1);
        final java.util.concurrent.atomic.AtomicInteger rcB = new java.util.concurrent.atomic.AtomicInteger(-1);
        final java.util.concurrent.atomic.AtomicReference<Thread> glA = new java.util.concurrent.atomic.AtomicReference<>();
        final java.util.concurrent.atomic.AtomicReference<Thread> glB = new java.util.concurrent.atomic.AtomicReference<>();
        Thread wA = new Thread(() -> rcA.set(coord.submit(() -> true, 2000L, r -> {
            Thread gt = new Thread(r);
            glA.set(gt);
            gt.start();
            return true;
        }, () -> {
            bothEntered.countDown();
            try { releaseBoth.await(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            return true;
        }, null, null, null, null)));
        Thread wB = new Thread(() -> rcB.set(coord.submit(() -> true, 2000L, r -> {
            Thread gt = new Thread(r);
            glB.set(gt);
            gt.start();
            return true;
        }, () -> {
            bothEntered.countDown();
            try { releaseBoth.await(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            return true;
        }, null, null, null, null)));
        wA.start();
        wB.start();
        try {
            check(bothEntered.await(2L, java.util.concurrent.TimeUnit.SECONDS), "both concurrent calls running");
            Thread aborter2 = new Thread(coord::abortAll);
            aborter2.start();
            aborter2.join(1000L);
            check(!aborter2.isAlive(), "concurrent abortAll did not block");
            wA.join(1000L);
            wB.join(1000L);
            check(rcA.get() == GlSyncCoordinator.ABORTED && rcB.get() == GlSyncCoordinator.ABORTED,
                    "both concurrent waiters aborted immediately");
            releaseBoth.countDown();
            glA.get().join(2000L);
            glB.get().join(2000L);
        } catch (InterruptedException e) {
            throw new RuntimeException(e);
        }
    }

    static void threeDBacklogThrottlesSlowGl() {
        final boolean[] nextHas3d = {true};
        final int[] inputWhilePaused = {0};
        class Fake3d implements FrameMail.Frames<String> {
            boolean made, last3d;
            final ArrayList<Integer> q = new ArrayList<>();
            final ArrayList<Integer> got = new ArrayList<>();
            final ArrayList<Integer> pubAt = new ArrayList<>();
            int maxPendingAge;
            int glTick;
            @Override public boolean publish() {
                if (!made) return false;
                made = false;
                last3d = nextHas3d[0];
                return true;
            }
            @Override public boolean lastPublishedHad3d() { return last3d; }
            @Override public boolean quiet() { return false; }
            @Override public void dropMade() { made = false; }
            @Override public boolean take(boolean shown) {
                for (int t0 : pubAt) {
                    int age = glTick - t0;
                    if (age > maxPendingAge) maxPendingAge = age;
                }
                pubAt.clear();
                got.addAll(q);
                q.clear();
                return true;
            }
            @Override public void dropPending() { q.clear(); pubAt.clear(); }
            @Override public int built() { return -1; }
            @Override public void merged(int from, int to) {}
            @Override public String frameName() { return null; }
            @Override public void dropped(List<String> glyphs) {}
            @Override public void failed(RuntimeException e) { throw e; }
        }
        Fake3d n = new Fake3d();
        FrameMail<String> mail = new FrameMail<>(n);
        mail.contextTold(mail.contextMade());
        int maxPending = 0;
        int frameSeq = 0;
        int woke = 0;
        // GL takes 3x longer than logic across 300 3D frames.
        for (int tick = 1; frameSeq < 300 || mail.pending(); tick++) {
            n.glTick = tick;
            if (frameSeq < 300) {
                if (mail.pauseIf3dBacklogFull()) {
                    // Logic thread stays free to process touch/messages while throttled.
                    inputWhilePaused[0]++;
                } else {
                    frameSeq++;
                    n.made = true;
                    n.q.add(frameSeq);
                    n.pubAt.add(tick);
                    check(mail.handOver(tick, glyphs(), false), "3D frame handed over");
                }
            }
            int p = mail.pending3dFrames();
            if (p > maxPending) maxPending = p;
            check(p <= FrameMail.MAX_PENDING_3D_FRAMES, "3D backlog never exceeds 2: " + p);
            if (tick % 3 == 0 && mail.pending()) {
                FrameMail.Taken<String> tk = mail.take();
                check(tk.took, "GL took pending 3D frame");
                if (tk.wakeForBacklog) woke++;
            }
        }
        check(maxPending == FrameMail.MAX_PENDING_3D_FRAMES, "backlog reached cap 2");
        check(inputWhilePaused[0] > 0 && woke > 0, "input processed while paused and GL woke logic");
        check(n.maxPendingAge <= 6, "latency bounded (did not grow over 300 frames): " + n.maxPendingAge);
        check(n.got.size() == 300, "all 300 frames' 3D updates preserved: " + n.got.size());
        for (int i = 0; i < 300; i++) {
            check(n.got.get(i) == i + 1, "3D update order preserved at " + i);
        }

        // Plain 2D UI (no 3D ops) must never throttle even across 20 consecutive frames.
        nextHas3d[0] = false;
        for (int i = 0; i < 20; i++) {
            check(!mail.pauseIf3dBacklogFull(), "plain 2D frame must not throttle at " + i);
            n.made = true;
            check(mail.handOver(1000 + i, glyphs(), false), "2D frame handed over");
            check(mail.pending3dFrames() == 0, "plain 2D pending3dFrames stays 0");
        }
        mail.take();
    }

    static void threeDBacklogRaceNoLostWakeup() {
        final boolean[] has3d = {true};
        class Fake3d implements FrameMail.Frames<String> {
            boolean made;
            @Override public boolean publish() {
                if (!made) return false;
                made = false;
                return true;
            }
            @Override public boolean lastPublishedHad3d() { return has3d[0]; }
            @Override public boolean quiet() { return false; }
            @Override public void dropMade() { made = false; }
            @Override public boolean take(boolean shown) { return true; }
            @Override public void dropPending() {}
            @Override public int built() { return -1; }
            @Override public void merged(int from, int to) {}
            @Override public String frameName() { return null; }
            @Override public void dropped(List<String> glyphs) {}
            @Override public void failed(RuntimeException e) { throw e; }
        }
        Fake3d n = new Fake3d();
        FrameMail<String> mail = new FrameMail<>(n);
        mail.contextTold(mail.contextMade());
        for (int iter = 0; iter < 500; iter++) {
            n.made = true;
            mail.handOver(iter * 2L, glyphs(), false);
            n.made = true;
            mail.handOver(iter * 2L + 1L, glyphs(), false);
            final java.util.concurrent.CyclicBarrier gate = new java.util.concurrent.CyclicBarrier(2);
            final boolean[] paused = {false};
            final boolean[] woke = {false};
            Thread logicT = new Thread(() -> {
                try { gate.await(); } catch (Exception e) { throw new RuntimeException(e); }
                paused[0] = mail.pauseIf3dBacklogFull();
            });
            Thread glT = new Thread(() -> {
                try { gate.await(); } catch (Exception e) { throw new RuntimeException(e); }
                woke[0] = mail.take().wakeForBacklog;
            });
            logicT.start();
            glT.start();
            try {
                logicT.join(2000L);
                glT.join(2000L);
            } catch (InterruptedException e) {
                throw new RuntimeException(e);
            }
            if (paused[0]) {
                // Either GL already woke logic via take(), OR take() ran first so pending3dFrames would be 0.
                // Since backlog was 2 before both started, pauseIf3dBacklogFull()==true strictly guarantees
                // it entered the lock BEFORE take(), so take() MUST observe backlogWakePending==true!
                check(woke[0], "lost wakeup in pauseIf3dBacklogFull/take race at iter " + iter);
            }
        }
    }

    static void threeDBacklogPauseResumeAndClear() {
        class Fake3d implements FrameMail.Frames<String> {
            boolean made;
            @Override public boolean publish() {
                if (!made) return false;
                made = false;
                return true;
            }
            @Override public boolean lastPublishedHad3d() { return true; }
            @Override public boolean quiet() { return false; }
            @Override public void dropMade() { made = false; }
            @Override public boolean take(boolean shown) { return true; }
            @Override public void dropPending() {}
            @Override public int built() { return -1; }
            @Override public void merged(int from, int to) {}
            @Override public String frameName() { return null; }
            @Override public void dropped(List<String> glyphs) {}
            @Override public void failed(RuntimeException e) { throw e; }
        }
        Fake3d n = new Fake3d();
        FrameMail<String> mail = new FrameMail<>(n);
        mail.contextTold(mail.contextMade());
        // (a) Preserved context across pause/surfaceDestroyed/onResume at backlog == 2.
        n.made = true;
        mail.handOver(1, glyphs(), false);
        n.made = true;
        mail.handOver(2, glyphs(), false);
        check(mail.pauseIf3dBacklogFull(), "paused at backlog 2");
        mail.cancelWait();
        mail.resumeWait();
        check(mail.pending(), "preserved pending frame survives pause so onResume triggers requestRender");
        check(mail.take().wakeForBacklog, "GL take after preserved resume wakes logic");
        check(!mail.pauseIf3dBacklogFull(), "logic unpaused after resume drain");

        // (b) Recreated context resets backlog so logic resumes immediately.
        n.made = true;
        mail.handOver(3, glyphs(), false);
        n.made = true;
        mail.handOver(4, glyphs(), false);
        check(mail.pauseIf3dBacklogFull(), "paused at backlog 2 before ctx loss");
        mail.contextTold(mail.contextMade());
        check(mail.pending3dFrames() == 0 && !mail.pauseIf3dBacklogFull(), "contextMade resets backlog");

        // (c) glSync full drain clears backlog and wakes paused logic.
        n.made = true;
        mail.handOver(5, glyphs(), false);
        n.made = true;
        mail.handOver(6, glyphs(), false);
        check(mail.pauseIf3dBacklogFull(), "paused before glSync drain");
        check(mail.clear3dBacklog(), "clear3dBacklog wakes paused logic");
        check(mail.pending3dFrames() == 0 && !mail.pauseIf3dBacklogFull(), "clear3dBacklog resets state");
    }

    /** A wait that goes on is said at 1 s, 4 s and 16 s, and that changes neither the limit nor the end. */
    static void glSyncWaitsSaid() {
        check(GlSyncCoordinator.noticeMs(0) == 1_000L && GlSyncCoordinator.noticeMs(1) == 4_000L
                && GlSyncCoordinator.noticeMs(2) == 16_000L && GlSyncCoordinator.noticeMs(99) > 0L, "when it is said");
        final long[] now = {0L};
        final List<String> said = new ArrayList<>();

        // Never begun: said once at 1 s, given up at 2 s as before (the clock moves on by 1.5 s each time it is read, so
        // nothing here sleeps).
        GlSyncCoordinator.Slot never = new GlSyncCoordinator.Slot(null);
        boolean ended = never.await(2_000L, () -> now[0] += 1_500_000_000L, () -> said.add("queued"));
        check(!ended && said.size() == 1 && !never.tryBegin(), "said once and given up: " + said);
        check(now[0] == 4_500_000_000L, "given up at the first look past 2 s: " + now[0]);

        // Begun: said again and again, never given up, and its end still seen; the lock is free as it is said.
        said.clear();
        now[0] = 0L;
        final GlSyncCoordinator.Slot slow = new GlSyncCoordinator.Slot(null);
        check(slow.tryBegin(), "begun");
        ended = slow.await(2_000L, () -> now[0] += 20_000_000_000L, () -> {
            check(!Thread.holdsLock(slow), "said outside the lock");
            said.add("running");
            if (said.size() == 3) slow.tryFinish();
        });
        check(ended && said.size() == 3, "said thrice, then its end: " + said);

        // Aborted as it is said: given up at once.
        now[0] = 0L;
        final GlSyncCoordinator.Slot gone = new GlSyncCoordinator.Slot(null);
        check(gone.tryBegin() && !gone.await(2_000L, () -> now[0] += 1_500_000_000L, gone::abort), "aborted as it is said");

        // Interrupted: given up, the interrupt kept.
        GlSyncCoordinator.Slot cut = new GlSyncCoordinator.Slot(null);
        Thread.currentThread().interrupt();
        check(!cut.await(2_000L, System::nanoTime, () -> fail("not said")) && Thread.interrupted() && !cut.tryBegin(),
                "interrupted: given up, never begun after");

        // Through submit, on real time: a quick one says nothing, a slow one is said by the thread that waits.
        final java.util.concurrent.atomic.AtomicReference<Thread> by = new java.util.concurrent.atomic.AtomicReference<>();
        GlSyncCoordinator coord = new GlSyncCoordinator(() -> by.set(Thread.currentThread()));
        for (long takes : new long[] {0L, 1_300L}) {
            check(by.get() == null, "a quick wait says nothing");
            int rc = coord.submit(() -> true, 2_000L, r -> { new Thread(r).start(); return true; }, () -> {
                try { Thread.sleep(takes); } catch (InterruptedException e) { return false; }
                return true;
            }, null, null, null, null);
            check(rc == GlSyncCoordinator.COMPLETED, "completed");
        }
        check(by.get() == Thread.currentThread(), "said by the waiting thread");
    }

    /**
     * What is asked while the GL thread is in a long frame waits for its end: only a GL thread that no longer goes on
     * is given up. The clock is the test's, read by the waiting thread: at each look past the next time the wait is
     * said, so nothing here sleeps; the GL thread is played as it is said.
     */
    static void glSyncOutlastsLongFrame() {
        final long[] looks = {0L, 2L, 5L, 17L, 31L};
        final int never = 4, paused = 5;
        for (int way = 1; way <= paused; way++) {
            final int end = way;
            final int[] look = {0}, said = {0}, ran = {0}, skipped = {0};
            final Runnable[] queued = {null};
            final GlSyncCoordinator[] coord = {null};
            coord[0] = new GlSyncCoordinator(() -> {
                said[0]++;
                if (end == paused && said[0] == 2) coord[0].abortAll();
                else if (said[0] == end) queued[0].run();
            });
            int rc = coord[0].submit(() -> true, GlSyncCoordinator.BEGIN_MS, () -> looks[look[0]++] * 1_000_000_000L,
                    r -> { queued[0] = r; return true; }, () -> { ran[0]++; return true; },
                    () -> skipped[0]++, null, null, null);
            String at = end == paused ? "paused at 5 s" : end == never ? "never" : "at " + looks[end] + " s";
            boolean done = end < never;
            check(rc == (done ? GlSyncCoordinator.COMPLETED : end == never ? GlSyncCoordinator.TIMED_OUT
                    : GlSyncCoordinator.ABORTED), "the GL thread takes it up " + at + ": " + rc);
            check(look[0] == (end == paused ? 3 : end + 1), at + ", no look after that: " + look[0]);
            queued[0].run();
            check(ran[0] == (done ? 1 : 0) && skipped[0] == (done ? 0 : 1), at + ": done or let go, once: " + ran[0]
                    + " " + skipped[0]);
        }
    }

    /**
     * A call said not to be queued is never done nor let go of after: its caller frees what it is made of. One that the
     * GL thread took up, or the view's end let go of, before its queuing failed is waited for as any.
     */
    static void glSyncNotQueued() {
        final int[] ran = {0}, skipped = {0}, committed = {0}, undone = {0};
        final Runnable[] queued = {null};
        final GlSyncCoordinator coord = new GlSyncCoordinator();
        final List<GlSyncCoordinator.Enqueuer> ways = Arrays.asList(
                r -> { queued[0] = r; return false; },
                r -> { queued[0] = r; throw new IllegalStateException("no GL thread"); },
                r -> { queued[0] = r; throw new OutOfMemoryError("test"); },
                r -> { coord.abortAll(); queued[0] = r; return false; },
                r -> { coord.runUnstarted(() -> {}); throw new IllegalStateException("begun before"); },
                r -> { coord.discardUnstarted(); return false; });
        for (int i = 0; i < ways.size(); i++) {
            ran[0] = skipped[0] = committed[0] = undone[0] = 0;
            int rc = coord.submit(() -> true, GlSyncCoordinator.BEGIN_MS, ways.get(i), () -> { ran[0]++; return true; },
                    () -> skipped[0]++, () -> undone[0]++, () -> committed[0]++, null);
            int want = i < 4 ? GlSyncCoordinator.NOT_ENQUEUED : i == 4 ? GlSyncCoordinator.COMPLETED
                    : GlSyncCoordinator.ABORTED;
            coord.runUnstarted(() -> {});
            coord.discardUnstarted();
            if (queued[0] != null) queued[0].run();
            queued[0] = null;
            check(rc == want && ran[0] == (i == 4 ? 1 : 0) && committed[0] == ran[0] && undone[0] == 0
                    && skipped[0] == (i == 5 ? 1 : 0),
                    "way " + i + ": " + rc + ", done " + ran[0] + ", let go " + skipped[0]);
        }
    }

    /**
     * The GL thread waiting for the app's frame does what the app's thread asks of it before it makes that frame,
     * instead of both waiting till the time is up: in its order, once, its own queue then finding it done.
     */
    static void freshFrameWaitDoesWhatIsAsked() {
        final List<String> log = java.util.Collections.synchronizedList(new ArrayList<>());
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        final GlSyncCoordinator coord = new GlSyncCoordinator();
        // (GLSurfaceView's queue, taken between two frames alone)
        final List<Runnable> queue = java.util.Collections.synchronizedList(new ArrayList<>());
        final Thread gl = Thread.currentThread();
        // The first drain may also take a second request that arrives while it runs. Issue the second only
        // after that drain returns, so this test requires a second wake during the same wait for a frame.
        final java.util.concurrent.CountDownLatch firstDrained = new java.util.concurrent.CountDownLatch(1);
        Thread app = new Thread(() -> {
            for (String what : Arrays.asList("shader", "read back")) {
                m.task(() -> log.add("before the " + what));
                int rc = coord.submit(() -> true, GlSyncCoordinator.BEGIN_MS, r -> {
                    queue.add(r);
                    m.glAsked();
                    return true;
                }, () -> log.add(Thread.currentThread() == gl ? what : what + " on another thread"),
                        null, null, null, null);
                if (rc != GlSyncCoordinator.COMPLETED) log.add("lost the " + what);
                try {
                    firstDrained.await();
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
            frame(m, n, 1, "a");
        });
        app.setDaemon(true);
        app.start();
        final int[] done = {0};
        m.awaitFresh(10_000, () -> {
            done[0]++;
            coord.runUnstarted(() -> m.runTasks(m.pendingSeqNow()));
            firstDrained.countDown();
        });
        check(m.pending() && done[0] == 2, "the app's frame came, looked at as it is asked alone: " + done[0]);
        for (Runnable r : queue.toArray(new Runnable[0])) r.run();
        check(log.equals(Arrays.asList("before the shader", "shader", "before the read back", "read back")),
                "each done once, in order: " + log);

        // Asked before the GL thread came to wait: done as well. Not where the frame is there already.
        done[0] = 0;
        m.take();
        m.glAsked();
        m.awaitFresh(10_000, () -> { done[0]++; frame(m, n, 2, "b"); });
        m.glAsked();
        m.awaitFresh(10_000, () -> done[0]++);
        check(done[0] == 1 && m.pending(), "asked before: " + done[0]);

        // The view paused as it is done: no more waiting.
        m.take();
        final boolean[] cancelled = {false};
        m.awaitFresh(10_000, () -> { cancelled[0] = true; m.cancelWait(); });
        check(cancelled[0] && !m.pending(), "paused meanwhile");
    }

    /**
     * Non-window glSync (kinds != 1) must not consume pendingSeq, set redrawOwed, or hide dropped frames;
     * queued glyphs are still drained once in order. Window readback (kind == 1) still uses takeForSync().
     */
    static void nonWindowSyncPreservesPendingFrame() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());

        // Frame 1 handed over with glyph A, then a texture task and a stream task after it, then glyphsOnly B.
        m.task(() -> log.add("before"));
        n.present();
        check(m.handOver(10, glyphs("A"), false), "frame 1 handed over");
        m.task(() -> log.add("stream"));
        m.texture(() -> log.add("icon"));
        check(m.glyphsOnly(glyphs("B")), "glyphsOnly B queued");

        // Non-window sync runs: pending frame stays intact, redrawOwed stays false, glyphs A+B drained once,
        // icon texture runs, stream task does not run ahead of frame 1.
        FrameMail.Taken<String> nw = m.takeForNonWindowSync();
        check(!nw.took && m.pending() && !m.redrawOwed(), "non-window sync preserves pendingSeq and redrawOwed");
        check(nw.glyphs.equals(List.of("A", "B")), "non-window sync drains glyphs A+B in order: " + nw.glyphs);
        log.clear();
        m.runForRead(nw);
        check(log.equals(List.of("icon")), "non-window sync runs textures only: " + log);
        check(m.takeForNonWindowSync().glyphs.isEmpty(), "glyphs drained exactly once");

        // Frame 2 handed over while frame 1 is still pending -> dropped MUST be reported as 1!
        n.present();
        check(m.handOver(20, glyphs("C"), false), "frame 2 replaces still-pending frame 1");
        check(m.takeDropped() == 1, "dropped frame accurately counted (not stolen by non-window sync)");

        // Normal onDrawFrame takes frame 2 with glyph C and runs queued tasks in order.
        log.clear();
        FrameMail.Taken<String> draw2 = m.take();
        check(draw2.took && draw2.shows == 20 && draw2.glyphs.equals(List.of("C")),
                "onDrawFrame takes frame 2 with glyph C");
        m.runTasks(draw2.seq);
        check(log.equals(List.of("before", "stream")), "tasks run in order before frame 2: " + log);

        // Window readback (kind == 1) still uses takeForSync() and consumes pendingSeq + owes redraw.
        n.present();
        check(m.handOver(30, glyphs("D"), false), "frame 3 handed over");
        FrameMail.Taken<String> win = m.takeForSync();
        check(win.took && !m.pending() && m.redrawOwed() && win.glyphs.equals(List.of("D")),
                "window readback takeForSync() still consumes pendingSeq and owes redraw");
    }

    static void atlasRecovery() {
        List<String> log = new ArrayList<>();
        Native n = new Native(log);
        FrameMail<String> m = new FrameMail<>(n);
        m.contextTold(m.contextMade());
        Runnable retry = () -> log.add("wake");
        // The very first paint may already need a larger atlas. No resize or subsequent input to help it.
        check(!m.beginFrame(), "no replacement before the first paint");
        frame(m, n, 0, "cold growth");
        check(m.uploaded(m.take(), true, true, retry), "first paint rejects the old stride");
        check(log.equals(List.of("wake")), "cold loss wakes the app once");
        check(m.beginFrame(), "the smaller atlas needs a new layout");
        check(!m.uploaded(m.takeForNonWindowSync(), false, false, retry) && m.needsAtlasFrame(),
                "a shader compiled during repair may render its layers without consuming the window retry");
        frame(m, n, 1, "second page");
        check(m.uploaded(m.take(), true, true, retry), "the smaller atlas also ran out of pages");
        check(log.equals(List.of("wake", "wake")), "a lower page cap needs one more frame");
        log.clear();
        check(m.beginFrame(), "the lower page cap needs another layout");
        frame(m, n, 10, "first");
        check(!m.uploaded(m.take(), false, false, retry), "draw the first complete frame");

        m.beginFrame();
        m.retire(() -> log.add("retire first"));
        frame(m, n, 20, "grow");
        FrameMail.Taken<String> failed = m.take();
        check(!m.beginFrame(), "a frame already started before GL finishes still uses the old atlas");
        check(m.uploaded(failed, true, false, retry), "replay the kept frame after growth fails");
        m.keepPictures(failed);
        m.runAll(failed.retire);
        check(log.equals(List.of("wake")), "wake once and keep the old pictures: " + log);
        frame(m, n, 30);
        FrameMail.Taken<String> stale = m.take();
        check(m.uploaded(stale, false, false, retry), "a frame already being made still has the old stride");
        m.keepPictures(stale);
        check(m.uploaded(m.take(), false, false, retry), "an empty redraw cannot repair an atlas");

        for (int i = 0; i < 5; i++) {
            check(m.beginFrame() == (i == 0), "only the first retry invalidates glyphs");
            frame(m, n, 40 + i, "grow again");
            FrameMail.Taken<String> again = m.take();
            check(!m.uploaded(again, true, false, retry) && !m.needsAtlasFrame(),
                    "show the usable content when the colour atlas never fits");
            m.runAll(again.retire);
        }
        check(log.equals(List.of("wake", "retire first")), "one retry, one retirement: " + log);
        m.beginFrame();
        frame(m, n, 50, "fits");
        FrameMail.Taken<String> healed = m.take();
        check(!m.uploaded(healed, false, false, retry), "draw the repaired frame");
        m.runAll(healed.retire);
        check(log.equals(List.of("wake", "retire first")), "retired once on replacement: " + log);

        m.beginFrame();
        frame(m, n, 60, "add page");
        check(m.uploaded(m.takeForNonWindowSync(), true, false, retry), "loss during a layer read");
        FrameMail.Taken<String> pending = m.take();
        check(pending.took && pending.glyphs.isEmpty() && m.uploaded(pending, false, false, retry),
                "the pending window frame whose glyphs the read consumed is rejected too");
        check(m.beginFrame(), "a new loss after a clean frame invalidates glyphs again");
        frame(m, n, 70, "fits again");
        check(!m.uploaded(m.takeForSync(), false, false, retry), "a successful window read restores the kept frame");
        check(m.uploaded(m.take(), true, false, retry), "a glyph-only upload failure on redraw needs a repair");
        check(log.equals(List.of("wake", "retire first", "wake", "wake")), "one wake per loss: " + log);

        // The GL thread can still be draining old batches when it discovers a lower limit of the other atlas.
        m.beginFrame();
        frame(m, n, 80, "mono");
        FrameMail.Taken<String> old = m.take();
        m.beginFrame();
        check(m.uploaded(old, true, true, retry), "mono side lowered");
        frame(m, n, 90, "colour");
        old = m.take();
        m.beginFrame();
        check(m.uploaded(old, true, true, retry), "a stale frame can lower the colour limit");
        frame(m, n, 100, "still too early");
        check(m.uploaded(m.take(), true, false, retry) && log.size() == 6,
                "older coordinates discarded without a third wake");
        m.beginFrame();
        frame(m, n, 110, "both fit");
        check(!m.uploaded(m.take(), false, false, retry), "latest repair is accepted");

        // The inline path flushes for layers and pixel reads as well as for the final presentation.
        m.contextTold(m.contextMade());
        log.clear();
        m.beginFrame();
        check(m.uploadedInline(true, true, false, retry), "layer upload lost");
        check(m.uploadedInline(false, false, true, retry) && m.needsAtlasFrame(),
                "empty flush cannot complete a shot after a failed layer");
        m.beginFrame();
        check(m.uploadedInline(true, true, true, retry) && log.size() == 2, "lower page cap during repair");
        m.beginFrame();
        check(!m.uploadedInline(true, false, false, retry) && !m.uploadedInline(false, false, true, retry),
                "present the usable content on persistent loss");
        m.beginFrame();
        check(!m.uploadedInline(true, false, true, retry) && log.size() == 2, "empty flush did not arm retry");
        m.beginFrame();
        check(!m.uploadedInline(false, false, true, retry) && !m.needsAtlasFrame(), "inline recovery");
        check(m.uploadedInline(true, false, true, retry) && log.size() == 3, "inline retry armed again");
        m.contextTold(m.contextMade());
        check(!m.needsAtlasFrame(), "a new GL context starts with its own retry");
    }

    private static void fail(String what) {
        check(false, what);
    }

    public static void main(String[] args) {
        readBackTextures();
        glSyncTimeoutKeepsGlyphOrder();
        nonWindowSyncPreservesPendingFrame();
        atlasRecovery();
        quietFrames();
        newestDrawn();
        droppedCounted();
        tasksAmongFrames();
        retiredOnceShown();
        contextAnew();
        pacedOwnership();
        motionOwnership();
        replacedOwnership();
        glyphsAlone();
        cancelAwaitFresh();
        swapPhaseDropsAttributedToSameFrame();
        glSyncCoordinatorAbortDoesNotWaitForGl();
        threeDBacklogThrottlesSlowGl();
        threeDBacklogRaceNoLostWakeup();
        threeDBacklogPauseResumeAndClear();
        glSyncWaitsSaid();
        glSyncOutlastsLongFrame();
        glSyncNotQueued();
        freshFrameWaitDoesWhatIsAsked();
        if (failed > 0) {
            System.err.println("FrameMailTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("FrameMailTest: ok");
    }
}
