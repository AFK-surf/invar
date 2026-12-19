package dev.invar;

public final class InstallConfirmGateTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        InstallConfirmGate gate = new InstallConfirmGate();
        Object first = new Object(), second = new Object();
        InstallConfirmGate.Offer res = gate.offer(1, true, "one", first, true);
        InstallConfirmGate.Pending p = res.launch;
        check(res.superseded == null && p != null && p.sessionId == 1 && p.self && "one".equals(p.name) && p.confirmIntent == first,
                "foreground launch preserves the session and intent");
        check(gate.takePending(true) == null, "immediate launch leaves nothing to replay");

        res = gate.offer(1, true, "one", first, false);
        check(res.launch == null && res.superseded == null, "defer in background");
        check(gate.takePending(false) == null, "wait until resumed");
        res = gate.offer(2, false, "two", null, true);
        check(res.launch == null && res.superseded == null, "ignore a missing intent");
        p = gate.takePending(true);
        check(p != null && p.sessionId == 1 && p.confirmIntent == first, "resume keeps the valid intent");
        check(gate.takePending(true) == null, "resume only once");

        res = gate.offer(1, true, "one", first, false);
        check(res.launch == null && res.superseded == null, "defer self session 1");
        res = gate.offer(2, false, "two", second, false);
        check(res.launch == null && res.superseded != null && res.superseded.sessionId == 1 && res.superseded.self,
                "deferred replacement reports superseded self session");
        gate.onSessionFinished(1);
        p = gate.takePending(true);
        check(p != null && p.sessionId == 2 && !p.self && "two".equals(p.name) && p.confirmIntent == second,
                "the replacement survives the old session finishing");

        gate.offer(1, true, "one", first, false);
        res = gate.offer(2, false, "two", second, true);
        check(res.launch != null && res.launch.sessionId == 2 && res.launch.confirmIntent == second
                        && res.superseded != null && res.superseded.sessionId == 1 && res.superseded.self
                        && gate.takePending(true) == null,
                "immediate launch supersedes a deferred self prompt");

        gate.offer(1, true, "one", first, false);
        res = gate.offer(1, true, "one", second, false);
        check(res.launch == null && res.superseded == null, "repeat offer for same sessionId is not superseded");
        p = gate.takePending(true);
        check(p != null && p.sessionId == 1 && p.confirmIntent == second, "repeat offer updates confirm intent");

        gate.offer(UpdatesQueue.NO_SESSION, true, "no-session", first, false);
        res = gate.offer(2, false, "two", second, false);
        check(res.launch == null && res.superseded != null && res.superseded.sessionId == UpdatesQueue.NO_SESSION && res.superseded.self,
                "NO_SESSION replaced by another session reports superseded");
        gate.clear();

        gate.offer(1, true, "one", first, false);
        gate.onSessionFinished(1);
        check(gate.takePending(true) == null, "finished session");
        gate.offer(2, false, "two", second, false);
        gate.onSessionFinished(UpdatesQueue.NO_SESSION);
        check(gate.takePending(true) == null, "unspecified session");
        gate.offer(2, false, "two", second, false);
        gate.clear();
        check(gate.takePending(true) == null, "explicit clear");

        int newTask = 0x10000000, other = 0x04000001;
        check(InstallConfirmGate.stripNewTaskFlag(newTask | other, newTask) == other, "keep unrelated flags");
        check(InstallConfirmGate.stripNewTaskFlag(other, newTask) == other, "no new task flag");
        System.out.println("InstallConfirmGateTest passed");
    }
}
