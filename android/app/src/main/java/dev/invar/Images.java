package dev.invar;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.ColorSpace;
import android.graphics.ImageDecoder;
import android.graphics.Matrix;
import android.media.ExifInterface;
import android.opengl.GLES30;
import android.opengl.GLUtils;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.ByteBuffer;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Images: read and decoded on background threads straight to the size asked
 * for, EXIF orientation applied, then uploaded on the GL thread as
 * premultiplied RGBA textures the C renderer draws. Local/in-memory decodes,
 * gallery thumbnails (content://) and remote fetches run on separate pools so a
 * burst of gallery thumbnails or slow URLs never starves an image just picked.
 */
final class Images {
    private static java.util.concurrent.ThreadFactory bgFactory(String prefix) {
        java.util.concurrent.atomic.AtomicInteger n = new java.util.concurrent.atomic.AtomicInteger();
        return r -> {
            Thread t = new Thread(() -> {
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
                r.run();
            }, prefix + "-" + n.incrementAndGet());
            t.setDaemon(true);
            return t;
        };
    }

    // local files and bytes already in memory (picked previews, icons, marks)
    static final ExecutorService pool = Executors.newFixedThreadPool(3, bgFactory("invar-img"));
    // content:// URIs (gallery thumbnails and video stills: MediaProvider IPC)
    static final ExecutorService thumbs = Executors.newFixedThreadPool(2, bgFactory("invar-thumb"));
    // http(s):// fetches, kept off local decodes when the network stalls
    static final ExecutorService remote = Executors.newFixedThreadPool(2, bgFactory("invar-remote"));

    static final class Req {
        final String src;
        final byte[] data;
        final int maxPx;
        /** How to make it again if not by decoding (a PDF's page, Pdfs.java). */
        final Runnable redo;
        /** Said ready to the app as it was loaded, its texture made before the next frame is drawn (loadNow). */
        final boolean now;
        /** The GL context (Native.imagesContext) a `now` one was last uploaded in, or failed to be; GL thread. */
        int triedIn = -1;
        /** Whether a `now` upload failed and must report its recovery once a later context succeeds; GL thread. */
        boolean failed;

        Req(String src, byte[] data, int maxPx) {
            this(src, data, maxPx, null);
        }

        Req(String src, byte[] data, int maxPx, Runnable redo) {
            this(src, data, maxPx, redo, false);
        }

        private Req(String src, byte[] data, int maxPx, Runnable redo, boolean now) {
            this.now = now;
            this.src = src;
            this.data = data;
            this.maxPx = maxPx;
            this.redo = redo;
        }
    }

    // what each live image was loaded from, to decode it again if the GL
    // context (and with it every texture) is lost; written on the app's thread,
    // checked by workers so freed requests skip work
    static final ConcurrentHashMap<Integer, Req> live = new ConcurrentHashMap<>();

    static ExecutorService poolFor(Req r) {
        if (r.data != null) return pool;
        if (r.src.startsWith("content://")) return thumbs;
        if (r.src.startsWith("http://") || r.src.startsWith("https://")) return remote;
        return pool;
    }

    static void submit(int id, Req r) {
        poolFor(r).execute(() -> decode(id, r));
    }

    static void load(int id, String src, byte[] data, int maxPx) {
        Req r = new Req(src, data, maxPx);
        live.put(id, r);
        submit(id, r);
    }

    /**
     * A small MBRAWPRE image as it is (android_host.c image_ready_now: parsed there, no downscale), said ready to the
     * app already: its texture made before the frame that asked for it is drawn, not on the budgeted queue, whose few a
     * frame would leave a page's icons coming in one after another (the app's thread).
     */
    static void loadNow(int id, byte[] data, int maxPx) {
        Req r = new Req("(bytes)", data, maxPx, null, true);
        live.put(id, r);
        submitNow(id, r);
    }

    private static void submitNow(int id, Req r) {
        Native.imageQueued(id);
        int[] dims = RawPremul.parseRawPremulHeader(r.data);
        MBView.beforeNextFrame(() -> {
            // (once a context: one queued before the context was lost and reload's again are the same upload, and the
            // app is told how it went once)
            int context = Native.imagesContext();
            if (r.triedIn == context) return;
            r.triedIn = context;
            // (made though the app freed it meanwhile: a frame handed over before that draws it still, and its texture is
            // let go after one made since is shown, Native.imageGone through free's toRetire)
            uploadPixels(id, r.data, RawPremul.HEADER_BYTES, dims[0], dims[1], dims[0], dims[1], true);
        });
    }

    // an offscreen render (android_host.c mb_render_init_offscreen): its main holds the GL thread while it waits for its
    // images, so their uploads are kept here and done when it asks (pump), on that thread
    static volatile boolean held;
    static final ConcurrentLinkedQueue<Runnable> heldUploads = new ConcurrentLinkedQueue<>();

    static void hold() {
        held = true;
    }

    static void pump() {
        for (Runnable r; (r = heldUploads.poll()) != null; ) r.run();
    }

    /** {@code r} on the GL thread (budgeted image upload queue), or kept for an offscreen render's pump. */
    static void toRender(Runnable r) {
        if (held) {
            heldUploads.add(r);
            return;
        }
        MBView.enqueueImageUpload(r);
    }

    /**
     * Image `id` freed (the app's thread): its texture let go on the GL thread once a frame made after this is on the
     * screen (the frame kept till then may be drawn again, and draws it: MBView.toRetire).
     */
    static void free(int id) {
        live.remove(id);
        MBView.toRetire(() -> Native.imageGone(id));
    }

    static void reload() {
        for (Map.Entry<Integer, Req> e : live.entrySet()) {
            int id = e.getKey();
            Req r = e.getValue();
            if (r.redo != null) r.redo.run();
            else if (r.now) submitNow(id, r);
            else submit(id, r);
        }
    }

    static Bitmap decodeSource(ImageDecoder.Source src, int maxPx, int[] orig) throws IOException {
        Bitmap b = ImageDecoder.decodeBitmap(src, (d, info, s) -> {
            int w = info.getSize().getWidth(), h = info.getSize().getHeight();
            orig[0] = w;
            orig[1] = h;
            double k = Math.min(1.0, maxPx / (double) Math.max(w, h));
            if (k < 1) {
                d.setTargetSize(Math.max(1, (int) Math.round(w * k)),
                        Math.max(1, (int) Math.round(h * k)));
            }
            d.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
            d.setTargetColorSpace(ColorSpace.get(ColorSpace.Named.SRGB));
        });
        if (b.getConfig() != Bitmap.Config.ARGB_8888) {
            Bitmap c = b.copy(Bitmap.Config.ARGB_8888, false);
            b.recycle();
            b = c;
        }
        return b;
    }

    /**
     * The long side a decode is asked for held to the largest texture the GL context takes (GL_MAX_TEXTURE_SIZE, read as
     * drawing is set up: an older GPU's 4096 refuses a picture of 8192): 4096 while that is not known yet.
     */
    static int cappedMaxPx(int maxPx) {
        int most = NativeViews.textureMost;
        if (most <= 0) most = 4096;
        return maxPx > 0 ? Math.min(maxPx, most) : most;
    }

    static void decode(int id, Req r) {
        if (live.get(id) != r) return;
        long t0 = System.nanoTime();
        int maxPx = cappedMaxPx(r.maxPx);
        int[] orig = new int[2];
        Bitmap b = null;
        try {
            byte[] data = r.data;
            if (RawPremul.isRawPremul(data)) {
                final byte[] rawData = data;
                int[] dims = RawPremul.parseRawPremulHeader(rawData);
                if (dims == null) {
                    toRender(() -> {
                        if (!live.containsKey(id)) return;
                        finishUpload(id, 0, 0, 0, 0, 0, 0);
                    });
                    return;
                }
                int w = dims[0], h = dims[1];
                orig[0] = w;
                orig[1] = h;
                if (Math.max(w, h) <= maxPx) {
                    Native.imageQueued(id);
                    toRender(() -> uploadRawPremul(id, rawData, RawPremul.HEADER_BYTES, w, h, w, h));
                    return;
                }
                int[] sz = RawPremul.targetSize(w, h, maxPx);
                final byte[] scaled = RawPremul.downscale(rawData, RawPremul.HEADER_BYTES, w, h, sz[0], sz[1]);
                Native.imageQueued(id);
                toRender(() -> uploadRawPremul(id, scaled, 0, sz[0], sz[1], w, h));
                return;
            }
            if (data == null && r.src.startsWith("content://")) {
                android.app.Activity a = Host.activity;
                if (a == null) throw new IOException("no activity");
                android.content.ContentResolver cr = a.getContentResolver();
                android.net.Uri uri = android.net.Uri.parse(r.src);
                // a photo or video of the gallery (Gallery.java), or a file held by its address (Picks.java):
                // its thumbnail first (a video's still, a photo's cached preview), else the image itself
                try {
                    Bitmap t = cr.loadThumbnail(uri, new android.util.Size(maxPx, maxPx), null);
                    orig[0] = t.getWidth();
                    orig[1] = t.getHeight();
                    b = t.getConfig() == Bitmap.Config.ARGB_8888 ? t : t.copy(Bitmap.Config.ARGB_8888, false);
                    if (b != t) t.recycle();
                } catch (Exception thumbErr) {
                    b = decodeSource(ImageDecoder.createSource(cr, uri), maxPx, orig);
                }
            } else {
                if (data == null && (r.src.startsWith("http://") || r.src.startsWith("https://"))) {
                    data = fetch(r.src);
                    if (live.get(id) != r) return;
                }
                String path = r.src.startsWith("file://") ? r.src.substring(7) : r.src;
                try {
                    // minSdk is 30, so ImageDecoder is always there; BitmapFactory
                    // is the second try for what it can't read
                    b = decodeSource(data != null
                            ? ImageDecoder.createSource(ByteBuffer.wrap(data))
                            : ImageDecoder.createSource(new File(path)), maxPx, orig);
                } catch (IOException e) {
                    b = withFactory(data, path, maxPx, orig);
                    if (b == null) throw e;
                    if (b.getConfig() != Bitmap.Config.ARGB_8888) {
                        Bitmap c = b.copy(Bitmap.Config.ARGB_8888, false);
                        b.recycle();
                        b = c;
                    }
                }
            }
        } catch (Throwable e) {
            // (of its address the scheme and host, of a path how long it is: either may be the person's)
            String src = r.src == null ? "" : r.src;
            String said = Host.said(src);
            Host.log("image " + ("-".equals(said) ? "at a path of " + src.length() : said) + ": "
                    + e.getClass().getSimpleName());
            b = null;
        }
        if (Host.bench != 0 && b != null) {
            Host.log("image " + orig[0] + "x" + orig[1] + " -> " + b.getWidth() + "x" + b.getHeight()
                    + " in " + (System.nanoTime() - t0) / 1000000 + " ms: " + r.src);
        }
        Bitmap bmp = b;
        Native.imageQueued(id);
        toRender(() -> upload(id, bmp, orig[0], orig[1]));
    }

    /** Older decoders: a power-of-two subsample, then scaled and turned. */
    static Bitmap withFactory(byte[] data, String path, int maxPx, int[] orig) throws IOException {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        if (data != null) BitmapFactory.decodeByteArray(data, 0, data.length, o);
        else BitmapFactory.decodeFile(path, o);
        int w = o.outWidth, h = o.outHeight;
        if (w <= 0 || h <= 0) return null;
        o.inJustDecodeBounds = false;
        o.inSampleSize = 1;
        while (Math.max(w, h) / (o.inSampleSize * 2) >= maxPx) o.inSampleSize *= 2;
        Bitmap b = data != null ? BitmapFactory.decodeByteArray(data, 0, data.length, o)
                : BitmapFactory.decodeFile(path, o);
        if (b == null) return null;
        ExifInterface ex = data != null ? new ExifInterface(new ByteArrayInputStream(data))
                : new ExifInterface(path);
        int turn = ex.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL);
        float k = (float) Math.min(1.0, maxPx / (double) Math.max(b.getWidth(), b.getHeight()));
        Matrix m = new Matrix();
        m.setScale(k, k);
        switch (turn) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL: m.postScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_180: m.postRotate(180); break;
            case ExifInterface.ORIENTATION_FLIP_VERTICAL: m.postScale(1, -1); break;
            case ExifInterface.ORIENTATION_TRANSPOSE: m.postRotate(90); m.postScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_90: m.postRotate(90); break;
            case ExifInterface.ORIENTATION_TRANSVERSE: m.postRotate(-90); m.postScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_270: m.postRotate(-90); break;
        }
        boolean swap = turn >= ExifInterface.ORIENTATION_TRANSPOSE;
        orig[0] = swap ? h : w;
        orig[1] = swap ? w : h;
        if (m.isIdentity()) return b;
        Bitmap t = Bitmap.createBitmap(b, 0, 0, b.getWidth(), b.getHeight(), m, true);
        if (t != b) b.recycle();
        return t;
    }

    static byte[] fetch(String url) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(15_000);
        c.setReadTimeout(30_000);
        try (InputStream in = c.getInputStream()) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[64 * 1024];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            return out.toByteArray();
        } finally {
            c.disconnect();
        }
    }

    // ---- GL thread ----

    static void finishUpload(int id, int tex, int mips, int w, int h, int ow, int oh) {
        finishUpload(id, tex, mips, w, h, ow, oh, false);
    }

    /** {@code now}: said ready to the app before it was uploaded (loadNow). */
    private static void finishUpload(int id, int tex, int mips, int w, int h, int ow, int oh, boolean now) {
        // the app told on its thread (with both on this one, at once: offscreen render waits here for its images)
        int done = Native.imageDone(id, tex, tex != 0 ? mips : 0, tex != 0 ? w : 0, tex != 0 ? h : 0);
        if (!ImageMips.tells(done)) return;  // freed meanwhile
        // (not kept, ImageMips.DONE_FAILED: its texture let go, told as failed, so it never waits as decoding)
        boolean ok = ImageMips.ready(done, tex);
        if (now) {
            Req r = live.get(id);
            if (!ok) {
                if (r != null) r.failed = true;
            } else if (r == null || !r.failed) {
                // (said ready before it was uploaded: nothing to tell, and no frame to ask for, unless it failed before)
                return;
            } else {
                r.failed = false;
            }
        }
        int tw = ok ? w : 0, th = ok ? h : 0;
        if (MBView.ONE) Native.imageTold(id, ok, tw, th, ow, oh);
        else MBView.onApp(() -> Native.imageTold(id, ok, tw, th, ow, oh));
    }

    /** ImageMips' GL calls on this thread's context. */
    static final ImageMips.Gl GL = new ImageMips.Gl() {
        @Override public void texParameteri(int target, int pname, int param) {
            GLES30.glTexParameteri(target, pname, param);
        }

        @Override public void generateMipmap(int target) {
            GLES30.glGenerateMipmap(target);
        }

        @Override public int getError() {
            return GLES30.glGetError();
        }
    };

    static void uploadRawPremul(int id, byte[] data, int offset, int w, int h, int ow, int oh) {
        if (!live.containsKey(id)) return;
        NativeViews.textureMostRead();
        int most = NativeViews.textureMost;
        if (most > 0 && (w > most || h > most)) {
            final int[] sz = RawPremul.targetSize(w, h, most);
            final byte[] srcData = data;
            final int srcOffset = offset;
            final int sw = w, sh = h;
            try {
                pool.execute(() -> {
                    if (!live.containsKey(id)) return;
                    try {
                        final byte[] scaled = RawPremul.downscale(srcData, srcOffset, sw, sh, sz[0], sz[1]);
                        toRender(() -> uploadRawPremul(id, scaled, 0, sz[0], sz[1], ow, oh));
                    } catch (Throwable e) {
                        Host.log("image raw premul downscale: " + e);
                        toRender(() -> {
                            if (!live.containsKey(id)) return;
                            finishUpload(id, 0, 0, 0, 0, ow, oh);
                        });
                    }
                });
            } catch (Throwable e) {
                Host.log("image raw premul downscale submit: " + e);
                finishUpload(id, 0, 0, 0, 0, ow, oh);
            }
            return;
        }
        uploadPixels(id, data, offset, w, h, ow, oh, false);
    }

    /** Premultiplied RGBA pixels, no larger than the context takes, made image `id`'s texture. */
    private static void uploadPixels(int id, byte[] data, int offset, int w, int h, int ow, int oh, boolean now) {
        int[] t = {0};
        int mips = 1;
        try {
            for (int i = 0; i < 8 && GLES30.glGetError() != GLES30.GL_NO_ERROR; i++) {}
            GLES30.glGenTextures(1, t, 0);
            if (t[0] != 0) {
                GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, t[0]);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
                GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 4);
                GLES30.glTexImage2D(GLES30.GL_TEXTURE_2D, 0, GLES30.GL_RGBA8, w, h, 0,
                        GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE,
                        ByteBuffer.wrap(data, offset, w * h * 4));
                if (GLES30.glGetError() != GLES30.GL_NO_ERROR) {
                    GLES30.glDeleteTextures(1, t, 0);
                    t[0] = 0;
                } else if ((mips = ImageMips.configure(GL, w, h)) == 0) {
                    GLES30.glDeleteTextures(1, t, 0);  // out of memory making its levels: failed, never half drawn
                    t[0] = 0;
                    mips = 1;
                }
            }
        } catch (Throwable e) {
            Host.log("image raw premul upload: " + e);
            mips = 1;
            if (t[0] != 0) {
                try { GLES30.glDeleteTextures(1, t, 0); } catch (Throwable ignored) {}
                t[0] = 0;
            }
        } finally {
            finishUpload(id, t[0], mips, t[0] != 0 ? w : 0, t[0] != 0 ? h : 0, ow, oh, now);
        }
    }

    static void upload(int id, Bitmap b, int ow, int oh) {
        if (!live.containsKey(id)) {  // freed meanwhile
            if (b != null) b.recycle();
            return;
        }
        int[] t = {0};
        int mips = 1;
        int w = 0, h = 0;
        try {
            // (no larger than the GL context takes: a thumbnail larger than asked, or decoded before that was known)
            NativeViews.textureMostRead();
            int most = NativeViews.textureMost;
            if (b != null && most > 0 && (b.getWidth() > most || b.getHeight() > most)) {
                double k = most / (double) Math.max(b.getWidth(), b.getHeight());
                int nw = Math.max(1, Math.min(most, (int) Math.round(b.getWidth() * k)));
                int nh = Math.max(1, Math.min(most, (int) Math.round(b.getHeight() * k)));
                Bitmap s = Bitmap.createScaledBitmap(b, nw, nh, true);
                if (s != b) b.recycle();
                b = s;
            }
            if (b != null) {
                w = b.getWidth();
                h = b.getHeight();
                for (int i = 0; i < 8 && GLES30.glGetError() != GLES30.GL_NO_ERROR; i++) {}
                GLES30.glGenTextures(1, t, 0);
                if (t[0] != 0) {
                    GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, t[0]);
                    GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR);
                    GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
                    GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
                    GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
                    // Bitmaps are premultiplied, and uploaded as they are
                    GLUtils.texImage2D(GLES30.GL_TEXTURE_2D, 0, b, 0);
                    if (GLES30.glGetError() != GLES30.GL_NO_ERROR) {
                        GLES30.glDeleteTextures(1, t, 0);
                        t[0] = 0;
                    } else if (b.getConfig() == Bitmap.Config.ARGB_8888
                            && (mips = ImageMips.configure(GL, w, h)) == 0) {
                        GLES30.glDeleteTextures(1, t, 0);  // out of memory making its levels: failed, never half drawn
                        t[0] = 0;
                        mips = 1;
                    }
                    // (any other config, never expected here, keeps GL_LINEAR: drawn from level 0 alone, as before)
                }
            }
        } catch (Throwable e) {
            Host.log("image upload: " + e);
            mips = 1;
            if (t[0] != 0) {
                try { GLES30.glDeleteTextures(1, t, 0); } catch (Throwable ignored) {}
                t[0] = 0;
            }
        } finally {
            if (b != null) b.recycle();
            finishUpload(id, t[0], mips, t[0] != 0 ? w : 0, t[0] != 0 ? h : 0, ow, oh);
        }
    }
}
