package dev.invar;

/**
 * An uploaded image texture's mipmap chain and what its upload tells the app, kept free of Android SDK dependencies
 * so the decisions are tested on any JVM (android/mail/ImageMipsTest.java). Images.java runs it on the GL thread
 * through {@link Gl} over GLES30.
 */
final class ImageMips {
    // GLES 3.0 enum values (GLES30's)
    static final int GL_NO_ERROR = 0;
    static final int GL_OUT_OF_MEMORY = 0x0505;
    static final int GL_TEXTURE_2D = 0x0DE1;
    static final int GL_TEXTURE_MIN_FILTER = 0x2801;
    static final int GL_LINEAR = 0x2601;
    static final int GL_LINEAR_MIPMAP_LINEAR = 0x2703;
    static final int GL_TEXTURE_BASE_LEVEL = 0x813C;
    static final int GL_TEXTURE_MAX_LEVEL = 0x813D;

    /** Native.imageDone's answer: the texture kept, to be told to the app as ready. */
    static final int DONE_KEPT = 1;
    /** Native.imageDone's answer: the image freed meanwhile (or no image): nothing to tell. */
    static final int DONE_GONE = 0;
    /** Native.imageDone's answer: no room to keep it (its texture let go): told to the app as failed. */
    static final int DONE_FAILED = -1;

    /** The GL calls the chain is made with (GLES30's on the device, a fake in the tests). */
    interface Gl {
        void texParameteri(int target, int pname, int param);

        void generateMipmap(int target);

        int getError();
    }

    private ImageMips() {}

    /**
     * The bound texture's level 0 just uploaded (w x h, no GL error pending): its mipmap chain made
     * (RawPremul.mipCount levels) and sampled through it. Returns the levels it has: 1 where the driver refused the
     * chain (any error but GL_OUT_OF_MEMORY) and the texture was set back to level 0 alone with GL_LINEAR; 0 where it
     * cannot be trusted (GL_OUT_OF_MEMORY, after which GL's state is undefined, or setting it back failed too): the
     * caller deletes it and tells the upload failed.
     */
    static int configure(Gl gl, int w, int h) {
        int targetMips = RawPremul.mipCount(w, h);
        gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        if (targetMips > 1) {
            gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, targetMips - 1);
            gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            gl.generateMipmap(GL_TEXTURE_2D);
            int err = gl.getError();
            if (err == GL_NO_ERROR) return targetMips;
            boolean oom = err == GL_OUT_OF_MEMORY;
            oom |= drain(gl);
            if (oom) return 0;
        }
        gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        if (gl.getError() != GL_NO_ERROR) {
            drain(gl);
            return 0;
        }
        return 1;
    }

    /** The errors left cleared (at most 8: a lost context answers forever); whether one was GL_OUT_OF_MEMORY. */
    static boolean drain(Gl gl) {
        boolean oom = false;
        for (int i = 0; i < 8; i++) {
            int err = gl.getError();
            if (err == GL_NO_ERROR) break;
            oom |= err == GL_OUT_OF_MEMORY;
        }
        return oom;
    }

    /** Whether the app is told of the upload Native.imageDone answered `done` to: once, unless the image is gone. */
    static boolean tells(int done) {
        return done != DONE_GONE;
    }

    /** Whether what it is told is a ready image: texture `tex` kept. */
    static boolean ready(int done, int tex) {
        return done == DONE_KEPT && tex != 0;
    }
}
