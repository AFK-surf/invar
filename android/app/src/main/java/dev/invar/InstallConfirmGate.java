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

    static final class Offer {
        final Pending launch;
        final Pending superseded;

        Offer(Pending launch, Pending superseded) {
            this.launch = launch;
            this.superseded = superseded;
        }
    }

    private Pending pending;

    synchronized Offer offer(int sessionId, boolean self, String name, Object confirmIntent, boolean canLaunchNow) {
        if (confirmIntent == null) return new Offer(null, null);
        Pending prev = pending;
        Pending superseded = prev != null && (prev.sessionId == UpdatesQueue.NO_SESSION || prev.sessionId != sessionId)
                ? prev : null;
        pending = new Pending(sessionId, self, name, confirmIntent);
        return new Offer(takePending(canLaunchNow), superseded);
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
