package dev.invar;

import android.opengl.GLES30;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * Images' small MBRAWPRE pictures (icons), said ready as they are loaded: every one a frame asks for has its texture
 * before that frame is drawn, however many, freed since or not, in a context made anew too, once in each; none waits on the budgeted queue of pictures
 * decoded. Run by scripts/check-android-host.sh on a plain JVM: FrameMail and ImageUploadQueue the real ones, the GL and
 * the rest of the host stubs (android/images/stubs).
 */
public final class ImagesNowTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static byte[] icon(int w, int h) {
        byte[] b = new byte[16 + w * h * 4];
        System.arraycopy("MBRAWPRE".getBytes(java.nio.charset.StandardCharsets.US_ASCII), 0, b, 0, 8);
        b[8] = (byte) w;
        b[12] = (byte) h;
        return b;
    }

    private static void handOver() {
        check(MBView.mail.handOver(0, new ArrayList<>(), false), "a frame handed over");
    }

    /** The frame waiting drawn as MBView.drawOnGl does: the images with a texture as it was. */
    private static Set<Integer> draw() {
        FrameMail.Taken<Object> t = MBView.mail.take();
        check(t.took, "a frame to draw");
        MBView.mail.runTasks(t.seq);
        Set<Integer> with = new HashSet<>(Native.textures);
        MBView.mail.runAll(t.retire);
        return with;
    }

    /** The GL context lost and one made anew (MBView.contextMade), the app's thread told. */
    private static void contextAnew() {
        Native.contexts++;
        Native.textures.clear();
        long gen = MBView.mail.contextMade();
        Images.reload();
        MBView.mail.contextTold(gen);
    }

    public static void main(String[] args) {
        final int icons = 30;
        for (int id = 1; id <= icons; id++) Images.loadNow(id, icon(24, 24), 24);
        check(MBView.uploads.isEmpty(), "no icon waits on the budgeted queue");
        check(GLES30.uploads == 0, "nothing uploaded on the app's thread");
        handOver();
        int with = draw().size();
        check(with == icons, "the first frame draws " + with + " of " + icons + " icons");
        check(Native.told.isEmpty(), "told nothing: read ready as it was loaded");

        // freed after the frame that draws it was handed over, before the GL thread took it: that frame draws it, and
        // the next one made lets it go
        Images.loadNow(100, icon(24, 24), 24);
        handOver();
        Images.free(100);
        check(draw().contains(100), "a frame handed over draws an icon freed since");
        check(Native.textures.contains(100), "kept while that frame is on the screen");
        handOver();
        draw();
        check(!Native.textures.contains(100), "let go once a frame made after it was freed is shown");

        // the GL context made anew: every icon again before its first frame, each uploaded once
        int before = GLES30.uploads;
        contextAnew();
        check(MBView.uploads.isEmpty(), "no icon waits on the budgeted queue in a new context");
        handOver();
        with = draw().size();
        check(with == icons, "a new context's first frame draws " + with + " of " + icons + " icons");
        check(GLES30.uploads - before == icons, "each uploaded once: " + (GLES30.uploads - before));

        // ... and one whose upload still waited as the context was lost: once too, not again for reload's
        Images.loadNow(101, icon(24, 24), 24);
        before = GLES30.uploads;
        contextAnew();
        handOver();
        check(draw().contains(101), "one that waited as the context was lost is drawn in the new one");
        check(GLES30.uploads - before == icons + 1, "uploaded once a context: " + (GLES30.uploads - before));

        // ... its first try there refused: told so once, and no second try leaves it a texture the app thinks failed
        Images.loadNow(102, icon(24, 24), 24);
        contextAnew();
        handOver();
        GLES30.refuseNext = 1;
        check(!draw().contains(102), "refused, not tried again in the same context");
        check(Native.told.equals(List.of(-102)), "a refused texture is told as failed, once: " + Native.told);

        // ... next context succeeds: recovery MUST be told once, and subsequent clean contexts stay silent
        contextAnew();
        handOver();
        check(draw().contains(102), "recovered icon drawn in the next context");
        check(Native.told.equals(List.of(-102, 102)), "recovered now-image notifies imageTold once: " + Native.told);
        contextAnew();
        handOver();
        check(draw().contains(102), "recovered icon stays drawn in later context");
        check(Native.told.equals(List.of(-102, 102)), "no redundant imageTold after recovery: " + Native.told);

        System.out.println("ImagesNowTest: ok");
    }
}
