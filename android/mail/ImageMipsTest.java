package dev.invar;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/** Plain-JVM unit tests for {@link ImageMips}. */
public final class ImageMipsTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    /** A GL that records parameters and answers getError from a script (then GL_NO_ERROR). */
    static final class FakeGl implements ImageMips.Gl {
        final List<String> calls = new ArrayList<>();
        final ArrayDeque<Integer> errorsAfterGenerate = new ArrayDeque<>();
        final ArrayDeque<Integer> errorsAfterFallback = new ArrayDeque<>();
        int baseLevel = -1, maxLevel = 1000, minFilter = -1;
        boolean generated, fellBack;
        ArrayDeque<Integer> pending = new ArrayDeque<>();

        @Override public void texParameteri(int target, int pname, int param) {
            check(target == ImageMips.GL_TEXTURE_2D, "target");
            calls.add(Integer.toHexString(pname) + "=" + Integer.toHexString(param));
            if (pname == ImageMips.GL_TEXTURE_BASE_LEVEL) baseLevel = param;
            if (pname == ImageMips.GL_TEXTURE_MAX_LEVEL) {
                maxLevel = param;
                if (param == 0) {
                    fellBack = true;
                    pending.addAll(errorsAfterFallback);
                }
            }
            if (pname == ImageMips.GL_TEXTURE_MIN_FILTER) minFilter = param;
        }

        @Override public void generateMipmap(int target) {
            generated = true;
            pending.addAll(errorsAfterGenerate);
        }

        @Override public int getError() {
            Integer e = pending.poll();
            return e == null ? ImageMips.GL_NO_ERROR : e;
        }
    }

    public static void main(String[] args) {
        final int INVALID_OPERATION = 0x0502, INVALID_ENUM = 0x0500;

        // Chain made: every level, sampled through it
        FakeGl ok = new FakeGl();
        check(ImageMips.configure(ok, 1024, 768) == 11, "1024x768 -> 11 levels");
        check(ok.generated && ok.baseLevel == 0 && ok.maxLevel == 10, "levels 0..10");
        check(ok.minFilter == ImageMips.GL_LINEAR_MIPMAP_LINEAR, "trilinear");

        // One texel: no chain, level 0 with GL_LINEAR
        FakeGl one = new FakeGl();
        check(ImageMips.configure(one, 1, 1) == 1, "1x1 -> 1");
        check(!one.generated && one.maxLevel == 0 && one.minFilter == ImageMips.GL_LINEAR, "1x1 level 0");

        // A refusal that is not out of memory: back to level 0, drawn
        for (int err : new int[]{INVALID_OPERATION, INVALID_ENUM}) {
            FakeGl refused = new FakeGl();
            refused.errorsAfterGenerate.add(err);
            check(ImageMips.configure(refused, 512, 512) == 1, "refusal -> 1");
            check(refused.fellBack && refused.maxLevel == 0 && refused.minFilter == ImageMips.GL_LINEAR,
                    "refusal falls back to level 0 + GL_LINEAR");
            check(refused.getError() == ImageMips.GL_NO_ERROR, "refusal errors drained");
        }

        // Several errors queued, none out of memory: still a fallback
        FakeGl many = new FakeGl();
        many.errorsAfterGenerate.add(INVALID_OPERATION);
        many.errorsAfterGenerate.add(INVALID_ENUM);
        check(ImageMips.configure(many, 64, 64) == 1, "several refusals -> 1");

        // Out of memory: failed, not set back (GL state undefined)
        FakeGl oom = new FakeGl();
        oom.errorsAfterGenerate.add(ImageMips.GL_OUT_OF_MEMORY);
        check(ImageMips.configure(oom, 4096, 4096) == 0, "OOM -> 0");
        check(!oom.fellBack, "OOM not set back");
        check(oom.getError() == ImageMips.GL_NO_ERROR, "OOM errors drained");

        // Out of memory behind another error: failed too
        FakeGl oomLater = new FakeGl();
        oomLater.errorsAfterGenerate.add(INVALID_OPERATION);
        oomLater.errorsAfterGenerate.add(ImageMips.GL_OUT_OF_MEMORY);
        check(ImageMips.configure(oomLater, 256, 256) == 0, "OOM behind another error -> 0");

        // Setting it back fails: failed
        FakeGl badBack = new FakeGl();
        badBack.errorsAfterGenerate.add(INVALID_OPERATION);
        badBack.errorsAfterFallback.add(INVALID_OPERATION);
        check(ImageMips.configure(badBack, 256, 256) == 0, "fallback error -> 0");
        check(badBack.getError() == ImageMips.GL_NO_ERROR, "fallback errors drained");

        // No chain wanted, and setting level 0 fails: failed
        FakeGl badOne = new FakeGl();
        badOne.errorsAfterFallback.add(ImageMips.GL_OUT_OF_MEMORY);
        check(ImageMips.configure(badOne, 1, 1) == 0, "1x1 parameter error -> 0");

        // A context answering errors forever: drained at most 8, no hang
        ImageMips.Gl lost = new ImageMips.Gl() {
            @Override public void texParameteri(int t, int p, int v) {}
            @Override public void generateMipmap(int t) {}
            @Override public int getError() { return INVALID_OPERATION; }
        };
        check(ImageMips.configure(lost, 32, 32) == 0, "endless errors -> 0");

        // What the app is told, by Native.imageDone's answer: once for an image kept or failed, never for one gone
        check(ImageMips.tells(ImageMips.DONE_KEPT) && ImageMips.ready(ImageMips.DONE_KEPT, 7), "kept -> told ready");
        check(ImageMips.tells(ImageMips.DONE_KEPT) && !ImageMips.ready(ImageMips.DONE_KEPT, 0),
                "kept without texture (not decoded) -> told failed");
        check(ImageMips.tells(ImageMips.DONE_FAILED) && !ImageMips.ready(ImageMips.DONE_FAILED, 7),
                "no slot (out of memory) -> told failed");
        check(!ImageMips.tells(ImageMips.DONE_GONE), "gone -> not told");

        System.out.println("ImageMipsTest: OK");
    }
}
