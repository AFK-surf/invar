package dev.invar;

import android.content.Intent;
import android.os.Bundle;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;

// What started the app is told to it once, however often the system makes the activity anew.
public class StartedWithTest {
    private static Intent link() {
        return new Intent("https://example.org/join").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
    }

    public static void main(String[] args) {
        Intent first = link();
        assert StartedWith.now(null, first) == first;
        // Its process was ended: the activity comes with what it saved, and with the intent as it was.
        assert StartedWith.now(new Bundle(), link()) == null;
        // It was closed, and is opened from the recent ones: nothing saved, the same intent.
        assert StartedWith.now(null, link().addFlags(Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY)) == null;
        assert StartedWith.now(null, null) == null;
        assert !WebAuth.took(null);
        // What was shared is with the app in the end, whenever the process is ended, and is received once in each.
        for (boolean over : new boolean[] {false, true}) {
            shared(over);
            sharedInto(over);
            sharedAndLater(over);
            fromBefore(over);
        }
        for (int i = 0; i < 20000; i++) inAnyOrder(new Random(i));
        System.out.println("StartedWithTest: OK");
    }

    /** The clock that goes on from one process to the next. */
    private static long clock;

    /** An activity something is shared into as it is started, over another app or not. What it does is what MainActivity does. */
    private static final class Shown {
        final boolean over;
        /** What it was started with, as the system keeps it, and what it has in the process it is in: also one that came later there. */
        final Intent first;
        Intent intent;
        SharesWaiting here;
        long made;
        /** What it saved as it left the screen last. */
        Bundle saved;

        Shown(boolean over, SharesWaiting here) {
            this.over = over;
            first = new Intent("content://photos/first").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            assert isMade(here) && made == clock;
        }

        /** The system makes it, in the process it is in or in another one: whether it receives there what it was started with. */
        boolean isMade(SharesWaiting process) {
            if (process != here) intent = first;
            here = process;
            made = StartedWith.made(saved, ++clock);
            Intent shared = StartedWith.shared(over, saved, intent, here.isMadeAgain(made));
            if (shared == null) return false;
            assert shared == first;
            here.comes(made);
            return true;
        }

        /** Something else is shared into it while it is there: the moment that came. */
        long isGiven() {
            intent = new Intent("content://photos/later").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            here.comes(++clock);
            return clock;
        }

        Bundle leavesTheScreen() {
            saved = new Bundle();
            StartedWith.keeps(saved, made, here);
            return saved;
        }

        /** Made anew with that, would it receive it? In another process, or in the one it is in, where what was begun goes on. */
        void again(Bundle saved, boolean anew) {
            long known = StartedWith.made(saved, ++clock);
            assert known == made;
            assert StartedWith.shared(over, saved, first, new SharesWaiting().isMadeAgain(known)) == (anew || over ? first : null);
            assert StartedWith.shared(over, saved, intent, here.isMadeAgain(known)) == null;
        }
    }

    /** The app takes what is there: that one, and nothing after it. */
    private static void takes(long share, SharesWaiting here) {
        assert here.isTaken() == share;
        assert here.isTaken() == 0;
    }

    private static void shared(boolean over) {
        SharesWaiting here = new SharesWaiting();
        Shown one = new Shown(over, here);
        // Its files are still being copied.
        one.again(one.leavesTheScreen(), true);
        // They are there, and the app did not come to it yet.
        assert here.isCopied(one.made, true);
        Bundle there = one.leavesTheScreen();
        one.again(there, true);
        // The app has it. The activity may have been off the screen by then: it comes with what it saved before that.
        takes(one.made, here);
        one.again(there, true);
        one.again(one.leavesTheScreen(), false);

        // A newer one takes its place before the app comes to it.
        Shown two = new Shown(over, here);
        assert here.isCopied(two.made, true);
        there = two.leavesTheScreen();
        Shown three = new Shown(over, here);
        two.again(two.leavesTheScreen(), true);
        assert here.isCopied(three.made, true);
        two.again(there, true);
        two.again(two.leavesTheScreen(), false);
        three.again(three.leavesTheScreen(), true);
        takes(three.made, here);

        // The older one is copied last, and the app did not come to the newer one yet: that stays.
        Shown four = new Shown(over, here), five = new Shown(over, here);
        assert here.isCopied(five.made, true);
        four.again(four.leavesTheScreen(), true);
        assert !here.isCopied(four.made, true);
        four.again(four.leavesTheScreen(), false);
        five.again(five.leavesTheScreen(), true);
        takes(five.made, here);
        // The app had the newer one by then: it has both.
        Shown six = new Shown(over, here), seven = new Shown(over, here);
        assert here.isCopied(seven.made, true);
        takes(seven.made, here);
        six.again(six.leavesTheScreen(), true);
        assert here.isCopied(six.made, true);
        takes(six.made, here);
        // There was nothing in it.
        Shown eight = new Shown(over, here);
        assert !here.isCopied(eight.made, false);
        eight.again(eight.leavesTheScreen(), false);
        assert here.isTaken() == 0;
    }

    // Something else is shared into the activity while it is there. The one it was started with, or that one, is still being copied when
    // it is made anew in the same process: each is copied and taken once. In another process it has what it was started with again.
    private static void sharedInto(boolean over) {
        for (boolean firstTaken : new boolean[] {false, true}) {
            SharesWaiting here = new SharesWaiting();
            Shown one = new Shown(over, here);
            long first = one.made, later = one.isGiven();
            assert here.isCopied(firstTaken ? first : later, true);
            takes(firstTaken ? first : later, here);
            one.leavesTheScreen();
            assert !one.isMade(here);
            // (before it is in front the system makes it with the same once more)
            assert !one.isMade(here);
            one.again(one.leavesTheScreen(), !firstTaken);
            assert here.isCopied(firstTaken ? later : first, true);
            takes(firstTaken ? later : first, here);
            assert !one.isMade(here);

            here = new SharesWaiting();
            assert one.isMade(here) == (over || !firstTaken) && one.made == first;
            assert !one.isMade(here);
        }
    }

