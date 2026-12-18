package dev.invar;

/** Keep only the latest installer prompt while the activity is away. */
final class InstallConfirmGate {
    static final class Pending {
        final int sessionId;
        final boolean self;
        final String name;
        final Object confirmIntent;

        Pending(int sessionId, boolean self, String name, Object confirmIntent) {
            this.sessionId = sessionId;
            this.self = self;
            this.name = name;
            this.confirmIntent = confirmIntent;
        }
    }

    private Pending pending;

    synchronized Pending offer(int sessionId, boolean self, String name, Object confirmIntent, boolean canLaunchNow) {
        if (confirmIntent == null) return null;
        pending = new Pending(sessionId, self, name, confirmIntent);
        return takePending(canLaunchNow);
    }

    synchronized Pending takePending(boolean canLaunchNow) {
        if (!canLaunchNow) return null;
        Pending next = pending;
        pending = null;
        return next;
    }

    synchronized void onSessionFinished(int sessionId) {
        if (pending != null && (sessionId == UpdatesQueue.NO_SESSION || pending.sessionId == sessionId)) clear();
    }

    synchronized void clear() {
        pending = null;
    }

    static int stripNewTaskFlag(int flags, int newTaskFlag) {
        return flags & ~newTaskFlag;
    }
}
