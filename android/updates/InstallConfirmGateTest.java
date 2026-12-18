package dev.invar;

public final class InstallConfirmGateTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        InstallConfirmGate gate = new InstallConfirmGate();
        Object first = new Object(), second = new Object();
        InstallConfirmGate.Pending p = gate.offer(1, true, "one", first, true);
        check(p != null && p.sessionId == 1 && p.self && "one".equals(p.name) && p.confirmIntent == first,
                "foreground launch preserves the session and intent");
        check(gate.takePending(true) == null, "immediate launch leaves nothing to replay");

        check(gate.offer(1, true, "one", first, false) == null, "defer in background");
        check(gate.takePending(false) == null, "wait until resumed");
        check(gate.offer(2, false, "two", null, true) == null, "ignore a missing intent");
        p = gate.takePending(true);
        check(p != null && p.confirmIntent == first, "resume keeps the valid intent");
        check(gate.takePending(true) == null, "resume only once");

        gate.offer(1, true, "one", first, false);
        gate.offer(2, false, "two", second, false);
        gate.onSessionFinished(1);
        p = gate.takePending(true);
        check(p != null && p.sessionId == 2 && !p.self && "two".equals(p.name) && p.confirmIntent == second,
                "the replacement survives the old session finishing");

        gate.offer(1, true, "one", first, false);
        p = gate.offer(2, false, "two", second, true);
        check(p != null && p.confirmIntent == second && gate.takePending(true) == null,
                "immediate launch supersedes a deferred prompt");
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
