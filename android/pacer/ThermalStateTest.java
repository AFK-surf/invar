package dev.invar;

import java.util.ArrayList;
import java.util.List;

/**
 * ThermalState on its own: thermal status, headroom (hysteresis, NaN, its 10 s throttle), a high-refresh display held
 * low for heat (and the displays and settings that must not read as that), battery saver, and the sink told only as
 * the answer changes, from any thread. No clock, no Android.
 */
public final class ThermalStateTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (ok) return;
        failed++;
        StackTraceElement at = new Throwable().getStackTrace()[1];
        System.err.println("ThermalStateTest.java:" + at.getLineNumber() + ": failed: " + what);
    }

    private static final long MS = 1_000_000L, S = 1_000_000_000L;
    /** Frames 60 Hz apart (ns). */
    private static final long F60 = 16_666_667L;

    static final class Said implements ThermalState.Sink {
        final List<Boolean> said = new ArrayList<>();

        final List<Integer> masks = new ArrayList<>();

        @Override public synchronized void said(int cause, boolean hotChanged) {
            masks.add(cause);
            if (hotChanged) said.add(cause != 0);
        }
    }

    /** Frames at {@code hz} from {@code from} for {@code ns}, every 60 Hz frame: the time after the last. */
    private static long frames(ThermalState t, float hz, float top, boolean asking, long from, long ns) {
        long now = from;
        for (; now - from <= ns; now += F60) t.frame(0, hz, top, asking, now);
        return now;
    }

    private static void diagnostics() {
        java.util.List<String> events = new java.util.ArrayList<>();
        ThermalState s = new ThermalState((cause, changed) -> {}, (flags, peak) -> events.add(flags + "/" + peak));
        check(s.diagFlags() == 0 && s.peakRateSetting() == -1f, "peak unknown at start");
        s.userRateSetting(true, false, 120f);
        s.userRateSetting(true, true, 60f);
        s.userRateSetting(true, true, 120f);
        s.userRateSetting(true, true, 90f);
        s.frame(1, 90f, 120f, true, 1);
        s.frame(1, 90f, 120f, true, 2);
        s.status(2);
        s.powerSave(true);
        s.shown();
        check(events.toString().equals("[12/-1.0, 28/60.0, 24/120.0, 24/90.0, 25/90.0, 27/90.0, 26/90.0]"),
                "only changed flags or peak reported: " + events);
        s.userRateSetting(false, true, Float.NaN);
        check(s.diagFlags() == 22 && s.peakRateSetting() == -1f, "observer absent, invalid peak");
        s.userRateSetting(true, true, -2f);
        check(s.peakRateSetting() == -1f, "negative peak");
        s.userRateSetting(true, true, 0f);
        check(s.peakRateSetting() == 0f, "default peak is known");
    }

    public static void main(String[] args) throws Exception {
        diagnostics();
        status();
        headroom();
        sixtyHzDevice();
        lockedLowByUser();
        steppedDownAndBack();
        idleExpiry();
        stepDownRenewal();
        backgroundWakes();
        causes();
        steppedDownWindow();
        powerSave();
        shownAgain();
        userLockedLow();
        userRateSetting();
        displays();
        threads();
        if (failed > 0) {
            System.err.println("ThermalStateTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("ThermalStateTest: all passed");
    }

    /** Moderate or worse is hot; light is not; said once per change. */
    static void status() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        t.status(0);
        t.status(1);
        check(!t.isHot() && s.said.isEmpty(), "none/light: not hot, nothing said");
        t.status(ThermalState.STATUS_MODERATE);
        check(t.isHot() && s.said.equals(List.of(true)), "moderate: hot, said once");
        t.status(3);
        t.status(4);
        check(s.said.size() == 1, "severe/critical: no second say");
        t.status(1);
        check(!t.isHot() && s.said.equals(List.of(true, false)), "back to light: cool, said");
    }

    /** Headroom: in at 0.85, out under 0.70, NaN/Inf/<=0 ignored, asked at most every 10 s. */
    static void headroom() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = 5 * S;
        check(t.headroomDue(now), "due before any ask");
        t.headroom(0.80f, now);
        check(!t.isHot(), "0.80 from cool: not hot");
        check(!t.headroomDue(now + 9_999 * MS), "not due within 10 s");
        check(t.headroomDue(now + 10 * S), "due at 10 s");
        now += 10 * S;
        t.headroom(0.85f, now);
        check(t.isHot() && s.said.equals(List.of(true)), "0.85: hot");
        now += 10 * S;
        t.headroom(0.75f, now);
        check(t.isHot(), "0.75 in the band: stays hot");
        now += 10 * S;
        t.headroom(Float.NaN, now);
        check(t.isHot(), "NaN: unchanged");
        check(!t.headroomDue(now + S), "a NaN answer still counts toward the throttle");
        t.headroom(Float.POSITIVE_INFINITY, now += 10 * S);
        t.headroom(Float.NEGATIVE_INFINITY, now += 10 * S);
        t.headroom(-0.1f, now += 10 * S);
        t.headroom(-1f, now += 10 * S);
        check(t.isHot() && s.said.size() == 1, "+Inf / -Inf / negative: unchanged, nothing said");
        t.headroom(0.70f, now += 10 * S);
        check(t.isHot(), "0.70: not below the exit, stays hot");
        t.headroom(0.69f, now += 10 * S);
        check(!t.isHot() && s.said.equals(List.of(true, false)), "0.69: cool");
        // a device that never says (NaN always) is never hot
        Said s2 = new Said();
        ThermalState t2 = new ThermalState(s2);
        for (int i = 0; i < 10; i++) t2.headroom(Float.NaN, i * 10 * S);
        check(!t2.isHot() && s2.said.isEmpty(), "NaN-only device: never hot");
        // 0 is a reading (no throttling at all): it cools
        Said s3 = new Said();
        ThermalState t3 = new ThermalState(s3);
        t3.headroom(0.90f, 0);
        check(t3.isHot(), "0.90: hot");
        t3.headroom(0f, 10 * S);
        check(!t3.isHot() && s3.said.equals(List.of(true, false)), "0.90 then 0: cool");
    }

    /** A 60 Hz display (highest 60): never armed, never hot, however long it shows 60 asked for its highest. */
    static void sixtyHzDevice() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        frames(t, 60f, 60f, true, 0, 30 * S);
        check(!t.armed() && !t.isHot() && s.said.isEmpty(), "60 Hz device: not hot");
        // a 90 Hz device showing 60 because the user locked it: never seen at 85, not armed
        ThermalState t2 = new ThermalState(s);
        frames(t2, 60f, 90f, true, 0, 30 * S);
        check(!t2.armed() && !t2.isHot(), "90 Hz device held at 60 from the start: not hot");
    }

    /** A 120 Hz display the user locked at 60: never seen high, never hot. */
    static void lockedLowByUser() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = frames(t, 60f, 120f, false, 0, 2 * S);
        now = frames(t, 60f, 120f, true, now, 60 * S);
        check(!t.armed() && !t.isHot() && s.said.isEmpty(), "120 Hz locked at 60: not hot");
    }

    /** Seen at 120, then held at 60 while asking 120: hot at 4 s, not before; seen at 120 again: cool. */
    static void steppedDownAndBack() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = frames(t, 120f, 120f, true, 0, S);
        check(t.armed() && !t.isHot(), "seen at 120: armed, not hot");
        long low = now;
        now = frames(t, 60f, 120f, true, low, 3_900 * MS);
        check(!t.isHot(), "3.9 s at 60: not yet");
        while (now - low < ThermalState.LOW_FOR_NS) {
            t.frame(0, 60f, 120f, true, now);
            now += F60;
        }
        t.frame(0, 60f, 120f, true, now);
        check(t.isHot() && t.stepDown() && s.said.equals(List.of(true)), "4 s at 60 asking 120: hot");
        // idle (not asking the highest): the display legitimately low, a short pause preserves the step-down
        now = frames(t, 60f, 120f, false, now + F60, 10 * S);
        check(t.isHot() && s.said.size() == 1, "idle at 60: stays hot, nothing said");
        t.frame(0, 120f, 120f, true, now += F60);
        check(!t.isHot() && s.said.equals(List.of(true, false)), "seen at 120 again: cool");
        // 90 Hz seen counts as high too
        ThermalState t2 = new ThermalState(new Said());
        long n2 = frames(t2, 90f, 90f, true, 0, S);
        frames(t2, 60f, 90f, true, n2, 5 * S);
        check(t2.isHot(), "90 Hz device seen at 90 then 60 for 5 s: hot");
        // a 90 Hz mode said as 89.91, held at 59.94
        ThermalState t3 = new ThermalState(new Said());
        long n3 = frames(t3, 89.91f, 89.91f, true, 0, S);
        check(t3.armed(), "89.91 Hz: armed");
        frames(t3, 59.94f, 89.91f, true, n3, 5 * S);
        check(t3.isHot(), "89.91 Hz seen then 59.94 for 5 s: hot");
        // an 87 Hz top is no high-refresh display
        ThermalState t4 = new ThermalState(new Said());
        long n4 = frames(t4, 87f, 87f, true, 0, S);
        frames(t4, 59.94f, 87f, true, n4, 5 * S);
        check(!t4.armed() && !t4.isHot(), "87 Hz top: not armed");
    }

    static void causes() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        t.status(ThermalState.STATUS_MODERATE);
        t.frame(0, 120f, 120f, true, 0);
        long last = frames(t, 60f, 120f, true, S, 5 * S) - F60;
        check(t.cause() == 5, "status and step-down");
        t.status(0);
        check(t.cause() == 4 && t.isHot(), "step-down alone");
        t.headroom(0.9f, last);
        t.headroom(0.9f, last + ThermalState.STEP_DOWN_IDLE_NS);
        check(t.cause() == 2 && s.said.equals(List.of(true)), "headroom survives expiry without a redraw");
        t.headroom(0f, last + 70 * S);
        check(s.masks.equals(List.of(1, 5, 4, 6, 2, 0)), "all mask changes delivered");
        check(s.said.equals(List.of(true, false)), "only hot transitions redraw");
    }

    static void stepDownRenewal() {
        for (long burst : new long[] {0, 2 * S, 5 * S}) {
            Said s = new Said();
            ThermalState t = new ThermalState(s);
            t.frame(0, 120f, 120f, true, 0);
            long confirmed = frames(t, 60f, 120f, true, S, 5 * S) - F60;
            check(t.stepDown(), "initial step-down");
            long interval = burst == 0 ? 20 * S : 25 * S;
            long last = frames(t, 60f, 120f, true, confirmed + interval, burst) - F60;
            if (burst < ThermalState.LOW_FOR_NS) {
                frames(t, 60f, 120f, true, confirmed + 2 * interval, burst);
            } else {
                t.headroom(Float.NaN, confirmed + ThermalState.STEP_DOWN_IDLE_NS);
                check(t.stepDown(), "sustained demand renews beyond the original deadline");
                confirmed = last;
            }
            long end = confirmed + ThermalState.STEP_DOWN_IDLE_NS;
            t.headroom(Float.NaN, end - 1);
            check(t.stepDown(), "still hot just before expiry, burst " + burst);
            t.frame(0, 60f, 120f, true, end);
            check(!t.stepDown() && s.said.equals(List.of(true, false)), "expiry at deadline, burst " + burst);
        }
    }

    static void backgroundWakes() {
        boolean idle = ThermalState.askingTop(false, 120f, 120f);
        boolean active = ThermalState.askingTop(true, 120f, 119.5f);
        check(!idle && active, "top vote needs active demand, allowing half a Hz");
        check(!ThermalState.askingTop(true, 120f, 119.4f), "below top vote");
        check(!ThermalState.askingTop(true, 0f, 0f), "unknown top rate");
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        t.frame(0, 120f, 120f, idle, 0);
        check(t.armed(), "idle high frame arms detection");
        long now = 409 * MS;
        for (; now <= 65 * S; now += 409 * MS) t.frame(0, 60f, 120f, idle, now);
        check(!t.stepDown() && s.said.isEmpty(), "background wakes never trigger a step-down");
        now = frames(t, 60f, 120f, active, now, 70 * S);
        check(t.stepDown() && s.said.equals(List.of(true)), "continuous demand stays hot across expiry");
        t.frame(0, 120f, 120f, idle, now);
        check(t.armed() && !t.stepDown(), "idle high frame clears a step-down");
    }

    static void idleExpiry() {
        for (int mode = 0; mode < 5; mode++) {
            Said s = new Said();
            ThermalState t = new ThermalState(s);
            t.frame(0, 120f, 120f, true, 0);
            long last = frames(t, 60f, 120f, true, S, 5 * S) - F60;
            long end = last + 60 * S;
            check(t.stepDown(), "step-down before idle");
            if (mode == 0) {
                t.frame(0, 60f, 120f, false, last + 10 * S);
                t.frame(0, 60f, 120f, false, end - 1);
                check(t.isHot(), "paced frames preserve heat until expiry");
                t.frame(0, 60f, 120f, false, end);
            } else if (mode <= 2) {
                t.headroom(mode == 1 ? 0.5f : Float.NaN, end);
            } else {
                t.frame(0, 60f, 120f, true, end);
            }
            check(!t.isHot() && s.said.equals(List.of(true, false)), "idle expiry and notification, mode " + mode);
            if (mode == 3) {
                t.frame(0, 120f, 120f, true, end + F60);
                check(!t.isHot(), "display recovered on next frame");
            } else if (mode == 4) {
                frames(t, 60f, 120f, true, end + F60, 4 * S - F60 - 1);
                check(!t.isHot(), "fresh low stretch needs four seconds");
                t.frame(0, 60f, 120f, true, end + 4 * S);
                check(t.stepDown(), "fresh low stretch confirmed");
            }
        }
    }

    /** The low stretch must be unbroken: a frame at 85+, a gap of nothing drawn, an idle or middling frame restart it. */
    static void steppedDownWindow() {
        ThermalState t = new ThermalState(new Said());
        long now = frames(t, 120f, 120f, true, 0, S);
        now = frames(t, 60f, 120f, true, now, 3 * S);
        t.frame(0, 120f, 120f, true, now += F60);
        now = frames(t, 60f, 120f, true, now + F60, 3 * S);
        check(!t.isHot(), "3 s + a high frame + 3 s: not hot");
        // a gap with nothing drawn
        now += 600 * MS;
        now = frames(t, 60f, 120f, true, now, 3 * S);
        check(!t.isHot(), "3 s, 600 ms gap, 3 s: not hot");
        // idle frames (paced or none said) break it
        t.frame(0, 60f, 120f, false, now += F60);
        now = frames(t, 60f, 120f, true, now + F60, 3 * S);
        check(!t.isHot(), "idle frame in between: not hot");
        // a middling rate (72 Hz: a mode between) breaks it
        t.frame(0, 72f, 120f, true, now += F60);
        now = frames(t, 60f, 120f, true, now + F60, 3 * S);
        check(!t.isHot(), "72 Hz frame in between: not hot");
        // gaps under 500 ms (a frame every 400 ms) keep the stretch
        for (long end = now + 5 * S; now <= end; now += 400 * MS) t.frame(0, 60f, 120f, true, now);
        check(t.isHot(), "frames 400 ms apart over 5 s: hot");
        // no rate read (0 Hz) changes nothing
        t.frame(0, 0f, 120f, true, now += F60);
        check(t.isHot(), "no rate read: unchanged");
    }

    /** Battery saver holding the display low is no step-down; turned on during one, it ends it. */
    static void powerSave() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = frames(t, 120f, 120f, true, 0, S);
        t.powerSave(true);
        now = frames(t, 60f, 120f, true, now, 10 * S);
        check(!t.isHot() && s.said.isEmpty(), "battery saver at 60 asking 120: not hot");
        t.powerSave(false);
        now = frames(t, 60f, 120f, true, now, 5 * S);
        check(t.isHot(), "saver off, 5 s at 60: hot");
        t.powerSave(true);
        check(!t.isHot() && s.said.equals(List.of(true, false)), "saver on during a step-down: cool");
        // the thermal status still counts with saver on
        t.status(ThermalState.STATUS_MODERATE);
        check(t.isHot(), "saver on, moderate: hot");
    }

    /** Back on screen: armed again only once seen high (the user may have locked it low while away). */
    static void shownAgain() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = frames(t, 120f, 120f, true, 0, S);
        now = frames(t, 60f, 120f, true, now, 5 * S);
        check(t.isHot(), "stepped down");
        t.shown();
        check(!t.isHot() && !t.armed() && s.said.equals(List.of(true, false)), "shown: cleared and disarmed");
        now = frames(t, 60f, 120f, true, now + S, 10 * S);
        check(!t.isHot(), "shown, locked at 60 now: not hot");
        now = frames(t, 120f, 120f, true, now, S);
        frames(t, 60f, 120f, true, now, 5 * S);
        check(t.isHot(), "shown, seen high, then 5 s at 60: hot");
        // the status's heat survives shown()
        ThermalState t2 = new ThermalState(new Said());
        t2.status(ThermalState.STATUS_MODERATE);
        t2.shown();
        check(t2.isHot(), "shown keeps the status's heat");
    }

    /** The peak refresh rate set at 60 while on screen: no step-down while so (it ends one); lifted, detected again. */
    static void userLockedLow() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = frames(t, 120f, 120f, true, 0, S);
        now = frames(t, 60f, 120f, true, now, 5 * S);
        check(t.isHot(), "stepped down");
        t.userLockedLow(true);
        check(!t.isHot() && s.said.equals(List.of(true, false)), "locked low during a step-down: cool");
        now = frames(t, 60f, 120f, true, now, 10 * S);
        check(!t.isHot(), "locked low, 10 s at 60 asking 120: not hot");
        // locked low part-way through a stretch: the stretch is dropped
        t.userLockedLow(false);
        now = frames(t, 60f, 120f, true, now, 3 * S);
        t.userLockedLow(true);
        t.userLockedLow(false);
        now = frames(t, 60f, 120f, true, now, 2 * S);
        check(!t.isHot(), "3 s, locked and lifted, 2 s: not hot");
        now = frames(t, 60f, 120f, true, now, 3 * S);
        check(t.isHot(), "lifted, then an unbroken 4 s+: hot again");
        t.status(ThermalState.STATUS_MODERATE);
        t.userLockedLow(true);
        check(t.isHot(), "locked low keeps the status's heat");
    }

    /** The host's reading of the peak refresh rate setting, mapped. */
    static void userRateSetting() {
        // unset (0) and 120: step-down detected
        for (float peak : new float[] {0f, 120f, Float.NaN}) {
            ThermalState t = new ThermalState(new Said());
            t.userRateSetting(true, true, peak);
            long now = frames(t, 120f, 120f, true, 0, S);
            frames(t, 60f, 120f, true, now, 5 * S);
            check(t.isHot(), "peak " + peak + ": step-down detected");
        }
        // 60: suppressed
        ThermalState t = new ThermalState(new Said());
        t.userRateSetting(true, true, 60f);
        long now = frames(t, 120f, 120f, true, 0, S);
        now = frames(t, 60f, 120f, true, now, 10 * S);
        check(!t.isHot(), "peak 60: no step-down");
        // observer not registered: suppressed, status and headroom still count
        Said s = new Said();
        ThermalState u = new ThermalState(s);
        u.userRateSetting(false, false, 0f);
        long n = frames(u, 120f, 120f, true, 0, S);
        n = frames(u, 60f, 120f, true, n, 10 * S);
        check(!u.isHot() && s.said.isEmpty(), "not observed: no step-down");
        u.status(ThermalState.STATUS_MODERATE);
        check(u.isHot(), "not observed: status still hot");
        u.status(0);
        u.headroom(0.9f, n);
        check(u.isHot(), "not observed: headroom still hot");
        u.headroom(0f, n + 10 * S);
        check(!u.isHot(), "headroom 0: cool");
        // read failed: suppressed, and it ends a step-down under way
        ThermalState v = new ThermalState(new Said());
        long m = frames(v, 120f, 120f, true, 0, S);
        m = frames(v, 60f, 120f, true, m, 5 * S);
        check(v.isHot(), "stepped down");
        v.userRateSetting(true, false, 0f);
        check(!v.isHot(), "read failed: step-down ended");
        m = frames(v, 60f, 120f, true, m, 10 * S);
        check(!v.isHot(), "read failed: no step-down");
        // followed and read again (unset): detected again
        v.userRateSetting(true, true, 0f);
        frames(v, 60f, 120f, true, m, 5 * S);
        check(v.isHot(), "observed and read again: detected");
    }

    /** Frames on another display start over: not armed by the first's rate, its step-down not carried. */
    static void displays() {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        long now = 0;
        for (long end = S; now <= end; now += F60) t.frame(0, 120f, 120f, true, now);
        check(t.armed(), "display 0 seen at 120: armed");
        for (long end = now + 5 * S; now <= end; now += F60) t.frame(2, 60f, 120f, true, now);
        check(!t.armed() && !t.isHot(), "display 2 at 60: not armed from display 0, not hot");
        for (long end = now + S; now <= end; now += F60) t.frame(0, 120f, 120f, true, now);
        for (long end = now + 5 * S; now <= end; now += F60) t.frame(0, 60f, 120f, true, now);
        check(t.isHot(), "display 0 stepped down");
        t.frame(2, 60f, 60f, false, now += F60);
        check(!t.isHot() && !t.armed() && s.said.equals(List.of(true, false)), "moved to display 2: cleared");
    }

    /** Main and drawing threads at once: what the sink is told alternates and ends at the answer. */
    static void threads() throws Exception {
        Said s = new Said();
        ThermalState t = new ThermalState(s);
        Thread main = new Thread(() -> {
            for (int i = 0; i < 20000; i++) t.status(i % 3 == 0 ? ThermalState.STATUS_MODERATE : 0);
        });
        Thread drawing = new Thread(() -> {
            long now = 0;
            for (int i = 0; i < 20000; i++) {
                t.frame(0, (i / 300) % 2 == 0 ? 120f : 60f, 120f, true, now);
                now += 20 * MS;
            }
        });
        main.start();
        drawing.start();
        main.join();
        drawing.join();
        int previous = 0;
        for (int mask : s.masks) {
            check(mask != previous, "no duplicate mask");
            previous = mask;
        }
        check(previous == t.cause(), "last mask matches");
        boolean last = false, alternates = true;
        for (boolean h : s.said) {
            if (h == last) alternates = false;
            last = h;
        }
        check(alternates, "said alternates (only flips told)");
        check(last == t.isHot(), "last said is the answer");
    }
}
