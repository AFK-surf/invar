package dev.invar;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/** android_host.c as far as Images calls it (ImagesNowTest): what it was given. */
final class Native {
    /** The images with a texture (imageDone). */
    static final Set<Integer> textures = new HashSet<>();
    /** Each telling: id, or -id where it failed. */
    static final List<Integer> told = new ArrayList<>();

    /** The images let go (imageGone): one uploaded after is not kept. */
    private static final Set<Integer> gone = new HashSet<>();
    /** The GL contexts lost so far. */
    static int contexts;

    static void imageQueued(int id) {}

    static int imagesContext() { return contexts; }

    static void imageGone(int id) {
        textures.remove(id);
        gone.add(id);
    }

    static int imageDone(int id, int tex, int mips, int w, int h) {
        if (gone.contains(id)) return ImageMips.DONE_GONE;
        if (tex != 0) textures.add(id);
        return ImageMips.DONE_KEPT;
    }

    static void imageTold(int id, boolean ok, int w, int h, int ow, int oh) { told.add(ok ? id : -id); }
}