    // Its process was ended before the app had it, and the person shared something else, into another activity, before they came back to
    // it. That is received first in the new process, and is the newer one all the same.
    private static void sharedAndLater(boolean over) {
        for (int order = 0; order < 4; order++) {
            Shown older = new Shown(over, new SharesWaiting());
            older.leavesTheScreen();
            SharesWaiting here = new SharesWaiting();
            Shown newer = new Shown(over, here);
            if (order == 0) assert here.isCopied(newer.made, true);
            assert older.isMade(here) && older.made < newer.made;
            if (order == 1) assert here.isCopied(older.made, true);
            if (order != 0) assert here.isCopied(newer.made, true);
            // (the app takes the newer one before the older one is there: it has both)
            if (order == 3) takes(newer.made, here);
            if (order != 1) assert here.isCopied(older.made, true) == (order == 3);
            takes(order == 3 ? older.made : newer.made, here);
        }
    }

    // It kept nothing of this: it was started with a link, it saved that before the app was updated to this, or it was closed and is
    // opened from the recent ones.
    private static void fromBefore(boolean over) {
        SharesWaiting here = new SharesWaiting();
        Bundle saved = new Bundle();
        StartedWith.keeps(saved, StartedWith.made(null, ++clock), here);
        Intent first = link();
        for (Bundle of : new Bundle[] {saved, new Bundle()}) {
            assert StartedWith.shared(over, of, first, here.isMadeAgain(StartedWith.made(of, ++clock))) == (over ? first : null);
        }
        Intent old = link().addFlags(Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY);
        assert StartedWith.shared(over, null, old, false) == (over ? old : null);
    }

    /** Something that was shared into an activity: what that was started with, or something later. */
    private static final class One {
        final Shown into;
        final long came;
        final boolean first;
        /** Its files are being copied in this process. */
        boolean copied = true;
        /** The app has it, or got a newer one in its place; and whether that was so as the activity left the screen last. */
        boolean done, savedDone;

        One(Shown into, long came) {
            this.into = into;
            this.came = came;
            first = came == into.made;
        }
    }

    /** An app that things are shared into, in the order of `all`. */
    private static final class App {
        final List<One> all = new ArrayList<>();
        SharesWaiting here = new SharesWaiting();
        One there;

        void isStarted(boolean over) {
            Shown shown = new Shown(over, here);
            all.add(new One(shown, shown.made));
        }

        void isGiven(Shown shown) {
            if (shown.here == here) all.add(new One(shown, shown.isGiven()));
        }

        void isCopied(One one) {
            if (!one.copied) return;
            one.copied = false;
            // The one that was shared last stays for the app to take, whichever is copied first, and in whichever process.
            boolean newest = there == null || all.indexOf(there) < all.indexOf(one);
            assert here.isCopied(one.came, true) == newest;
            One old = newest ? there : one;
            if (old != null) old.done = true;
            if (newest) there = one;
        }

        void takes() {
            assert here.isTaken() == (there == null ? 0 : there.came);
            if (there != null) there.done = true;
            there = null;
        }

        void leavesTheScreen(Shown shown) {
            if (shown.here != here) return;
            shown.leavesTheScreen();
            for (One one : all) if (one.into == shown) one.savedDone = one.done;
        }

        /** The system takes note that it is in front again, and lets go of what it saved. */
        void isInFront(Shown shown) {
            if (shown.here == here) shown.saved = null;
        }

        void isMadeAnew(Shown shown) {
            if (shown.saved == null) return;
            One one = firstOf(shown);
            boolean elsewhere = shown.here != here;
            boolean isMade = shown.isMade(here);
            assert shown.made == one.came;
            // What was begun in this process goes on. In another one, what the app did not have is received once more, and what it had is
            // not, but over another app.
            assert isMade == (elsewhere && (shown.over || !one.savedDone));
            if (!isMade) return;
            one.copied = true;
            one.done = false;
        }

        One firstOf(Shown shown) {
            for (One one : all) if (one.into == shown && one.first) return one;
            throw new AssertionError();
        }

        /** Its process is ended. The system lets go of the activities that were on the screen, and knows nothing of what came later. */
        void processEnds() {
            all.removeIf(one -> one.into.saved == null || !one.first);
            here = new SharesWaiting();
            there = null;
            for (One one : all) one.copied = false;
        }
    }

    private static void inAnyOrder(Random by) {
        App app = new App();
        for (int step = 0; step < 40; step++) {
            if (app.all.isEmpty() || app.all.size() < 5 && by.nextInt(6) == 0) app.isStarted(by.nextBoolean());
            One one = app.all.get(by.nextInt(app.all.size()));
            switch (by.nextInt(8)) {
                case 0: if (app.all.size() < 8) app.isGiven(one.into); break;
                case 1: case 2: app.isCopied(one); break;
                case 3: app.takes(); break;
                case 4: app.leavesTheScreen(one.into); break;
                case 5: app.isInFront(one.into); break;
                case 6: app.isMadeAnew(one.into); break;
                default: app.processEnds();
            }
        }
        // Once each activity is back, and the app came to all there is, it had every one of them, or a newer one in its place.
        for (One one : app.all) {
            app.isMadeAnew(one.into);
            app.isCopied(one);
            app.takes();
        }
        for (One one : app.all) assert one.done;
    }
}
