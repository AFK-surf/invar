package dev.invar;

import android.annotation.SuppressLint;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.PixelFormat;
import android.graphics.PorterDuff;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaDataSource;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.net.Uri;
import android.opengl.GLES11Ext;
import android.opengl.GLES30;
import android.os.Build;
import android.provider.MediaStore;
import android.view.Choreographer;
import android.view.Surface;
import android.view.View;
import android.view.MotionEvent;
import android.webkit.CookieManager;
import android.webkit.JavascriptInterface;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;

import androidx.annotation.OptIn;
import androidx.media3.common.C;
import androidx.media3.common.MediaItem;
import androidx.media3.common.PlaybackException;
import androidx.media3.common.PlaybackParameters;
import androidx.media3.common.Player;
import androidx.media3.common.VideoSize;
import androidx.media3.common.util.UnstableApi;
import androidx.media3.datasource.BaseDataSource;
import androidx.media3.datasource.DataSpec;
import androidx.media3.exoplayer.DefaultRenderersFactory;
import androidx.media3.exoplayer.ExoPlayer;
import androidx.media3.exoplayer.SeekParameters;
import androidx.media3.exoplayer.source.ProgressiveMediaSource;
import androidx.media3.extractor.DefaultExtractorInput;
import androidx.media3.extractor.DiscardingTrackOutput;
import androidx.media3.extractor.Extractor;
import androidx.media3.extractor.ExtractorInput;
import androidx.media3.extractor.ExtractorOutput;
import androidx.media3.extractor.PositionHolder;
import androidx.media3.extractor.SeekMap;
import androidx.media3.extractor.TrackOutput;
import androidx.media3.extractor.mp4.Mp4Extractor;
import androidx.media3.extractor.text.SubtitleParser;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.util.concurrent.ConcurrentHashMap;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Native views in the canvas (src/host/host_native.mbt `view_*`, src/ui/native.mbt). Each draws into a picture of its
 * own (Picture: a SurfaceTexture of the app's GL context), which the canvas draws where the app paints the view (its
 * instance of kind 9, whose image is MB_VIEW_TEX + its id: android_host.c), in the same frame as what is around it:
 * the system never puts a view on the screen itself. What the app paints after the view draws over it, a clip it is
 * painted in cuts it, and it moves with a list as the list moves, in step to the frame; moved, it costs nothing but
 * that frame (no window drawn again, no page composited again).
 *
 * They live in `layer`, a FrameLayout over the MBView in the view tree, so a WebView takes the touches on it and is
 * laid out, attached and shown as the system's views are; on the screen the MBView's surface is over it, and the
 * views draw nothing in the window. Each sits in a frame (TouchFrame) put where it shows once it rests (moving with a
 * list, only its picture moves: place), moved by its translation, for the touches on it: a page's or a site's frame is
 * its content's rect, the part of it seen its `seen`; a video's is its clip rect.
 *
 * Kind 1, a video: Media3's ExoPlayer onto its picture's surface, reading the file through the app (ViewSource:
 * ranged reads the app answers through the core, `station.file.part` or `drive.read`), never from a file or a URL of
 * its own.
 * Kind 4, a stream's picture (StreamLayer): not drawn in the canvas but on a layer of the system's under it, where
 * the canvas is cleared for it (android_host.c's views_under).
 * Kind 2, a page of HTML in a WebView, as the app's Android app shows an HTML file:
 * scripts on, no file or content access, no DOM storage, no link followed. A page's and a site's frame draws its
 * WebView into its picture (TouchFrame.draw) as the WebView changes, not as it moves; a page taller than a picture can
 * be, a part of it at a time (Page).
 *
 * Called on the app's thread (MBView's); views are made and moved on the main thread, what is of the GL
 * context (each picture's textures) done on the GL thread (MBView.toRender, Picture.latch).
 */
@OptIn(markerClass = UnstableApi.class)
public final class NativeViews {
    private NativeViews() {}

    static FrameLayout layer;
    static final ConcurrentHashMap<Integer, NView> views = new ConcurrentHashMap<>();
    static final AtomicInteger next = new AtomicInteger();
    private static final WebFileChooser<Uri> fileChoosers = new WebFileChooser<>();

    /** Opens the Android file picker for WebView {@code <input type="file">} and guarantees callback completion. */
    static boolean showFileChooser(int ownerId, ValueCallback<Uri[]> callback, WebChromeClient.FileChooserParams params) {
        if (callback == null) return false;
        MainActivity a = Host.activity;
        if (a == null) {
            callback.onReceiveValue(null);
            return true;
        }
        Intent intent = params != null ? params.createIntent() : null;
        if (intent == null) {
            intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
        }
        if (params != null && params.getMode() == WebChromeClient.FileChooserParams.MODE_OPEN_MULTIPLE) {
            intent.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        }
        int code = fileChoosers.register(ownerId, callback::onReceiveValue);
        if (code < 0) return true;
        try {
            a.startActivityForResult(intent, code);
            return true;
        } catch (ActivityNotFoundException e) {
            Host.log("view " + ownerId + ": no file chooser for WebView: " + e);
            fileChoosers.cancelRequest(code);
            return true;
        }
    }

    /** Delivers {@link MainActivity#onActivityResult} back to a pending WebView file chooser (supports multi-select ClipData). */
    static boolean fileChooserAnswered(int request, int result, Intent data) {
        if (request < WebFileChooser.REQUEST_BASE || request >= WebFileChooser.REQUEST_BASE + WebFileChooser.REQUEST_SPAN) {
            return false;
        }
        Uri[] uris = null;
        if (result == android.app.Activity.RESULT_OK && data != null) {
            ClipData clip = data.getClipData();
            if (clip != null && clip.getItemCount() > 0) {
                java.util.ArrayList<Uri> list = new java.util.ArrayList<>(clip.getItemCount());
                for (int i = 0; i < clip.getItemCount(); i++) {
                    Uri u = clip.getItemAt(i).getUri();
                    if (u != null) list.add(u);
                }
                if (!list.isEmpty()) uris = list.toArray(new Uri[0]);
            }
            if (uris == null) {
                uris = WebChromeClient.FileChooserParams.parseResult(result, data);
            }
        }
        return fileChoosers.deliver(request, uris);
    }

    /**
     * One read asked of the app (a video's run of blocks, Video.bytesAt): its bytes as they come, the app answering it
     * in pieces until its last answer; what its readers take of it as soon as it is here. Its monitor guards it: a
     * piece is put in, and `got` moved on, under it.
     */
    static final class Read {
        final int id;
        final long offset;
        final int length;
        /** the blocks it brings: the first, how many */
        final int block, blocks;
        final byte[] data;
        /** how many of its bytes have come; when the last of them came (System.nanoTime) */
        volatile int got;
        long heard;
        /** its last answer came; it could not be read (the app said so, or nothing came for STALL_NS); let go of */
        volatile boolean done;
        boolean failed, gone;
        /** the readers whose run it is (Video.Pace.read), under the view's keptLock */
        int users;

        Read(int id, long offset, int length, int block, int blocks) {
            this.id = id;
            this.offset = offset;
            this.length = length;
            this.block = block;
            this.blocks = blocks;
            this.data = new byte[length];
            this.heard = System.nanoTime();
        }

        /**
         * Up to `len` of its bytes at `p` into `buf` once they have come: how many; 0 when it ended short of `p` (its
         * last answer came, or it was let go of, before); an error when it could not be read. Waits on the reader's
         * thread; the player's reader (`pace.player`) waiting is the view's waiting for its bytes (Video.bytesWaited).
         */
        synchronized int take(Video v, Video.Pace pace, long p, byte[] buf, int off, int len) throws IOException {
            int at = (int) (p - offset);
            boolean counted = false;
            try {
                while (got <= at && !done) {
                    if (v.closed) throw new InterruptedIOException("view " + v.id + " closed");
                    if (pace.player && !counted) {
                        counted = true;
                        v.bytesWaited.incrementAndGet();
                        v.stood();
                    }
                    wait(250);
                }
            } catch (InterruptedException e) {
                throw new InterruptedIOException();
            } finally {
                if (counted) {
                    v.bytesWaited.decrementAndGet();
                    v.stood();
                }
            }
            if (got > at) {
                int k = Math.min(len, got - at);
                System.arraycopy(data, at, buf, off, k);
                return k;
            }
            if (failed) throw new IOException("view " + v.id + ": the read at " + offset + " failed");
            return 0;
        }
    }

    static class NView {
        final int id, kind;
        /** What it is made in: the activity whose layer it is in, switched as it moves to another's (moveTo). */
        android.content.MutableContextWrapper context;
        TouchFrame clip;
        View content;
        /** What it shows, drawn by the canvas (made on the app's thread as it opens). */
        Picture picture;
        volatile boolean closed;
        // how it stands, for info (the app's thread reads these)
        volatile int state;
        volatile double duration = -1, position, playing, nw, nh, bytes, framed, buffering, buffered, ended;
        // placed: x y w h cx0 cy0 cx1 cy1, the content's roundest corner, the part of the content its frame is (its
        // top, from the content's, and its height: partOf), each of its corners (top left, then round it), in
        // pixels; shown
        final float[] at = new float[15];
        /** Where it was told to go before it was made (made once the window has had the focus): put there as it is. */
        float[] pendingTo;
        boolean pendingShown;
        String touchMode;
        float touchSlopPt;
        float[] coversPt;
        float touchDensity;
        boolean touchDensityExplicit;
        /**
         * (the app's thread) Where it was last told to go (device pixels, as `at`) and whether shown; moved there in the frame
         * being drawn; told and not put there yet (it moves with what holds it: its frame follows once it rests, settle).
         */
        float[] toldTo;
        float toldDensity;
        boolean toldShown, movedNow;
        volatile boolean unsettled;
        /** Where it was last told to go, for the main thread (whether its frame is there: TouchFrame). */
        volatile float[] lastTo;
        boolean shown;
        private boolean told;
        // (main thread) placed once where told and shown; its host done with it (ready or failed); its first picture
        // since on the display said (VIEWDRAWN: scripts/host_contract.sh android views takes its picture then)
        private boolean placedOnce, doneOnce, drawnSaid;

        NView(int id, int kind) {
            this.id = id;
            this.kind = kind;
        }

        void tell(int st) {
            if (tellOnce(st)) stood();
        }

        /**
         * Its readiness told to the app, once (android_host.c's mb_host_set_outside: kind 2, state 1 ready, -1
         * failed): on the app's thread, between frames, from any thread here.
         */
        final boolean tellOnce(int st) {
            synchronized (this) {
                if (told || closed) return false;
                told = true;
            }
            Host.view.toApp(() -> Native.outside(Native.OUTSIDE_VIEW, id, st));
            Host.main.post(() -> {
                doneOnce = true;
                drawnWhenBoth();
            });
            return true;
        }

        /** (the app's thread) How it stands (info's numbers and its state) as the app was last told, and as it is now. */
        private final double[] stoodSaid = new double[10], stoodNow = new double[10];
        private int stoodState = Integer.MIN_VALUE;
        /** Whether a look at how it stands is on its way to the app's thread. */
        private final AtomicBoolean stoodAsked = new AtomicBoolean();

        /**
         * How it stands may have changed (any thread here): looked at on the app's thread, between frames, and the app told
         * where it did (android_host.c's mb_host_set_outside: kind 13, src/ui/hostcall.mbt's outside_stood), which reads
         * it then, not each frame. Asked as often as anything changes: told only where something did.
         */
        void stood() {
            MBView mv = Host.view;
            if (closed || mv == null || !stoodAsked.compareAndSet(false, true)) return;
            mv.toApp(() -> {
                stoodAsked.set(false);
                if (closed) return;
                int st = info(id, stoodNow);
                if (st == stoodState && java.util.Arrays.equals(stoodNow, stoodSaid)) return;
                stoodState = st;
                System.arraycopy(stoodNow, 0, stoodSaid, 0, stoodNow.length);
                Native.outside(Native.OUTSIDE_STOOD, id, 0);
            });
        }

        /** (main thread) How many parts of it its frame has been since its first (a tall page's, Page.moved). */
        int partsShown;

        /**
         * A new part of it its frame is (main thread): a picture of that part said once it is on the display (VIEWDRAWN
         * id part n).
         */
        void drawnAgain() {
            partsShown++;
            drawnSaid = false;
            drawnWhenBoth();
        }

        /**
         * Once placed and done: the canvas's frame with a picture of it from then (a page's drawn again now; a video's
         * the frame it shows) said once it is on the display (VIEWDRAWN id, Picture.latch), once (a tall page's, once
         * for each part of it its frame is).
         */
        void drawnWhenBoth() {
            if (!placedOnce || !doneOnce || drawnSaid || clip == null || closed || picture == null) return;
            if (this instanceof Browser && ((Browser) this).refused != null) return;
            drawnSaid = true;
            picture.sayPart = partsShown;
            if (kind == 1 || kind == CameraView.KIND) {
                picture.sayAfter = Long.MIN_VALUE;
            } else {
                clip.sayNext = true;
                clip.invalidate();
            }
        }

        /**
         * What it asks of the app (a player's read or its letting one go, a site's request) put where the app finds it
         * (`ask`), on the app's thread between frames, and the app told it waits on it (state 0), which takes a player's
         * reads at once: no frame comes while the window is off the screen (onStop pauses the drawing; the app's thread
         * still runs), and a read untaken there failed the player (STALL_NS). One event: no frame sees the ask before
         * the word.
         */
        void askApp(Runnable ask) {
            Host.view.toApp(() -> {
                boolean say;
                synchronized (this) {
                    say = !closed;
                }
                ask.run();
                if (say) Native.outside(Native.OUTSIDE_VIEW, id, 0);
            });
        }

        /**
         * A page's readiness once it is loaded: once what it shows is drawn when it shows (WebView's visual state
         * callback: it comes for a view that is drawn, and one that shows is), at once when it does not show (nothing of
         * it is on the screen to wait for).
         */
        void pageReady(WebView w) {
            if (w == null) return;
            if (!w.isShown() || w.getWidth() == 0 || w.getHeight() == 0) {
                tell(1);
                return;
            }
            w.postVisualStateCallback(id, new WebView.VisualStateCallback() {
                @Override
                public void onComplete(long requestId) {
                    tell(1);
                }
            });
        }

        void make(Context c) {}

        /** Whether its frame is where it was last told to go (main thread): a finger down on it is the view's then. */
        boolean where() {
            float[] to = lastTo;
            if (to == null) return true;
            for (int i = 0; i < 8; i++) if (Math.abs(at[i] - to[i]) >= 0.5f) return false;
            return true;
        }

        /**
         * Its picture made anew (a new GL context: Picture.make), on the main thread before the old one's surface is
         * let go of: a page's or a site's frame drawn again on it, at its size.
         */
        void pictureAnew() {
            picture.w = picture.h = 0;
            if (clip != null) clip.invalidate();
        }

        void moved() {}

        /**
         * The part of its content its frame is, and so its picture (the app's thread, as it is told where it goes): `to`'s
         * last two, from where it is to go (`to`) and the part it was (`was`, null at first). All of it; a tall page's
         * is a part of it (Page.partOf).
         */
        void partOf(float[] to, float[] was, boolean shown) {
            to[9] = 0;
            to[10] = to[3];
        }

        /**
         * The part of its content a picture of its frame `h` pixels tall is, drawn now (main thread): its top and its
         * height, of the content's (0 to 1). All of it but a tall page's (Page.drawnPart).
         */
        float[] drawnPart(int h) {
            return WHOLE;
        }

        /** Whether a picture drawn now is the part of its content its frame is (main thread): a page scrolled to it. */
        boolean partDrawn() {
            return true;
        }

        void control(int op, double value) {}

        void destroy() {}

        // ---- a page's (kind 2) and a site's (kind 3) ----

        /** What it says to the app (siteNext, on the app's thread), oldest first. */
        final ConcurrentLinkedQueue<String> said = new ConcurrentLinkedQueue<>();
        /** Its WebView (a page's, a site's). */
        WebView web;
        /** The scripts the app sent (view_tell 1), waiting for the page there (main thread). */
        final java.util.ArrayList<String> scripts = new java.util.ArrayList<>();
        /** Whether the page there is one scripts run in: loaded, or said something since it started (main thread). */
        boolean there;
        /** A frame or page grabbed, generation-guarded across main/worker/GL/app threads. */
        final GrabState grab = new GrabState();

        void cancelGrab() {
            grab.cancel();
        }

        void commitGrab(int gen, byte[] bytes, String okLog) {
            if (closed) return;
            int res = grab.commit(gen, bytes);
            if (res == 1) {
                if (okLog != null) Host.log(okLog);
                Native.tell(Native.OUTSIDE_GRAB, id, 1);
            } else if (res == -1) {
                Native.tell(Native.OUTSIDE_GRAB, id, -1);
            }
        }

        void finishGrab(int gen, byte[] bytes, String okLog) {
            Host.main.post(() -> commitGrab(gen, bytes, okLog));
        }

        void say(String json) {
            said.add(json);
            Host.requestFrame();
        }

        /**
         * A page's or a site's main frame not let go to `request`'s address: said to the app (leave) with whether a
         * person's gesture set it off (WebResourceRequest.hasGesture), where UrlParts.leaveOk lets it be told (never
         * one of `own`, its own host's origin); its address not logged.
         */
        void leftBy(WebResourceRequest request, String own) {
            String u = request.getUrl() == null ? null : request.getUrl().toString();
            if (!UrlParts.leaveOk(u, own)) return;
            boolean gesture = request.hasGesture();
            try {
                say(new org.json.JSONObject().put("leave", u).put("gesture", gesture).toString());
            } catch (org.json.JSONException ignored) {
                return;
            }
            Host.log("view " + id + ": left by a link" + (gesture ? " (gesture)" : ""));
        }

        /**
         * A page's and a site's: when a person's own input last reached it (SystemClock.uptimeMillis: a finger down or a
         * key pressed on it, as the window hands them to its frame, TouchFrame), never a page script's; told with each
         * `said` as its age (`input_age_ms`, -1 where none came yet). Which one it was (`input_seq`): told with a window
         * asked for, as it was when it was asked for (InputMark.asked).
         */
        final InputMark input = new InputMark();

        void noteInput() {
            input.note(android.os.SystemClock.uptimeMillis());
        }

        /** How long ago that was, ms; -1 where none came yet. */
        long inputAge() {
            return input.age(android.os.SystemClock.uptimeMillis());
        }

        /**
         * (main thread) A browser's or a site's camera/microphone permission requests asked of the app (`media_ask`):
         * pending ones awaiting view_tell 10, each with what it may be granted.
         */
        boolean mediaAsk;
        boolean unbridged;
        final java.util.HashMap<Integer, android.webkit.PermissionRequest> mediaAsks = new java.util.HashMap<>();
        final java.util.HashMap<Integer, String[]> mediaAskRes = new java.util.HashMap<>();
        int mediaAskSeq;

        /**
         * (main thread) `request` (its origin `origin`, as checked) told to the app where it asked, its resources audio
         * and video capture alone and fewer than 64 are pending; else denied.
         */
        void askMedia(android.webkit.PermissionRequest request, String origin) {
            if (closed || !mediaAsk || web == null || origin == null || origin.isEmpty() || mediaAsks.size() >= 64
                    || mediaAskSeq >= Integer.MAX_VALUE) {
                request.deny();
                return;
            }
            String[] raw = request.getResources();
            if (raw == null || raw.length == 0) {
                request.deny();
                return;
            }
            boolean hasAudio = false, hasVideo = false;
            for (String r : raw) {
                if (android.webkit.PermissionRequest.RESOURCE_AUDIO_CAPTURE.equals(r)) hasAudio = true;
                else if (android.webkit.PermissionRequest.RESOURCE_VIDEO_CAPTURE.equals(r)) hasVideo = true;
                else {
                    request.deny();
                    return;
                }
            }
            if (!hasAudio && !hasVideo) {
                request.deny();
                return;
            }
            java.util.ArrayList<String> grantRes = new java.util.ArrayList<>(2);
            org.json.JSONArray kinds = new org.json.JSONArray();
            if (hasAudio) {
                grantRes.add(android.webkit.PermissionRequest.RESOURCE_AUDIO_CAPTURE);
                kinds.put("audio");
            }
            if (hasVideo) {
                grantRes.add(android.webkit.PermissionRequest.RESOURCE_VIDEO_CAPTURE);
                kinds.put("video");
            }
            int ask = ++mediaAskSeq;
            mediaAsks.put(ask, request);
            mediaAskRes.put(ask, grantRes.toArray(new String[0]));
            try {
                say(new org.json.JSONObject()
                        .put("media_ask", ask)
                        // (no `main_frame`: its WebView does not say which frame asked)
                        .put("url", origin)
                        .put("kinds", kinds)
                        .toString());
            } catch (org.json.JSONException e) {
                mediaAsks.remove(ask);
                mediaAskRes.remove(ask);
                request.deny();
            }
        }

        /** (main thread) A pending request the WebView called off: let go of, told to the app as withdrawn. */
        void mediaCanceled(android.webkit.PermissionRequest request) {
            if (request == null || mediaAsks.isEmpty()) return;
            java.util.ArrayList<Integer> gone = new java.util.ArrayList<>();
            java.util.Iterator<java.util.Map.Entry<Integer, android.webkit.PermissionRequest>> it = mediaAsks.entrySet().iterator();
            while (it.hasNext()) {
                java.util.Map.Entry<Integer, android.webkit.PermissionRequest> e = it.next();
                if (e.getValue() == request) {
                    gone.add(e.getKey());
                    mediaAskRes.remove(e.getKey());
                    it.remove();
                }
            }
            if (!closed) {
                for (int ask : gone) {
                    try {
                        say(new org.json.JSONObject().put("media_gone", ask).toString());
                    } catch (org.json.JSONException ignored) {
                    }
                }
            }
        }

        /** (main thread) The app's answer to pending request `ask`: granted what it asked, or denied; once. */
        void answerMedia(int ask, boolean grant) {
            android.webkit.PermissionRequest req = mediaAsks.remove(ask);
            String[] res = mediaAskRes.remove(ask);
            if (req == null) return;
            if (!closed && grant && res != null && res.length > 0 && web != null) req.grant(res);
            else req.deny();
        }

        /** (main thread) Every pending request denied (a new page, its process gone, closed), told withdrawn where `notify`. */
        void denyPendingMedia(boolean notify) {
            if (mediaAsks.isEmpty()) return;
            java.util.ArrayList<android.webkit.PermissionRequest> list = new java.util.ArrayList<>(mediaAsks.values());
            mediaAsks.clear();
            mediaAskRes.clear();
            for (android.webkit.PermissionRequest req : list) req.deny();
            if (notify && !closed) {
                try {
                    say(new org.json.JSONObject().put("media_gone", 0).toString());
                } catch (org.json.JSONException ignored) {
                }
            }
        }

        /** The page's own way to the app (`invarHost.post(text)`, in the page and its frames), on the bridge's thread. */
        final class Bridge {
            @JavascriptInterface
            public void post(String text) {
                if (closed || text == null) return;
                try {
                    // (with how long ago a person's own input last reached it: none of a script's counted; -1 none yet)
                    long age = inputAge();
                    say(new org.json.JSONObject().put("said", text).put("input_age_ms", age).toString());
                } catch (org.json.JSONException e) {
                    return;
                }
                // (said by the page there: what was sent to it runs)
                Host.main.post(() -> {
                    there = true;
                    runScripts();
                });
            }
        }

        /** The page bridged to the app, and told who takes a finger on it (main thread, as it is made). */
        @SuppressLint({"SetJavaScriptEnabled", "JavascriptInterface", "AddJavascriptInterface"})
        void bridge(WebView w) {
            Bridge b = new Bridge();
            w.addJavascriptInterface(b, "invarHost");
        }

        /** A new page started: scripts wait for it (main thread). */
        void pageStarted() {
            there = false;
        }

        /** The page loaded: what waits runs (main thread). */
        void pageLoaded() {
            there = true;
            runScripts();
        }

        void runScripts() {
            if (!there || web == null || closed || unbridged) return;
            for (String js : scripts) web.evaluateJavascript(js, null);
            scripts.clear();
        }

        /** A script the app sent: run in the page there, or kept until it is (any thread). */
        void script(String js) {
            if (unbridged) return;
            Host.main.post(() -> {
                if (closed || unbridged) return;
                scripts.add(js);
                runScripts();
            });
        }

        /** What its page shows now, at its view's size, as a PNG (main thread): `still` once it is drawn. */
        void grabPage() {
            final int gen = grab.begin();
            WebView w = web;
            if (w == null || w.getWidth() == 0 || w.getHeight() == 0) {
                commitGrab(gen, null, null);
                return;
            }
            Bitmap b = null;
            try {
                b = Bitmap.createBitmap(w.getWidth(), w.getHeight(), Bitmap.Config.ARGB_8888);
                w.draw(new android.graphics.Canvas(b));
                final Bitmap bmp = b;
                new Thread(() -> {
                    byte[] bytes = null;
                    try {
                        if (grab.isCurrent(gen)) {
                            ByteArrayOutputStream out = new ByteArrayOutputStream();
                            if (bmp.compress(Bitmap.CompressFormat.PNG, 100, out)) {
                                bytes = out.toByteArray();
                            }
                        }
                    } catch (Throwable e) {
                        Host.log("view " + id + ": page not grabbed: " + e);
                    } finally {
                        bmp.recycle();
                    }
                    final byte[] got = bytes;
                    final String log = got != null ? "view " + id + ": page grabbed (" + got.length + " bytes)" : null;
                    finishGrab(gen, got, log);
                }, "invar-grab").start();
                b = null;
            } catch (Throwable e) {
                if (b != null) b.recycle();
                Host.log("view " + id + ": page not grabbed: " + e);
                commitGrab(gen, null, null);
            }
        }
    }

    /**
     * The frame a view sits in, which takes a finger as the app says (view_tell 2, ui's NativeView::touch): its view's
     * ("all"); the canvas's (MBView: "through", none of it to the view); the view's until a second finger comes down
     * ("pinch") or the finger has gone further up or down than across past the slop ("vertical"; a finger that went
     * sideways past it first stays the view's to its end), the canvas's from there: the view told the touch is called
     * off, the canvas given it from where it went down. A finger that goes down where the app draws something that
     * takes a press over the view (view_tell 4: `covers`), or outside the part of it seen (`seen`), is the canvas's.
     *
     * It draws nothing in the window: a page's or a site's draws itself, its WebView in it, into its view's picture
     * instead, whole (the part seen is the canvas's to cut), each time something in it changes (Flutter's
     * PlatformViewWrapper draws a platform view so); a video's player draws into its picture itself.
     */
    static final class TouchFrame extends FrameLayout {
        final NView owner;
        String mode = "all";
        /** The part of it seen (its frame's pixels), null for all of it: a finger down outside is the canvas's. */
        android.graphics.Rect seen;
        /** Its next picture's frame said once it is on the display (NView.drawnWhenBoth). */
        boolean sayNext;
        /** Where the app draws what takes a press over the view: x0 y0 x1 y1 …, the canvas's pixels. */
        float[] covers = new float[0];
        float slop;
        float downX, downY;
        // the finger that went down: its pointer id and when (what the canvas is given as its down, the same finger)
        int downId;
        long downAt;
        boolean taken;
        /** The finger went sideways past the slop first (vertical): the page's to the end of the touch. */
        boolean sideways;

        TouchFrame(Context c, NView owner) {
            super(c);
            this.owner = owner;
            // (drawn by draw(), below, not only its children's dispatchDraw)
            setWillNotDraw(false);
        }

        @Override
        public void draw(Canvas canvas) {
            NView v = owner;
            if (Picture.shouldSkipTouchDraw(v)) return;
            Picture p = v.picture;
            int w = getWidth(), h = getHeight();
            if (w <= 0 || h <= 0) return;
            Surface s;
            if (p.imageReader) {
                s = p.ensureReader(w, h);
                if (s == null || !s.isValid()) return;
            } else {
                SurfaceTexture st = p.st;
                s = p.surface;
                if (st == null || s == null || !s.isValid()) return;
                if (w != p.w || h != p.h) st.setDefaultBufferSize(w, h);
            }
            // (the part of its content this picture is, as its page is scrolled now: Page.partOf)
            float[] part = v.drawnPart(h);
            Canvas c;
            try {
                c = s.lockHardwareCanvas();
            } catch (RuntimeException e) {
                Host.log("view " + v.id + ": its picture not drawn: " + e);
                return;
            }
            try {
                c.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR);
                super.draw(c);
            } finally {
                p.w = w;
                p.h = h;
                long at = System.nanoTime();
                p.drawn(at, part);
                // (this frame's time, which its buffer's is not before: a frame from then on said, Picture.latch; a tall
                // page's once it shows the part asked)
                if (!Picture.shouldSkipTouchDraw(v) && sayNext && v.partDrawn()) {
                    sayNext = false;
                    p.armSayAfter(at);
                }
                s.unlockCanvasAndPost(c);
            }
        }

        // (something in it changed, the WebView's page or how it is laid out or scaled: its picture drawn again; the
        // window would draw only the view that changed, not this frame)
        @Override
        public void onDescendantInvalidated(View child, View target) {
            super.onDescendantInvalidated(child, target);
            invalidate();
        }

        @Override
        public boolean dispatchTouchEvent(MotionEvent e) {
            // (through: none of it is the view's; MBView, under this layer, is given it by the window)
            if (mode.equals("through")) {
                if (owner instanceof Browser) ((Browser) owner).cancelScrollDrag();
                return false;
            }
            // (a finger down while its view moves, its frame not where the view shows yet: the canvas's, as what
            // moves under a finger is the list's to stop)
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && !owner.where()) return false;
            // (a finger down on what is not seen of it is not the view's: the window gives it to MBView)
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
                android.graphics.Rect r = seen;
                if (r != null && !r.contains((int) e.getX(), (int) e.getY())) return false;
            }
            // (down under what the app draws over the view: the canvas's, the rest of the touch with it)
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && covered(e)) return false;
            // (a person's own finger down on its page: the system's, none a script makes)
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) owner.noteInput();
            boolean handled = super.dispatchTouchEvent(e);
            if (owner instanceof Browser) ((Browser) owner).observeTouch(e);
            return handled;
        }

        @Override
        public boolean dispatchKeyEvent(android.view.KeyEvent e) {
            // (a person's own key pressed while its page has the focus: the system's, none a script makes)
            if (e.getAction() == android.view.KeyEvent.ACTION_DOWN) owner.noteInput();
            return super.dispatchKeyEvent(e);
        }

        @Override
        public boolean onInterceptTouchEvent(MotionEvent e) {
            switch (e.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    downX = e.getX();
                    downY = e.getY();
                    downId = e.getPointerId(0);
                    downAt = e.getEventTime();
                    taken = false;
                    sideways = false;
                    return false;
                case MotionEvent.ACTION_POINTER_DOWN:
                    if (mode.equals("pinch")) return take(e);
                    return false;
                case MotionEvent.ACTION_MOVE:
                    if (mode.equals("vertical") && !sideways) {
                        float dx = e.getX() - downX, dy = e.getY() - downY;
                        if (Math.abs(dy) > slop && Math.abs(dy) > Math.abs(dx)) return take(e);
                        // sideways first: the page's
                        if (Math.abs(dx) > slop) sideways = true;
                    }
                    return false;
                default:
                    return false;
            }
        }

        /** Whether the finger is where the app draws something that takes a press over the view. */
        private boolean covered(MotionEvent e) {
            MBView v = Host.view;
            if (v == null || covers.length < 4) return false;
            float x = e.getX() + getLeft() + getTranslationX() - v.getLeft(), y = e.getY() + getTop() + getTranslationY() - v.getTop();
            for (int j = 0; j + 3 < covers.length; j += 4)
                if (x >= covers[j] && x < covers[j + 2] && y >= covers[j + 1] && y < covers[j + 3]) return true;
            return false;
        }

        /** The touch the canvas's from now on: it is given it from where it went down (then as it is now). */
        private boolean take(MotionEvent e) {
            taken = true;
            if (owner instanceof Browser) ((Browser) owner).cancelScrollDrag();
            // (the first finger by its own id, where and when it went down: the same finger the rest of the touch is)
            MotionEvent down = first(e, MotionEvent.ACTION_DOWN, downAt, downX, downY);
            toCanvas(down);
            down.recycle();
            int i = e.findPointerIndex(downId);
            if (e.getActionMasked() == MotionEvent.ACTION_POINTER_DOWN && i >= 0) {
                // the first finger where it is now, then the second's coming down
                MotionEvent at = first(e, MotionEvent.ACTION_MOVE, e.getEventTime(), e.getX(i), e.getY(i));
                toCanvas(at);
                at.recycle();
            }
            toCanvas(e);
            return true;
        }

        /** An event of the first finger alone, by its own pointer id, `action` at `time` where (x, y) are. */
        private MotionEvent first(MotionEvent like, int action, long time, float x, float y) {
            MotionEvent.PointerProperties[] p = { new MotionEvent.PointerProperties() };
            p[0].id = downId;
            p[0].toolType = MotionEvent.TOOL_TYPE_FINGER;
            MotionEvent.PointerCoords[] c = { new MotionEvent.PointerCoords() };
            c[0].x = x;
            c[0].y = y;
            c[0].pressure = 1f;
            c[0].size = 1f;
            return MotionEvent.obtain(downAt, time, action, 1, p, c, like.getMetaState(), like.getButtonState(), 1f, 1f,
                    like.getDeviceId(), 0, like.getSource(), 0);
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            if (!taken) return false;
            toCanvas(e);
            int a = e.getActionMasked();
            if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) taken = false;
            return true;
        }

        private void toCanvas(MotionEvent e) {
            MBView v = Host.view;
            if (v == null) return;
            MotionEvent m = MotionEvent.obtain(e);
            m.offsetLocation(getLeft() + getTranslationX() - v.getLeft(), getTop() + getTranslationY() - v.getTop());
            v.dispatchTouchEvent(m);
            m.recycle();
        }
    }

    // ---- the app's thread ----

    /** Whether the WebView's cookies are being cleared (a run's start: clearCookies), and the sites waiting for it (main thread). */
    static boolean cookiesClearing;
    static final java.util.ArrayList<Runnable> afterCookies = new java.util.ArrayList<>();

    /**
     * A run's start (scripted, driven, taped: MainActivity): the WebView's cookies cleared (they live in the app's data,
     * which a force-stop keeps), so that a run's sites begin with none whatever the last run left; no site opens before
     * it is done (main thread).
     */
    static void clearCookies() {
        cookiesClearing = true;
        CookieManager jar = CookieManager.getInstance();
        jar.removeAllCookies(removed -> {
            jar.flush();
            Host.log("views: cookies cleared for the run");
            cookiesClearing = false;
            for (Runnable r : afterCookies) r.run();
            afterCookies.clear();
        });
    }

    /**
     * The name the app's views are served under (@hostapi.set_site_name, android_host.c): a site's host
     * preview.NAME.invalid, a page's page.NAME.invalid; "mbui" till the app says it, before it opens one.
     */
    static void siteName(String name) {
        if (name == null || name.isEmpty()) return;
        Page.PAGE_HOST = "page." + name + ".invalid";
        Site.HOST = "preview." + name + ".invalid";
    }

    /** view_open's kind of a page opened with settings (@hostapi.view_kind_page_set). */
    static final int PAGE_SET = 7;

    static int open(int asked, String arg) {
        if (asked < 1 || asked > PAGE_SET) return 0;
        // a page with settings (ui's NativeView::page `media_needs_tap`): a line of them, read whole or refused as the
        // other hosts read it (BrowserSettings.pageNeedsTap), then its HTML; a page from here on
        final int kind = asked == PAGE_SET ? 2 : asked;
        boolean needsTap = false;
        if (asked == PAGE_SET) {
            int nl = arg == null ? -1 : arg.indexOf('\n');
            int tap = nl < 0 ? -1 : BrowserSettings.pageNeedsTap(arg.substring(0, nl));
            if (tap < 0) {
                Host.log("view: page refused its settings");
                return 0;
            }
            needsTap = tap == 1;
            arg = arg.substring(nl + 1);
        }
        if (kind == CameraView.KIND && !"front".equals(arg) && !"back".equals(arg)) return 0;
        // a browser's settings past its address and a line break (ui's browser_settings: `partition`, `leave_zones`,
        // `persistent`, `open_tab`, `hover`, `download`, `bg`)
        BrowserSettings bs = kind == 5 ? BrowserSettings.parse("{}") : null;
        if (kind == 5 && arg != null && arg.indexOf('\n') >= 0) {
            int nl = arg.indexOf('\n');
            // (read whole or refused, strict RFC 8259 JSON as the other hosts read it: BrowserSettings; anything else
            // opens none, never a default in its place)
            bs = BrowserSettings.parse(arg.substring(nl + 1));
            if (bs == null) {
                Host.log("view: browser refused its settings");
                return 0;
            }
            arg = arg.substring(0, nl);
        }
        // a site's settings past its start and a line break (ui's NativeView::site: `media_ask` / `bridged`, read whole
        // or refused as the other hosts read it: BrowserSettings.siteSettings)
        int siteFlags = 0;
        if (kind == 3 && arg != null && arg.indexOf('\n') >= 0) {
            int nl = arg.indexOf('\n');
            siteFlags = BrowserSettings.siteSettings(arg.substring(nl + 1));
            arg = arg.substring(0, nl);
            if (siteFlags < 0 || arg.indexOf('\r') >= 0 || arg.indexOf('\0') >= 0) {
                Host.log("view: site refused its settings");
                return 0;
            }
        }
        // a browser's first address: http(s) only, as the app checked (refused here too)
        if (kind == 5 && !Browser.addressOk(arg)) {
            Host.log("view: browser refused its first address");
            return 0;
        }
        int id = next.incrementAndGet();
        // a stream's picture on a layer of its own under the canvas (kind 4, `arg` the stream's id): StreamLayer's
        if (kind == 4) return StreamLayer.open(id, arg) ? id : 0;
        NView v;
        switch (kind) {
            case 1: v = new Video(id, arg); break;
            case 2: v = new Page(id, arg, needsTap); break;
            case 5: v = new Browser(id, arg, bs); break;
            case CameraView.KIND: v = new CameraView(id, "front".equals(arg)); break;
            default: v = new Site(id, arg); break;
        }
        if (kind == 3) {
            v.mediaAsk = (siteFlags & 1) != 0;
            v.unbridged = (siteFlags & 2) != 0;
        }
        // TouchFrame-backed WebViews (Page, Site, Browser) use ImageReader + HardwareBuffer EGLImage import
        // to avoid the SurfaceTexture updateTexImage <-> ANGLE global EGL mutex AB-BA deadlock on API 36.
        // Video and CameraView keep SurfaceTexture.
        boolean usesImageReader = Picture.usesImageReader(kind, Build.VERSION.SDK_INT);
        v.picture = new Picture(id, v instanceof CameraView ? (CameraView) v : null, usesImageReader);
        if (kind != CameraView.KIND && !usesImageReader) v.picture.make();
        views.put(id, v);
        // (of a video its address's scheme and host, of a site how long its path is: they may be the person's)
        Host.log("view " + id + ": open " + (kind == 1 ? "video " + Host.said(arg)
                : kind == 2 ? "page of " + arg.length() + " characters"
                : kind == 5 ? "browser" : kind == CameraView.KIND ? "camera" : "site at a path of " + arg.length()));
        Host.main.post(() -> {
            if (v.closed) return;
            if (!zOrder.contains(v)) zOrder.add(v);
            if ((kind == 3 || kind == 5) && cookiesClearing) {
                afterCookies.add(() -> make(v, kind));
                return;
            }
            // a WebView's first, made before the window first had the focus: the browser's engine starting on the main
            // thread (seconds on an emulator) held the window's FocusEvent past the input timeout, an ANR, the app
            // ended (the Android host CI's site contract, 39781713658): made once that event is handled
            if (kind != 1 && kind != CameraView.KIND && !focusedOnce) {
                afterFocus.add(() -> make(v, kind));
                return;
            }
            make(v, kind);
        });
        return id;
    }

    /** Whether the window has had the focus since the app started (main thread). */
    static boolean focusedOnce;

    /** Views waiting for that (main thread). */
    static final java.util.ArrayList<Runnable> afterFocus = new java.util.ArrayList<>();

    /** Desired front-to-back stacking order of open views (bottom to top, main thread). */
    static final java.util.ArrayList<NView> zOrder = new java.util.ArrayList<>();

    private static float validDensity(float d) {
        return Float.isFinite(d) && d > 0f ? d : 0f;
    }

    private static float frameDensity(NView v) {
        float d = validDensity(v.toldDensity);
        if (d > 0f) return d;
        d = validDensity(MBView.appDensity);
        if (d > 0f) return d;
        if (Host.view != null) {
            d = validDensity(Host.view.density);
            if (d > 0f) return d;
        }
        return 1f;
    }

    private static void applyTouch(NView v, float d, boolean explicit) {
        float dd = validDensity(d);
        if (dd > 0f) {
            v.touchDensity = dd;
            if (explicit) v.touchDensityExplicit = true;
        }
        if (v.clip == null) return;
        float scale = v.touchDensity > 0f ? v.touchDensity : 1f;
        if (v.touchMode != null) {
            v.clip.mode = v.touchMode;
            v.clip.slop = v.touchSlopPt * scale;
        }
        if (v.coversPt != null) {
            float[] px = new float[v.coversPt.length];
            for (int i = 0; i < px.length; i++) px[i] = v.coversPt[i] * scale;
            v.clip.covers = px;
        }
    }

    /** The window has the focus (MainActivity.onWindowFocusChanged): the views waiting for it made after this event. */
    static void focused() {
        if (focusedOnce) return;
        focusedOnce = true;
        Host.main.post(() -> {
            for (Runnable r : afterFocus) r.run();
            afterFocus.clear();
        });
    }

    /** A view made and put in the layer (main thread). */
    private static void make(NView v, int kind) {
        if (v.closed) return;
        if (layer == null) {
            v.tell(-1);
            return;
        }
        v.context = new android.content.MutableContextWrapper(layer.getContext());
        v.clip = new TouchFrame(v.context, v);
        float d = (v.touchDensityExplicit && v.touchDensity > 0f) ? v.touchDensity : frameDensity(v);
        applyTouch(v, d, false);
        v.clip.setClipChildren(true);
        v.clip.setBackgroundColor(kind == 1 ? Color.BLACK : kind == 2 ? Color.WHITE : Color.TRANSPARENT);
        v.clip.setVisibility(View.GONE);
        v.make(v.context);
        int idx = zOrder.indexOf(v);
        if (idx < 0) {
            idx = zOrder.size();
            zOrder.add(v);
        }
        insertAtZOrder(layer, v, idx, new FrameLayout.LayoutParams(0, 0));
        if (v.pendingTo != null) {
            put(v, v.pendingTo, v.pendingShown);
            v.pendingTo = null;
        }
    }

    /**
     * Where the app says view `id` shows (the app's thread, as the frame is made). Moved only (as large, as round, still shown;
     * cut anew or not: a list scrolled under it, its edge), nothing is done for it now: the canvas draws its picture
     * there in this frame, as cut as it is, and its frame, which takes the touches on it, follows once it rests
     * (framed): a move of a system view makes the window draw again, each frame of a scroll. Shown, hidden or sized
     * anew, or a tall page's part of it moved on (partOf), it is put there at once.
     */
    static void place(int id, float x, float y, float w, float h, float cx0, float cy0, float cx1, float cy1,
                      float r0, float r1, float r2, float r3, boolean shown) {
        NView v = views.get(id);
        float d = MBView.appDensity;
        if (v == null) {
            StreamLayer.place(id, x, y, w, h, cx0, cy0, cx1, cy1, shown, d);
            return;
        }
        float a0 = Math.abs(r0), a1 = Math.abs(r1), a2 = Math.abs(r2), a3 = Math.abs(r3);
        float most = Math.max(Math.max(a0, a1), Math.max(a2, a3));
        float[] to = {x * d, y * d, w * d, h * d, cx0 * d, cy0 * d, cx1 * d, cy1 * d, most * d, 0, 0,
                a0 * d, a1 * d, a2 * d, a3 * d};
        place(v, to, shown, d);
    }

    private static void place(NView v, float[] to, boolean shown, float d) {
        float[] was = v.toldTo;
        boolean densityChanged = was == null || v.toldDensity != d;
        v.partOf(to, was, shown);
        boolean moved = was != null && d == v.toldDensity && shown && v.toldShown && Math.abs(to[2] - was[2]) < 0.5f
                && Math.abs(to[3] - was[3]) < 0.5f && Math.abs(to[8] - was[8]) < 0.5f
                && Math.abs(to[9] - was[9]) < 0.5f && Math.abs(to[10] - was[10]) < 0.5f
                && Math.abs(to[11] - was[11]) < 0.5f && Math.abs(to[12] - was[12]) < 0.5f
                && Math.abs(to[13] - was[13]) < 0.5f && Math.abs(to[14] - was[14]) < 0.5f;
        v.toldTo = to;
        v.toldDensity = d;
        v.toldShown = shown;
        v.lastTo = to;
        if (moved) {
            v.movedNow = true;
            v.unsettled = true;
            return;
        }
        v.unsettled = false;
        tellPut(v, to, shown, densityChanged ? validDensity(d) : 0f);
    }

    /** App thread, after placement callbacks: the app only re-sends views whose point geometry changed. */
    static void rescale(float d) {
        float dd = validDensity(d);
        for (NView v : views.values()) {
            if (v.closed) continue;
            if (v.toldTo == null || v.toldDensity == d) {
                if (dd > 0f) {
                    Host.main.post(() -> {
                        if (!v.closed) applyTouch(v, dd, true);
                    });
                }
                continue;
            }
            float[] to = v.toldTo.clone();
            float ratio = d / v.toldDensity;
            for (int i = 0; i < to.length; i++) {
                if (i != 9 && i != 10) to[i] *= ratio; // The page's captured portion is recomputed by partOf.
            }
            place(v, to, v.toldShown, d);
        }
    }

    /**
     * A frame made (MBView, the app's thread): `more` whether another follows at once (the app asks for one). A view moved in
     * it rests once a frame passes that does not move it, or none follows: its frame put where it shows.
     */
    static void framed(boolean more) {
        for (NView v : views.values()) {
            if (!v.unsettled) continue;
            if (v.movedNow) {
                v.movedNow = false;
                if (more) continue;
            }
            v.unsettled = false;
            tellPut(v, v.toldTo, v.toldShown, 0f);
        }
    }

    /** View `v` put at `to`, shown or not, on the main thread (once made: where it is to go kept until then). */
    private static void tellPut(NView v, float[] to, boolean shown, float touchD) {
        Host.main.post(() -> {
            if (v.closed) return;
            if (touchD > 0f) applyTouch(v, touchD, true);
            if (v.clip == null) {
                v.pendingTo = to;
                v.pendingShown = shown;
                return;
            }
            put(v, to, shown);
        });
    }

    /** View `v` (made) put at `to` (device pixels: its content's rect, its clip, its corners), shown or not (main thread). */
    private static void put(NView v, float[] to, boolean shown) {
        {
            int id = v.id;
            boolean same = v.shown == shown;
            for (int i = 0; i < v.at.length && same; i++) same = Math.abs(v.at[i] - to[i]) < 0.5f;
            if (same) return;
            System.arraycopy(to, 0, v.at, 0, v.at.length);
            v.shown = shown;
            int l = Math.round(to[4]), t = Math.round(to[5]);
            int cw = Math.max(0, Math.round(to[6]) - l), ch = Math.max(0, Math.round(to[7]) - t);
            // The frame moved by its translation, never by its margins: a layout each frame a list scrolls (a page
            // in a message) dropped frames. A page's or a site's frame is its content's rect (a tall page's, the part
            // of it near what is seen: partOf), the part of it within the clip `seen`, so only a new size lays it out
            // again (and draws its picture again); a video's is the clip's. Moved, nothing of it is drawn again: the
            // canvas draws its picture where the app paints it.
            boolean whole = v.kind != 1;
            int fx = whole ? Math.round(to[0]) : l, fy = whole ? Math.round(to[1]) + Math.round(to[9]) : t;
            int fw = whole ? Math.max(0, Math.round(to[2])) : cw, fh = whole ? Math.max(0, Math.round(to[10])) : ch;
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) v.clip.getLayoutParams();
            if (p.leftMargin != 0 || p.topMargin != 0 || p.width != fw || p.height != fh) {
                p.leftMargin = 0;
                p.topMargin = 0;
                p.width = fw;
                p.height = fh;
                v.clip.setLayoutParams(p);
            }
            v.clip.setTranslationX(fx);
            v.clip.setTranslationY(fy);
            v.clip.seen = whole ? new android.graphics.Rect(l - fx, t - fy, l - fx + cw, t - fy + ch) : null;
            v.clip.setVisibility(shown && cw > 0 && ch > 0 ? View.VISIBLE : View.GONE);
            v.moved();
            if (shown) {
                // where it is now, in device pixels (scripts/host_contract.sh HOST views compares it with VIEWTOLD),
                // on a run's draw log only: not at each step of a scroll
                if (drawLog()) Host.log(String.format(java.util.Locale.ROOT,
                        "VIEWAT %d %.4f %.4f %.4f %.4f %d %d %d %d %.4f %.4f %.4f %.4f %.4f", id, to[0], to[1], to[2],
                        to[3], l, t, l + cw, t + ch, to[8], to[11], to[12], to[13], to[14]));
                v.placedOnce = true;
                v.drawnWhenBoth();
            }
        }
    }

    /** Whether the run keeps a draw log (INVAR_DRAW_LOG): where each view is put said there. */
    static boolean drawLog() {
        return "1".equals(Env.get("INVAR_DRAW_LOG"));
    }

    private static void insertAtZOrder(FrameLayout to, NView v, int zIdx, FrameLayout.LayoutParams p) {
        int insertAt = -1;
        for (int j = zIdx + 1; j < zOrder.size(); j++) {
            NView u = zOrder.get(j);
            if (!u.closed && u.clip != null && u.clip.getParent() == to) {
                insertAt = to.indexOfChild(u.clip);
                break;
            }
        }
        if (insertAt < 0) {
            for (int j = zIdx - 1; j >= 0; j--) {
                NView u = zOrder.get(j);
                if (!u.closed && u.clip != null && u.clip.getParent() == to) {
                    insertAt = to.indexOfChild(u.clip) + 1;
                    break;
                }
            }
        }
        if (insertAt >= 0) to.addView(v.clip, insertAt, p);
        else to.addView(v.clip, p);
    }

    /**
     * The layer of the activity resumed (MainActivity's, OverActivity's: each has its own), the views still open moved
     * into it from the other's, where they were placed; laid out in it as they were, and made in it from then on (a
     * WebView's dialogs and pickers in an activity that lives, not in the one finished). On the main thread.
     */
    static void moveTo(FrameLayout to) {
        layer = to;
        NView next = null;
        int nextIdx = Integer.MAX_VALUE;
        for (int i = zOrder.size() - 1; i >= 0; i--) {
            NView v = zOrder.get(i);
            if (v.closed || v.clip == null || v.clip.getParent() != to) continue;
            int idx = to.indexOfChild(v.clip);
            if (idx > nextIdx) {
                FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) v.clip.getLayoutParams();
                to.removeView(v.clip);
                int at = to.indexOfChild(next.clip);
                to.addView(v.clip, at, p);
                idx = at;
            }
            next = v;
            nextIdx = idx;
        }
        for (int i = 0; i < zOrder.size(); i++) {
            NView v = zOrder.get(i);
            if (v.closed || v.clip == null || v.clip.getParent() == to) continue;
            android.view.ViewGroup from = (android.view.ViewGroup) v.clip.getParent();
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) v.clip.getLayoutParams();
            if (from != null) from.removeView(v.clip);
            v.context.setBaseContext(to.getContext());
            insertAtZOrder(to, v, i, p);
        }
    }

    /**
     * The app off the screen (MainActivity, the main thread): each video playing paused, as an iPhone's AVPlayer is as
     * its app goes to the background; it stays paused once back (the app sees it so: info's 2), played again by a tap.
     */
    static void behind() {
        for (NView v : views.values()) {
            if (v.closed || !(v instanceof Video)) continue;
            ExoPlayer p = ((Video) v).player;
            if (p != null && p.getPlayWhenReady()) p.pause();
        }
    }

    /** Whether WebView engine prewarm has been queued or triggered once this process (main thread). */
    private static boolean browserProviderPrewarmed;
    private static boolean browserPrewarmQueued;

    /**
     * Opt-in browser engine prewarm (android_host.c's mb_host_browser_prewarm, app thread):
     * gated behind {@link #afterFocus} so WebView Chromium startup never blocks the window's first FocusEvent
     * (preserving the zero-ANR invariant and avoiding races with early partition drops).
     * Uses AndroidX {@code WebViewCompat.startUpWebView} (which runs native async startup on WebView 131+ and
     * falls back internally to {@code WebSettings.getDefaultUserAgent} on older providers), with a direct
     * default-priority background thread fallback if AndroidX WebKit is unavailable at runtime.
     * Never pre-creates a {@code WebView} instance (zero cross-profile or ephemeral state sharing).
     */
    static void browserPrewarm(String partition, boolean persistent) {
        if (partition != null && !UrlParts.partitionOk(partition)) return;
        Host.main.post(() -> {
            if (browserProviderPrewarmed || browserPrewarmQueued) return;
            Runnable warm = () -> {
                browserPrewarmQueued = false;
                if (browserProviderPrewarmed) return;
                Context rawCtx = layer != null ? layer.getContext() : Host.urlAppCtx;
                Context appCtx = rawCtx != null ? rawCtx.getApplicationContext() : null;
                if (appCtx == null) return;
                browserProviderPrewarmed = true;
                try {
                    java.util.concurrent.Executor bg = r -> {
                        try {
                            new Thread(() -> {
                                try {
                                    r.run();
                                } catch (Throwable ignored) {
                                }
                            }, "invar-browser-prewarm").start();
                        } catch (Throwable ignored) {
                        }
                    };
                    androidx.webkit.WebViewStartUpConfig cfg =
                            new androidx.webkit.WebViewStartUpConfig.Builder(bg)
                                    .setShouldRunUiThreadStartUpTasks(true)
                                    .build();
                    androidx.webkit.WebViewCompat.startUpWebView(appCtx, cfg, result -> { });
                    return;
                } catch (Throwable ignored) {
                    // AndroidX WebKit unavailable or failed; fall back to default-priority background preload.
                }
                try {
                    new Thread(() -> {
                        try {
                            WebSettings.getDefaultUserAgent(appCtx);
                        } catch (Throwable ignored) {
                            // Best-effort provider preload; WebView initializes lazily on demand.
                        }
                    }, "invar-browser-prewarm").start();
                } catch (Throwable ignored) {
                }
            };
            if (!focusedOnce) {
                browserPrewarmQueued = true;
                afterFocus.add(warm);
            } else {
                warm.run();
            }
        });
    }

    static void cameraActivityDestroyed(MainActivity owner) {
        CameraView.activityDestroyed(owner);
    }

    static boolean cameraPermissionAnswered(MainActivity owner, int request, int[] results) {
        if (request != CameraView.ASK_PERMISSION) return false;
        CameraView.permissionAnswered(owner,
                results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
        return true;
    }

    static void pauseCameras() {
        for (NView v : views.values()) {
            if (v instanceof CameraView) ((CameraView) v).suspend();
        }
    }

    static void resumeCameras() {
        for (NView v : views.values()) {
            if (v instanceof CameraView) ((CameraView) v).resume();
        }
    }

    static void close(int id) {
        NView v = views.remove(id);
        if (v == null) {
            StreamLayer.close(id);
            return;
        }
        v.closed = true;
        if (v instanceof CameraView) ((CameraView) v).closeLuma();
        v.grab.close();
        Host.log("view " + id + ": closed (" + (long) v.bytes + " bytes given)");
        // (those its own reader reads stopped: the app stops its own as the view closes)
        if (v instanceof Video) {
            for (Runnable stop : ((Video) v).directs.values()) stop.run();
            ((Video) v).directs.clear();
        }
        // (no frame draws its picture from now on; its surface let go once nothing draws on it)
        Picture p = v.picture;
        p.drop();
        Host.main.post(() -> {
            zOrder.remove(v);
            v.pendingTo = null;
            v.pendingShown = false;
            v.touchMode = null;
            v.touchSlopPt = 0f;
            v.coversPt = null;
            v.touchDensity = 0f;
            v.touchDensityExplicit = false;
            v.destroy();
            // out of whichever layer it is in (an activity's other than the one resumed now, not yet moved)
            if (v.clip != null && v.clip.getParent() != null) ((android.view.ViewGroup) v.clip.getParent()).removeView(v.clip);
            p.letGo();
        });
    }

    // ---- the views' pictures ----

    /** The texture the canvas draws view `id`'s picture with now (0: none; android_host.c's MB_VIEW_TEX + id). */
    static native void texture(int id, int tex);

    /**
     * The part of view `id`'s content its picture is now: its top and its height, of the content's (0 to 1; all of it
     * but a tall page's, Page.partOf). The canvas draws the picture there, and nothing of the content outside it.
     */
    static native void part(int id, float top, float height);

    /**
     * Binds an {@link ImageReader} frame's {@link HardwareBuffer} to external texture {@code ext} via
     * {@code eglGetNativeClientBufferANDROID} -> {@code eglCreateImageKHR} -> {@code glEGLImageTargetTexture2DOES}.
     * Returns a non-zero {@code EGLImageKHR} handle other than {@code -1} (may be negative on 64-bit systems with
     * tagged pointers) to destroy with {@link #destroyEglImage}, {@code 0} on per-buffer or GL target failure,
     * or {@code -1} when unsupported on this build, display, or context. GL thread only.
     */
    static native long importHardwareBuffer(HardwareBuffer hb, int ext);

    /** Destroys an {@code EGLImageKHR} returned by {@link #importHardwareBuffer}. GL thread only. */
    static native void destroyEglImage(long image);

    /** All of a view's content. */
    static final float[] WHOLE = {0f, 1f};

    /** The largest texture the GL context takes, in pixels a side (read as drawing is set up: textureMostRead). */
    static volatile int textureMost;

    /** Resets cached GL_MAX_TEXTURE_SIZE when the GL context is recreated. */
    static void textureMostReset() {
        textureMost = 0;
    }

    /** The largest texture the GL context now current takes read (GL thread, MBView.onSurfaceCreated). */
    static void textureMostRead() {
        if (textureMost != 0) return;
        int[] most = {0};
        GLES30.glGetIntegerv(GLES30.GL_MAX_TEXTURE_SIZE, most, 0);
        textureMost = most[0] > 0 ? most[0] : 2048;
    }

    /**
     * Pictures done with (a SurfaceTexture and its picture), let go of on the GL thread as it next latches: with the
     * external texture it was attached to, where it was in this context.
     */
    private static final class RetiredSurface {
        final SurfaceTexture texture;
        final Picture picture;
        final Surface surface;

        RetiredSurface(SurfaceTexture texture, Picture picture, Surface surface) {
            this.texture = texture;
            this.picture = picture;
            this.surface = surface;
        }
    }

    private static final ConcurrentLinkedQueue<RetiredSurface> doneWith = new ConcurrentLinkedQueue<>();

    /** ImageReaders retired on resize or close, closed on the GL thread after any fenced blit completes. */
    private static final class RetiredReader {
        final Picture.ReaderSlot slot;
        final Picture picture;
        final boolean discard;

        RetiredReader(Picture.ReaderSlot slot, Picture picture) {
            this(slot, picture, false);
        }

        RetiredReader(Picture.ReaderSlot slot, Picture picture, boolean discard) {
            this.slot = slot;
            this.picture = picture;
            this.discard = discard;
        }
    }

    private static final ConcurrentLinkedQueue<RetiredReader> doneReaders = new ConcurrentLinkedQueue<>();
    private static int latchGen; // GL thread only

    /** Schedules a GL redraw to run latch() again without waking an app frame that FrameMail may drop as quiet. */
    static void latchAgain() {
        MBView m = Host.view;
        if (m != null) m.pictureFrame();
    }

    /**
     * As a frame begins (MBView's drawing, GL thread): each view's new picture, if any, latched and drawn into its
     * texture, for the frame to draw it where it shows; retired SurfaceTextures and ImageReaders closed.
     */
    static boolean latch() {
        boolean changed = false;
        int gen = ++latchGen;
        for (RetiredSurface old; (old = doneWith.poll()) != null; ) {
            changed = true;
            if (old.picture != null && old.picture.attached == old.texture) old.picture.detached();
            if (old.surface != null) old.surface.release();
            old.texture.release();
        }
        java.util.ArrayList<RetiredReader> keepReaders = null;
        for (RetiredReader old; (old = doneReaders.poll()) != null; ) {
            Picture pic = old.picture;
            boolean keepForFrame = !old.discard
                    && pic != null
                    && !pic.suppressed
                    && !pic.dropped
                    && views.containsKey(pic.id)
                    && old.slot.seq >= pic.shownSeq
                    && old.slot.arrived.get() != old.slot.latched;
            if (keepForFrame) {
                Picture.ReaderSlot replaced = pic.offerRetiredReady(old.slot);
                if (replaced != null) {
                    replaced.reader.setOnImageAvailableListener(null, null);
                    if (pic.pendingSlot == replaced && !pic.releasePending(true, true, gen)) {
                        if (keepReaders == null) keepReaders = new java.util.ArrayList<>();
                        keepReaders.add(new RetiredReader(replaced, pic, true));
                        continue;
                    }
                    changed = true;
                    replaced.reader.close();
                }
                continue;
            }
            old.slot.reader.setOnImageAvailableListener(null, null);
            if (pic != null && pic.pendingSlot == old.slot) {
                if (!pic.releasePending(true, true, gen)) {
                    if (keepReaders == null) keepReaders = new java.util.ArrayList<>();
                    keepReaders.add(new RetiredReader(old.slot, pic, true));
                    continue;
                }
            }
            changed = true;
            old.slot.reader.close();
        }
        if (keepReaders != null) doneReaders.addAll(keepReaders);
        for (NView v : views.values()) {
            Picture p = v.picture;
            if (p != null) changed |= p.latch();
        }
        return changed;
    }

    /**
     * A new GL context (android_host.c images_lost, GL thread): each picture made anew in it, its producer drawing on
     * the new one (a page's frame drawn again; a video's player put on it).
     */
    static void lost() {
        // (the copy into a picture's texture made anew too: Streams' own, there may be no stream to say so)
        Streams.blitLost();
        Picture.readerBlitLost();
        for (NView v : views.values()) {
            Picture p = v.picture;
            if (p == null || v.closed) continue;
            if (v instanceof CameraView) {
                CameraView camera = (CameraView) v;
                Picture.CameraSurface old = camera.previewSurface();
                p.contextLost();
                p.invalidCameraSurface = old;
                Host.main.post(() -> camera.previewContextLost(old));
                continue;
            }
            if (p.imageReader) {
                // ImageReader is independent of the GL context: drop GL handles and redraw into the existing surface.
                p.contextLost();
                Host.main.post(() -> {
                    if (!v.closed) v.pictureAnew();
                    Host.requestFrame();
                });
                continue;
            }
            SurfaceTexture oldSt = p.st;
            Surface oldSurface = p.surface;
            // (what it had of the old context gone with it: its textures, its SurfaceTexture's attachment)
            p.contextLost();
            p.make();
            Host.main.post(() -> {
                if (!v.closed) v.pictureAnew();
                oldSurface.release();
                doneWith.add(new RetiredSurface(oldSt, null, null));
                Host.requestFrame();
            });
        }
    }

    /**
     * What a view shows, drawn by the canvas where the app paints the view (its instance of kind 9, whose image is
     * MB_VIEW_TEX + its id), in the frame with what is around it. TouchFrame-backed views (Page, Site, Browser) draw
     * onto an {@link ImageReader} surface whose {@link HardwareBuffer} is imported via EGLImage and blitted into a
     * plain texture preserving premultiplied RGBA alpha (falling back to {@link Image.Plane} upload when unavailable).
     * Video and CameraView draw on a {@link SurfaceTexture} of the app's GL context and blit via
     * {@code Streams.blitFrame}. The canvas is asked only to draw its last frame again with the new picture
     * ({@link MBView#pictureFrame}), not the app for a frame of its own.
     */
    static final class Picture {
        static final int IMAGE_READER_MAX_IMAGES = 3;
        static final long IMAGE_READER_GPU_USAGE =
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT;
        static final long IMAGE_READER_CPU_USAGE =
                HardwareBuffer.USAGE_CPU_READ_OFTEN | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
                        | HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE;
        static final int IMPORT_BLIT_EGL = 0;
        static final int IMPORT_TRY_PLANES = 1;
        static final int IMPORT_TRY_PLANES_SWITCH_CPU = 2;
        static final int FENCE_RELEASED = 0;
        static final int FENCE_PENDING = 1;
        static final int FENCE_FINISH_RELEASE = 2;
        // Mirrors GLES30 sync wait status values so pure-JVM unit tests do not touch android.jar stubs.
        static final int GL_ALREADY_SIGNALED_VAL = 0x911a;
        static final int GL_TIMEOUT_EXPIRED_VAL = 0x911b;
        static final int GL_CONDITION_SATISFIED_VAL = 0x911c;
        static final int GL_WAIT_FAILED_VAL = 0x911d;
        // Preserves premultiplied RGBA alpha so EGLImage and CPU Image.Plane paths share one alpha contract.
        static final String READER_BLIT_FS = "#version 300 es\n"
                + "#extension GL_OES_EGL_image_external_essl3 : require\n"
                + "precision mediump float;\n"
                + "precision highp int;\n"
                + "uniform samplerExternalOES u_t;\n"
                + "in vec2 v_uv;\n"
                + "out vec4 o;\n"
                + "void main() { o = texture(u_t, v_uv); }\n";

        static boolean usesImageReader(int kind) {
            return kind == 2 || kind == 3 || kind == 5;
        }

        static boolean usesImageReader(int kind, int sdkInt) {
            return sdkInt >= 29 && usesImageReader(kind);
        }

        static boolean shouldUseCpuReader(int sdkInt, boolean cpuFallback) {
            return sdkInt < 29 || cpuFallback;
        }

        static boolean canUseHardwareBuffer(int sdkInt, boolean cpuFallback, boolean slotCpu) {
            return sdkInt >= 28 && !cpuFallback && !slotCpu;
        }

        static final int GPU_IMPORT_FAIL_LIMIT = 3;

        static boolean shouldRebuildForCpu(boolean uploaded, boolean slotCpu, boolean cpuFallback) {
            return !uploaded && !slotCpu && !cpuFallback;
        }

        static boolean shouldRebuildForCpu(boolean uploaded, boolean slotCpu, boolean cpuFallback,
                                             boolean transientZero, int failCount) {
            if (uploaded || slotCpu || cpuFallback) return false;
            return !transientZero || failCount >= GPU_IMPORT_FAIL_LIMIT;
        }

        static int classifyFenceStatus(int status) {
            if (status == GL_ALREADY_SIGNALED_VAL || status == GL_CONDITION_SATISFIED_VAL) return FENCE_RELEASED;
            if (status == GL_TIMEOUT_EXPIRED_VAL) return FENCE_PENDING;
            return FENCE_FINISH_RELEASE;
        }

        static boolean canOperateGlHandle(int recordedCtx, int currentCtx) {
            return recordedCtx >= 0 && recordedCtx == currentCtx;
        }

        static boolean canPublishFrame(boolean dropped, boolean suppressed, boolean sameSlot) {
            return !dropped && !suppressed && sameSlot;
        }

        static boolean canEmitViewDrawn(boolean dropped, boolean suppressed, boolean viewClosed, boolean browserRefused) {
            return !dropped && !suppressed && !viewClosed && !browserRefused;
        }

        static boolean isFramebufferComplete(int status, int complete) {
            return status == complete;
        }

        static boolean shouldSkipTouchDraw(NView v) {
            if (v == null || v.kind == 1 || v.kind == CameraView.KIND || v.closed || v.picture == null) {
                return true;
            }
            if (v instanceof Browser) {
                Browser b = (Browser) v;
                return b.web == null || b.refused != null;
            }
            return false;
        }

        static int resolveImportAction(boolean cpuFallback, boolean hasHb, long eglImage) {
            if (cpuFallback) return IMPORT_TRY_PLANES;
            if (!hasHb) return IMPORT_TRY_PLANES;
            if (eglImage == -1L) return IMPORT_TRY_PLANES_SWITCH_CPU;
            if (eglImage == 0L) return IMPORT_TRY_PLANES;
            return IMPORT_BLIT_EGL;
        }

        /** Clamps a crop rectangle into [0, bufW] x [0, bufH], falling back to the full buffer when empty. */
        static void clampCrop(int[] out, int bufW, int bufH, int l, int t, int r, int b) {
            int cl = Math.max(0, Math.min(bufW, l));
            int ct = Math.max(0, Math.min(bufH, t));
            int cr = Math.max(0, Math.min(bufW, r));
            int cb = Math.max(0, Math.min(bufH, b));
            if (cr <= cl || cb <= ct) {
                cl = 0;
                ct = 0;
                cr = Math.max(0, bufW);
                cb = Math.max(0, bufH);
            }
            out[0] = cl;
            out[1] = ct;
            out[2] = cr;
            out[3] = cb;
        }

        /**
         * Fills column-major 4x4 matrix matching SurfaceTexture's GLConsumer flip-V convention for top-down
         * AHardwareBuffers: in the blit vertex shader (p.y = -1 writes texture row 0 / top, input t = 1.0),
         * maps input t = 1.0 to cropT / bufH (top row) and t = 0.0 to cropB / bufH (bottom row).
         */
        static void computeTransform(float[] m, int bufW, int bufH, int cropL, int cropT, int cropR, int cropB) {
            float sx = bufW > 0 ? (float) (cropR - cropL) / bufW : 1f;
            float ox = bufW > 0 ? (float) cropL / bufW : 0f;
            float sy = bufH > 0 ? (float) (cropT - cropB) / bufH : -1f;
            float oy = bufH > 0 ? (float) cropB / bufH : 1f;
            m[0] = sx;  m[4] = 0f; m[8] = 0f;  m[12] = ox;
            m[1] = 0f;  m[5] = sy; m[9] = 0f;  m[13] = oy;
            m[2] = 0f;  m[6] = 0f; m[10] = 1f; m[14] = 0f;
            m[3] = 0f;  m[7] = 0f; m[11] = 0f; m[15] = 1f;
        }

        /** Packs strided RGBA_8888 Image.Plane rows for crop [cropL, cropT, cropL+cw, cropT+ch) into a tight direct staging buffer. */
        static java.nio.ByteBuffer packPlaneRgba(java.nio.ByteBuffer src, int rowStride, int pixelStride,
                                                 int cropL, int cropT, int cw, int ch) {
            return packPlaneRgba(src, rowStride, pixelStride, cropL, cropT, cw, ch, null);
        }

        static java.nio.ByteBuffer packPlaneRgba(java.nio.ByteBuffer src, int rowStride, int pixelStride,
                                                 int cropL, int cropT, int cw, int ch, java.nio.ByteBuffer reuse) {
            if (src == null || rowStride <= 0 || pixelStride <= 0 || cw <= 0 || ch <= 0) return null;
            long needLong = (long) cw * ch * 4L;
            if (needLong <= 0 || needLong > Integer.MAX_VALUE) return null;
            long start = (long) cropT * rowStride + (long) cropL * pixelStride;
            long last = start + (long) (ch - 1) * rowStride + (long) (cw - 1) * pixelStride + 4L;
            if (start < 0 || last > src.capacity()) return null;
            int need = (int) needLong;
            java.nio.ByteBuffer dst = (reuse != null && reuse.isDirect() && reuse.capacity() >= need)
                    ? reuse : java.nio.ByteBuffer.allocateDirect(need);
            dst.clear();
            java.nio.ByteBuffer in = src.duplicate();
            in.clear();
            if (pixelStride == 4) {
                if (rowStride == cw * 4) {
                    in.limit((int) (start + needLong));
                    in.position((int) start);
                    dst.put(in);
                } else {
                    byte[] row = new byte[cw * 4];
                    for (int y = 0; y < ch; y++) {
                        in.limit((int) (start + (long) y * rowStride + cw * 4L));
                        in.position((int) (start + (long) y * rowStride));
                        in.get(row, 0, cw * 4);
                        dst.put(row, 0, cw * 4);
                    }
                }
            } else {
                for (int y = 0; y < ch; y++) {
                    int rowOff = (int) (start + (long) y * rowStride);
                    for (int x = 0; x < cw; x++) {
                        int p = rowOff + x * pixelStride;
                        dst.put(in.get(p));
                        dst.put(in.get(p + 1));
                        dst.put(in.get(p + 2));
                        dst.put(in.get(p + 3));
                    }
                }
            }
            dst.flip();
            return dst;
        }

        static final class ReaderSlot {
            final ImageReader reader;
            final Surface surface;
            final int w, h;
            final boolean cpu;
            volatile long seq;
            final AtomicInteger arrived = new AtomicInteger();
            int latched; // GL thread only

            ReaderSlot(ImageReader reader, int w, int h, boolean cpu) {
                this.reader = reader;
                this.surface = reader.getSurface();
                this.w = w;
                this.h = h;
                this.cpu = cpu;
            }
        }

        private static int readerBlitProg, readerBlitMatrix, readerBlitFb;
        private static int readerBlitCtx = -1;

        static void readerBlitLost() {
            readerBlitProg = 0;
            readerBlitFb = 0;
            readerBlitCtx = -1;
        }

        private static int compileReaderShader(int type, String src) {
            int s = GLES30.glCreateShader(type);
            if (s == 0) return 0;
            GLES30.glShaderSource(s, src);
            GLES30.glCompileShader(s);
            int[] ok = {0};
            GLES30.glGetShaderiv(s, GLES30.GL_COMPILE_STATUS, ok, 0);
            if (ok[0] == 0) {
                Host.log("view: reader shader: " + GLES30.glGetShaderInfoLog(s));
                GLES30.glDeleteShader(s);
                return 0;
            }
            return s;
        }

        private static boolean ensureReaderBlitProgram(int curCtx) {
            if (readerBlitProg != 0 && canOperateGlHandle(readerBlitCtx, curCtx)) return true;
            readerBlitProg = 0;
            readerBlitFb = 0;
            readerBlitCtx = -1;
            String vs = "#version 300 es\n"
                    + "uniform mat4 u_m;\n"
                    + "out vec2 v_uv;\n"
                    + "void main() {\n"
                    + "  vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);\n"
                    + "  v_uv = (u_m * vec4(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5, 0.0, 1.0)).xy;\n"
                    + "  gl_Position = vec4(p, 0.0, 1.0);\n"
                    + "}\n";
            int vsh = compileReaderShader(GLES30.GL_VERTEX_SHADER, vs);
            int fsh = compileReaderShader(GLES30.GL_FRAGMENT_SHADER, READER_BLIT_FS);
            if (vsh == 0 || fsh == 0) {
                if (vsh != 0) GLES30.glDeleteShader(vsh);
                if (fsh != 0) GLES30.glDeleteShader(fsh);
                return false;
            }
            int p = GLES30.glCreateProgram();
            GLES30.glAttachShader(p, vsh);
            GLES30.glAttachShader(p, fsh);
            GLES30.glLinkProgram(p);
            GLES30.glDeleteShader(vsh);
            GLES30.glDeleteShader(fsh);
            int[] ok = {0};
            GLES30.glGetProgramiv(p, GLES30.GL_LINK_STATUS, ok, 0);
            if (ok[0] == 0) {
                Host.log("view: reader blit program: " + GLES30.glGetProgramInfoLog(p));
                GLES30.glDeleteProgram(p);
                return false;
            }
            int[] fb = {0};
            GLES30.glGenFramebuffers(1, fb, 0);
            if (fb[0] == 0) {
                GLES30.glDeleteProgram(p);
                return false;
            }
            readerBlitProg = p;
            readerBlitMatrix = GLES30.glGetUniformLocation(p, "u_m");
            readerBlitFb = fb[0];
            readerBlitCtx = curCtx;
            GLES30.glUseProgram(p);
            GLES30.glUniform1i(GLES30.glGetUniformLocation(p, "u_t"), 3);
            return true;
        }

        private static boolean blitExternal(int id, int ext, int tex, int w, int h, float[] m, int curCtx) {
            if (!ensureReaderBlitProgram(curCtx)) return false;
            GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, readerBlitFb);
            try {
                GLES30.glFramebufferTexture2D(GLES30.GL_FRAMEBUFFER, GLES30.GL_COLOR_ATTACHMENT0,
                        GLES30.GL_TEXTURE_2D, tex, 0);
                int fbStatus = GLES30.glCheckFramebufferStatus(GLES30.GL_FRAMEBUFFER);
                if (!isFramebufferComplete(fbStatus, GLES30.GL_FRAMEBUFFER_COMPLETE)) {
                    Host.log("view " + id + ": reader blit framebuffer incomplete: 0x" + Integer.toHexString(fbStatus));
                    return false;
                }
                GLES30.glViewport(0, 0, w, h);
                GLES30.glDisable(GLES30.GL_BLEND);
                GLES30.glDisable(GLES30.GL_SCISSOR_TEST);
                GLES30.glUseProgram(readerBlitProg);
                GLES30.glUniformMatrix4fv(readerBlitMatrix, 1, false, m, 0);
                GLES30.glActiveTexture(GLES30.GL_TEXTURE3);
                GLES30.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, ext);
                GLES30.glBindVertexArray(0);
                GLES30.glDrawArrays(GLES30.GL_TRIANGLES, 0, 3);
                return true;
            } finally {
                GLES30.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, 0);
                GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
                GLES30.glFramebufferTexture2D(GLES30.GL_FRAMEBUFFER, GLES30.GL_COLOR_ATTACHMENT0,
                        GLES30.GL_TEXTURE_2D, 0, 0);
                GLES30.glEnable(GLES30.GL_BLEND);
                GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0);
            }
        }

        final int id;
        final boolean imageReader;
        private final CameraView camera;
        private CameraPreview drawnPreview; // GL thread, the preview actually blitted into tex
        private CameraSurface invalidCameraSurface; // GL thread, output from the lost context

        static final class CameraSurface {
            final SurfaceTexture texture = new SurfaceTexture(false);
            final Surface surface = new Surface(texture);
            final CameraPreview.Frames frames = new CameraPreview.Frames();
        }
        /**
         * Its SurfaceTexture and the surface on it its producer draws on (made on the app's thread, detached from any
         * GL context: attached to the GL thread's as it is first latched; read on any).
         */
        volatile SurfaceTexture st;
        volatile Surface surface;
        volatile ReaderSlot readerSlot;
        volatile boolean cpuFallback;
        volatile boolean suppressed;
        // (GL thread) the SurfaceTexture attached to the context and the external texture it is attached to; the plain
        // texture drawn, and its size
        private final Object publishLock = new Object();
        private SurfaceTexture attached;
        private int ext, tex, texW, texH;
        private int extCtx = -1, texCtx = -1, pendingCtx = -1;
        private boolean boundTex;
        private Image pendingImage;
        private HardwareBuffer pendingHb;
        private ReaderSlot pendingSlot;
        private ReaderSlot retiredReady; // GL thread only: newest retired slot with an unlatched frame
        private long slotSeq; // guarded by publishLock
        private long shownSeq; // GL thread only: seq of the newest slot that supplied an image
        private int fenceTimedOutGen = -1; // GL thread only: avoids duplicate blocking waits in one latch()
        private long pendingFence;
        private java.nio.ByteBuffer planeScratch; // GL thread only: staging copy so GL never reads a locked Image.Plane buffer
        private int gpuImportFails; // GL thread only: consecutive transient importHardwareBuffer==0 failures with unreadable planes
        private final float[] transform = new float[16];
        private final int[] cropTmp = new int[4];
        /**
         * The frames its SurfaceTexture has said have come, and those of them latched (GL thread). A frame sent before
         * the one before it was latched takes its place unsaid (BufferQueue's onFrameReplaced): latched, the newest.
         */
        final AtomicInteger arrived = new AtomicInteger();
        private int latched;
        /** The size of the frames its producer sends (pixels): a page's frame's, a video's picture's. */
        volatile int w, h;
        /**
         * Once a frame of this time or after (its buffer's, System.nanoTime's clock) is latched, the canvas's frame
         * showing it said on the display (VIEWDRAWN; Long.MAX_VALUE: not asked); the time it was latched at.
         */
        volatile long sayAfter = Long.MAX_VALUE;
        /** The part of it (NView.partsShown) the frame said shows: 0, its first. */
        volatile int sayPart;
        private long stamp;
        /**
         * The part of its content each frame sent was (TouchFrame.draw), with when it was sent (System.nanoTime, before
         * its buffer's time), the oldest first; the part the frame latched last is (GL thread).
         */
        private final java.util.ArrayDeque<Sent> sent = new java.util.ArrayDeque<>();
        private float[] latchedPart = WHOLE;

        private static final class Sent {
            final long at;
            final float[] part;

            Sent(long at, float[] part) {
                this.at = at;
                this.part = part;
            }
        }

        Picture(int id, CameraView camera, boolean imageReader) {
            this.id = id;
            this.camera = camera;
            this.imageReader = imageReader;
        }

        ReaderSlot offerRetiredReady(ReaderSlot next) {
            ReaderSlot prev = retiredReady;
            if (prev == next) return null;
            if (prev != null && next.seq < prev.seq) return next;
            retiredReady = next;
            return prev;
        }

        /** Main thread: ensures an ImageReader matching (reqW, reqH) and fallback mode, retiring any previous one. */
        Surface ensureReader(int reqW, int reqH) {
            if (reqW <= 0 || reqH <= 0) return null;
            synchronized (publishLock) {
                if (suppressed || dropped) return null;
            }
            if (Build.VERSION.SDK_INT < 29) cpuFallback = true;
            boolean needCpu = shouldUseCpuReader(Build.VERSION.SDK_INT, cpuFallback);
            ReaderSlot cur = readerSlot;
            if (cur != null && cur.w == reqW && cur.h == reqH && cur.cpu == needCpu
                    && cur.surface != null && cur.surface.isValid()) {
                return cur.surface;
            }
            ImageReader made;
            long usage = needCpu ? IMAGE_READER_CPU_USAGE : IMAGE_READER_GPU_USAGE;
            try {
                if (Build.VERSION.SDK_INT >= 29) {
                    made = ImageReader.newInstance(reqW, reqH, PixelFormat.RGBA_8888, IMAGE_READER_MAX_IMAGES, usage);
                } else {
                    made = ImageReader.newInstance(reqW, reqH, PixelFormat.RGBA_8888, IMAGE_READER_MAX_IMAGES);
                    needCpu = true;
                    cpuFallback = true;
                }
            } catch (RuntimeException e) {
                Host.log("view " + id + ": ImageReader usage unsupported, using default: " + e);
                needCpu = true;
                cpuFallback = true;
                try {
                    made = ImageReader.newInstance(reqW, reqH, PixelFormat.RGBA_8888, IMAGE_READER_MAX_IMAGES);
                } catch (RuntimeException e2) {
                    Host.log("view " + id + ": ImageReader creation failed: " + e2);
                    return null;
                }
            }
            final ReaderSlot next = new ReaderSlot(made, reqW, reqH, needCpu);
            made.setOnImageAvailableListener(r -> {
                if (suppressed || dropped) return;
                next.arrived.incrementAndGet();
                latchAgain();
            }, Host.main);
            ReaderSlot old;
            synchronized (publishLock) {
                if (suppressed || dropped) {
                    made.setOnImageAvailableListener(null, null);
                    made.close();
                    return null;
                }
                old = readerSlot;
                next.seq = ++slotSeq;
                readerSlot = next;
                surface = next.surface;
            }
            if (old != null) retireReaderOnMain(old);
            return next.surface;
        }

        /** Main thread: releases producer Surface before handing ReaderSlot to GL for buffer drain and close. */
        private void retireReaderOnMain(ReaderSlot old) {
            if (old != null) {
                if (old.surface != null) old.surface.release();
                doneReaders.add(new RetiredReader(old, this));
            }
            latchAgain();
        }

        void armSayAfter(long at) {
            synchronized (publishLock) {
                if (!suppressed && !dropped) sayAfter = at;
            }
        }

        /** Permanent refusal suppression: detach reader slot, never bind a texture, and never emit VIEWDRAWN. */
        void suppress() {
            ReaderSlot old;
            synchronized (publishLock) {
                suppressed = true;
                sayAfter = Long.MAX_VALUE;
                old = readerSlot;
                readerSlot = null;
                if (imageReader) surface = null;
            }
            retireReaderOnMain(old);
        }

        /**
         * GL thread: releases the previously blitted HardwareBuffer-backed Image only once its fence signals
         * (or finishes on wait failure). Returns false when the GPU is still busy and the pending Image,
         * HardwareBuffer, sync handle, and owning ReaderSlot must be retained.
         */
        private boolean releasePending(boolean wait, boolean deleteSync) {
            return releasePending(wait, deleteSync, -1);
        }

        private boolean releasePending(boolean wait, boolean deleteSync, int gen) {
            if (pendingImage == null && pendingHb == null && pendingFence == 0) {
                pendingSlot = null;
                pendingCtx = -1;
                return true;
            }
            if (wait && gen >= 0 && fenceTimedOutGen == gen) {
                return false;
            }
            int curCtx = Native.imagesContext();
            boolean sameCtx = canOperateGlHandle(pendingCtx, curCtx);
            long fence = pendingFence;
            if (deleteSync && sameCtx && fence != 0) {
                int status = GLES30.glClientWaitSync(
                        fence, wait ? GLES30.GL_SYNC_FLUSH_COMMANDS_BIT : 0, wait ? 50_000_000L : 0L);
                int action = classifyFenceStatus(status);
                if (action == FENCE_PENDING) {
                    if (wait && gen >= 0) fenceTimedOutGen = gen;
                    latchAgain();
                    return false;
                }
                if (action == FENCE_FINISH_RELEASE) {
                    Host.log("view " + id + ": image fence wait failed (0x" + Integer.toHexString(status) + "), finishing");
                    GLES30.glFinish();
                }
                GLES30.glDeleteSync(fence);
            }
            pendingFence = 0;
            if (pendingHb != null) {
                pendingHb.close();
                pendingHb = null;
            }
            if (pendingImage != null) {
                try {
                    pendingImage.close();
                } catch (RuntimeException ignored) {
                }
                pendingImage = null;
            }
            pendingSlot = null;
            pendingCtx = -1;
            return true;
        }

        private void pollPending() {
            if (pendingImage == null) return;
            releasePending(false, true, -1);
        }

        private int uploadPlanes(Image img, int cropL, int cropT, int cw, int ch, int targetTex) {
            Image.Plane[] planes;
            try {
                planes = img.getPlanes();
            } catch (RuntimeException e) {
                Host.log("view " + id + ": Image planes unavailable: " + e);
                return 0;
            }
            if (planes == null || planes.length == 0) return 0;
            Image.Plane plane = planes[0];
            java.nio.ByteBuffer buf;
            int rowStride, pixelStride;
            try {
                buf = plane.getBuffer();
                rowStride = plane.getRowStride();
                pixelStride = plane.getPixelStride();
            } catch (RuntimeException e) {
                Host.log("view " + id + ": Image plane read failed: " + e);
                return 0;
            }
            if (buf == null || rowStride <= 0 || pixelStride <= 0) return 0;
            // Always stage into a reusable direct buffer: uploading directly from a locked gralloc
            // Image.Plane ByteBuffer hangs eglSwapBuffers on Android 16 software GLES drivers.
            planeScratch = packPlaneRgba(buf, rowStride, pixelStride, cropL, cropT, cw, ch, planeScratch);
            if (planeScratch == null) return 0;
            boolean created = false;
            try {
                if (targetTex == 0) {
                    targetTex = Streams.plain(0, cw, ch);
                    created = true;
                }
                GLES30.glActiveTexture(GLES30.GL_TEXTURE1);
                GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, targetTex);
                GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, 0, 0, cw, ch,
                        GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, planeScratch);
                return targetTex;
            } catch (RuntimeException e) {
                if (created && targetTex != 0) GLES30.glDeleteTextures(1, new int[] {targetTex}, 0);
                Host.log("view " + id + ": image upload: " + e);
                return 0;
            } finally {
                GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
            }
        }

        private void requestCpuReaderRebuild() {
            if (cpuFallback) return;
            cpuFallback = true;
            Host.main.post(() -> {
                NView v = views.get(id);
                if (v != null && !v.closed) v.pictureAnew();
            });
        }

        private boolean cleanupSuppressed(int curCtx) {
            boolean changed = false;
            if (!canOperateGlHandle(texCtx, curCtx)) {
                tex = 0;
                texW = texH = 0;
                texCtx = -1;
                boundTex = false;
            }
            if (!canOperateGlHandle(extCtx, curCtx)) {
                ext = 0;
                extCtx = -1;
            }
            if (boundTex && canOperateGlHandle(texCtx, curCtx)) {
                texture(id, 0);
                boundTex = false;
                changed = true;
            }
            if (pendingImage != null && !releasePending(true, true, latchGen)) {
                return changed;
            }
            if (retiredReady != null) {
                ReaderSlot rr = retiredReady;
                retiredReady = null;
                rr.reader.setOnImageAvailableListener(null, null);
                rr.reader.close();
                changed = true;
            }
            if (tex != 0 && canOperateGlHandle(texCtx, curCtx)) {
                GLES30.glDeleteTextures(1, new int[] {tex}, 0);
                changed = true;
            }
            tex = 0;
            texW = texH = 0;
            texCtx = -1;
            if (ext != 0 && canOperateGlHandle(extCtx, curCtx)) {
                GLES30.glDeleteTextures(1, new int[] {ext}, 0);
                changed = true;
            }
            ext = 0;
            extCtx = -1;
            planeScratch = null;
            return changed;
        }

        private boolean latchImageReader() {
            boolean changed = false;
            int curCtx = Native.imagesContext();
            if (tex != 0 && !canOperateGlHandle(texCtx, curCtx)) {
                tex = 0;
                texW = texH = 0;
                texCtx = -1;
                boundTex = false;
            }
            if (ext != 0 && !canOperateGlHandle(extCtx, curCtx)) {
                ext = 0;
                extCtx = -1;
            }
            ReaderSlot slot = readerSlot;
            boolean inactive;
            synchronized (publishLock) {
                // Only permanent refusal clears immediately; close() keeps the previous frame until drop()'s retire runs.
                inactive = suppressed;
                if (suppressed) sayAfter = Long.MAX_VALUE;
            }
            if (inactive) {
                changed |= cleanupSuppressed(curCtx);
                if (slot != null) {
                    int arrivedNow = slot.arrived.get();
                    if (arrivedNow != slot.latched) {
                        slot.latched = arrivedNow;
                        try {
                            Image discarded = slot.reader.acquireLatestImage();
                            if (discarded != null) discarded.close();
                        } catch (RuntimeException ignored) {
                        }
                    }
                }
                return changed;
            }
            if (fenceTimedOutGen != latchGen) pollPending();
            ReaderSlot retSlot = retiredReady;
            boolean fromRetired = false;
            ReaderSlot activeSlot = null;
            if (slot != null && slot.arrived.get() != slot.latched) {
                activeSlot = slot;
                if (retSlot != null) {
                    retiredReady = null;
                    doneReaders.add(new RetiredReader(retSlot, this, true));
                    retSlot = null;
                }
            } else if (retSlot != null && retSlot.seq >= shownSeq && retSlot.arrived.get() != retSlot.latched) {
                activeSlot = retSlot;
                fromRetired = true;
            } else if (retSlot != null) {
                retiredReady = null;
                doneReaders.add(new RetiredReader(retSlot, this, true));
                retSlot = null;
            }
            if (activeSlot != null) {
                int arrivedNow = activeSlot.arrived.get();
                if (pendingImage != null && !releasePending(true, true, latchGen)) {
                    return changed;
                }
                boolean postWaitSuppressed;
                boolean stillValidSlot;
                synchronized (publishLock) {
                    postWaitSuppressed = suppressed;
                    if (postWaitSuppressed) sayAfter = Long.MAX_VALUE;
                    stillValidSlot = fromRetired || readerSlot == activeSlot;
                }
                if (postWaitSuppressed) {
                    changed |= cleanupSuppressed(curCtx);
                    return changed;
                }
                if (!stillValidSlot) {
                    return changed;
                }
                Image img = null;
                try {
                    img = activeSlot.reader.acquireLatestImage();
                } catch (RuntimeException e) {
                    Host.log("view " + id + ": acquireLatestImage: " + e);
                }
                activeSlot.latched = arrivedNow;
                if (fromRetired) {
                    retiredReady = null;
                    doneReaders.add(new RetiredReader(activeSlot, this, true));
                }
                if (img != null) {
                    if (activeSlot.seq > shownSeq) shownSeq = activeSlot.seq;
                    HardwareBuffer hb = null;
                    boolean uploaded = false;
                    boolean blittedEgl = false;
                    int oldTex = tex;
                    int oldTexCtx = texCtx;
                    boolean reuseTex = false;
                    int targetTex = 0;
                    boolean createdTarget = false;
                    try {
                        int bufW = img.getWidth();
                        int bufH = img.getHeight();
                        Rect crop = img.getCropRect();
                        clampCrop(cropTmp, bufW, bufH, crop.left, crop.top, crop.right, crop.bottom);
                        int cropL = cropTmp[0], cropT = cropTmp[1];
                        int cw = cropTmp[2] - cropL, ch = cropTmp[3] - cropT;
                        if (cw > 0 && ch > 0) {
                            boolean preInactive;
                            boolean preValid;
                            synchronized (publishLock) {
                                preInactive = suppressed;
                                preValid = canPublishFrame(false, suppressed, fromRetired || readerSlot == activeSlot);
                            }
                            if (!preValid) {
                                if (preInactive) changed |= cleanupSuppressed(curCtx);
                            } else {
                                long imgStamp = img.getTimestamp();
                                reuseTex = oldTex != 0 && texW == cw && texH == ch && canOperateGlHandle(oldTexCtx, curCtx);
                                targetTex = reuseTex ? oldTex : 0;
                                boolean tryHb = canUseHardwareBuffer(Build.VERSION.SDK_INT, cpuFallback, activeSlot.cpu);
                                if (tryHb) {
                                    try {
                                        hb = img.getHardwareBuffer();
                                    } catch (RuntimeException e) {
                                        Host.log("view " + id + ": getHardwareBuffer: " + e);
                                    }
                                }
                                long eglImg = 0L;
                                if (tryHb && hb != null) {
                                    if (ext == 0 || !canOperateGlHandle(extCtx, curCtx)) {
                                        ext = Streams.external();
                                        extCtx = curCtx;
                                    }
                                    eglImg = importHardwareBuffer(hb, ext);
                                }
                                int action = resolveImportAction(!tryHb, hb != null, eglImg);
                                if (action == IMPORT_BLIT_EGL) {
                                    try {
                                        if (targetTex == 0) {
                                            targetTex = Streams.plain(0, cw, ch);
                                            createdTarget = true;
                                        }
                                        computeTransform(transform, bufW, bufH, cropL, cropT, cropTmp[2], cropTmp[3]);
                                        uploaded = blitExternal(id, ext, targetTex, cw, ch, transform, curCtx);
                                        blittedEgl = uploaded;
                                    } finally {
                                        GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
                                        destroyEglImage(eglImg);
                                    }
                                    if (blittedEgl) {
                                        gpuImportFails = 0;
                                        long fence = GLES30.glFenceSync(GLES30.GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                                        GLES30.glFlush();
                                        if (fence != 0) {
                                            pendingImage = img;
                                            pendingHb = hb;
                                            pendingSlot = activeSlot;
                                            pendingFence = fence;
                                            pendingCtx = curCtx;
                                            img = null;
                                            hb = null;
                                        } else {
                                            GLES30.glFinish();
                                        }
                                    }
                                }
                                if (!uploaded) {
                                    boolean transientZero = action == IMPORT_TRY_PLANES && eglImg == 0L && tryHb && hb != null;
                                    if (action == IMPORT_TRY_PLANES_SWITCH_CPU) {
                                        if (!activeSlot.cpu) requestCpuReaderRebuild();
                                        else cpuFallback = true;
                                    }
                                    int planeTex = uploadPlanes(img, cropL, cropT, cw, ch, targetTex);
                                    if (planeTex != 0) {
                                        if (planeTex != targetTex) createdTarget = true;
                                        targetTex = planeTex;
                                        uploaded = true;
                                        if (transientZero) gpuImportFails = 0;
                                    }
                                    if (!uploaded && transientZero) gpuImportFails++;
                                    if (shouldRebuildForCpu(uploaded, activeSlot.cpu, cpuFallback,
                                            transientZero, gpuImportFails)) {
                                        requestCpuReaderRebuild();
                                    }
                                }
                                if (uploaded) {
                                    boolean postInactive;
                                    boolean published = false;
                                    boolean sameSizeMutated = reuseTex && !createdTarget && targetTex == oldTex;
                                    synchronized (publishLock) {
                                        postInactive = suppressed;
                                        if (canPublishFrame(false, suppressed,
                                                fromRetired || readerSlot == activeSlot || sameSizeMutated)) {
                                            tex = targetTex;
                                            texCtx = curCtx;
                                            texW = cw;
                                            texH = ch;
                                            stamp = imgStamp;
                                            texture(id, tex);
                                            boundTex = true;
                                            float[] part = partAt(stamp);
                                            part(id, part[0], part[1]);
                                            changed = true;
                                            published = true;
                                        }
                                    }
                                    if (published && createdTarget && oldTex != 0 && oldTex != targetTex
                                            && canOperateGlHandle(oldTexCtx, curCtx)) {
                                        GLES30.glDeleteTextures(1, new int[] {oldTex}, 0);
                                    }
                                    if (!published && createdTarget && targetTex != 0) {
                                        GLES30.glDeleteTextures(1, new int[] {targetTex}, 0);
                                    }
                                    if (postInactive) changed |= cleanupSuppressed(curCtx);
                                } else if (createdTarget && targetTex != 0) {
                                    GLES30.glDeleteTextures(1, new int[] {targetTex}, 0);
                                }
                            }
                        }
                    } catch (RuntimeException e) {
                        if (createdTarget && targetTex != 0) {
                            GLES30.glDeleteTextures(1, new int[] {targetTex}, 0);
                        }
                        Host.log("view " + id + ": image latch: " + e);
                    } finally {
                        if (hb != null) hb.close();
                        if (img != null) {
                            try {
                                img.close();
                            } catch (RuntimeException ignored) {
                            }
                        }
                    }
                }
            }
            maybeSayDrawn();
            return changed;
        }

        private boolean canEmitDrawn() {
            boolean inactive;
            synchronized (publishLock) {
                inactive = suppressed || dropped;
            }
            if (inactive) return false;
            NView v = views.get(id);
            boolean viewClosed = v != null && v.picture == this && v.closed;
            boolean browserRefused = v != null && v.picture == this && v instanceof Browser && ((Browser) v).refused != null;
            return canEmitViewDrawn(false, false, viewClosed, browserRefused);
        }

        private void maybeSayDrawn() {
            if (!canEmitDrawn()) return;
            long say;
            int n;
            synchronized (publishLock) {
                say = sayAfter;
                if (suppressed || dropped || say == Long.MAX_VALUE || tex == 0
                        || (camera != null && drawnPreview == null) || stamp < say) {
                    return;
                }
                sayAfter = Long.MAX_VALUE;
                n = sayPart;
            }
            String said = "VIEWDRAWN " + id + (n > 0 ? " part " + n : "");
            // drawn as this frame, swapped as it ends, taken by the compositor at the next vsync, shown by the one
            // after (MBView's SHOT)
            Host.main.post(() -> {
                if (!canEmitDrawn()) return;
                Choreographer.getInstance().postFrameCallback(f -> {
                    if (!canEmitDrawn()) return;
                    Choreographer.getInstance().postFrameCallback(g -> {
                        if (canEmitDrawn()) Host.log(said);
                    });
                });
            });
        }

        /** A frame sent now (`at`), the part `part` of its content (main thread, as it is drawn). */
        void drawn(long at, float[] part) {
            synchronized (sent) {
                sent.addLast(new Sent(at, part));
                while (sent.size() > 16) sent.removeFirst();
            }
        }

        /**
         * The part of its content the frame latched is, by its buffer's time (GL thread): the last sent by then, as the
         * one sent after it may be sent before it is latched.
         */
        private float[] partAt(long stamp) {
            synchronized (sent) {
                while (!sent.isEmpty() && sent.peekFirst().at <= stamp) latchedPart = sent.removeFirst().part;
            }
            return latchedPart;
        }

        /**
         * Its SurfaceTexture made (anew), detached (the app's thread as the view opens; the GL thread's as its context
         * is new): attached to the context as it is first latched (latch).
         */
        void make() {
            SurfaceTexture t = new SurfaceTexture(false);
            arrived.set(0);
            latched = 0;
            // (said on the main thread; one from a SurfaceTexture let go is not this one's)
            t.setOnFrameAvailableListener(x -> {
                if (st != t || suppressed || dropped) return;
                arrived.incrementAndGet();
                MBView m = Host.view;
                if (m != null) m.pictureFrame();
            }, Host.main);
            st = t;
            surface = new Surface(t);
        }

        /** One producer per Camera2 opening, with its own buffer queue and first-frame notification. */
        CameraSurface makeCameraSurface() {
            CameraSurface output = new CameraSurface();
            output.texture.setOnFrameAvailableListener(texture -> {
                if (!camera.previewArrived(output)) return;
                MBView m = Host.view;
                if (m != null) m.pictureFrame();
            }, Host.main);
            return output;
        }

        /** Camera2 closed this output. Release both ends on GL, after any latch already in progress. */
        void retireCameraSurface(CameraSurface output) {
            output.texture.setOnFrameAvailableListener(null);
            doneWith.add(new RetiredSurface(output.texture, this, output.surface));
            Host.requestFrame();
        }

        /** A new GL context (GL thread): its textures, and its SurfaceTexture's attachment, gone with the old. */
        void contextLost() {
            if (imageReader) releasePending(false, false);
            if (tex != 0 || boundTex) texture(id, 0);
            tex = 0;
            texW = texH = 0;
            texCtx = -1;
            boundTex = false;
            drawnPreview = null;
            attached = null;
            ext = 0;
            extCtx = -1;
            planeScratch = null;
            gpuImportFails = 0;
        }

        /** The SurfaceTexture attached let go (GL thread): its external texture with it. */
        void detached() {
            if (drawnPreview != null) texture(id, 0);
            if (ext != 0) GLES30.glDeleteTextures(1, new int[] {ext}, 0);
            ext = 0;
            attached = null;
            drawnPreview = null;
        }

        /** Its frames come since the last latched, the last of them drawn into its texture (GL thread). */
        boolean latch() {
            if (imageReader) return latchImageReader();
            boolean changed = false;
            if (suppressed) {
                if (boundTex || tex != 0) {
                    texture(id, 0);
                    boundTex = false;
                    changed = true;
                }
                if (tex != 0) {
                    GLES30.glDeleteTextures(1, new int[] {tex}, 0);
                    tex = 0;
                    texW = texH = 0;
                }
                if (attached != null) detached();
                return changed;
            }
            CameraSurface output = camera == null ? null : camera.previewSurface();
            if (output != null && output != invalidCameraSurface) invalidCameraSurface = null;
            CameraPreview preview = output != null && output != invalidCameraSurface ? camera.preview : null;
            SurfaceTexture t = camera == null ? st : preview == null ? null : output.texture;
            int pending = camera == null ? arrived.get() - latched
                    : preview == null ? 0 : preview.pendingFrames(output.frames);
            if (drawnPreview != null && drawnPreview != preview) {
                texture(id, 0);
                drawnPreview = null;
                changed = true;
            }
            int pw = preview == null ? w : preview.width;
            int ph = preview == null ? h : preview.height;
            if (t != null && t != attached && !dropped) {
                // (attached to this context as it is first latched: made detached, on the app's thread)
                if (attached != null) detached();
                if (ext == 0) ext = Streams.external();
                try {
                    t.attachToGLContext(ext);
                    attached = t;
                } catch (RuntimeException e) {
                    Host.log("view " + id + ": attachToGLContext: " + e);
                    return false;
                }
            }
            if (!dropped && t != null && t == attached && pending > 0 && pw > 0 && ph > 0) {
                boolean got = true;
                for (int i = 0; i < pending; i++) {
                    try {
                        t.updateTexImage();
                    } catch (RuntimeException e) {
                        // (the picture stays as it was)
                        Host.log("view " + id + ": updateTexImage: " + e);
                        got = false;
                        break;
                    }
                }
                if (camera == null) latched += pending;
                else output.frames.consume(pending);
                if (got) {
                    stamp = t.getTimestamp();
                    if (tex == 0 || texW != pw || texH != ph) {
                        tex = Streams.plain(tex, pw, ph);
                        texW = pw;
                        texH = ph;
                    }
                    Streams.blitFrame(t, ext, tex, pw, ph, preview == null ? -1 : preview.rotation);
                    if (camera == null || (camera.previewSurface() == output && camera.preview == preview && !dropped)) {
                        drawnPreview = preview;
                        texture(id, tex);
                        boundTex = true;
                    } else {
                        drawnPreview = null;
                        texture(id, 0);
                        boundTex = false;
                    }
                    float[] part = partAt(stamp);
                    part(id, part[0], part[1]);
                    changed = true;
                }
            }
            maybeSayDrawn();
            return changed;
        }

        /** Whether the view closed (dropped): its picture no longer latched. */
        private volatile boolean dropped;

        /**
         * The view closed (the app's thread): no frame draws it from now on (said on the GL thread once a frame made
         * after this is on the screen, the frame kept till then drawing it as it was: MBView.toRetire), its plain
         * texture let go of there.
         */
        void drop() {
            synchronized (publishLock) {
                dropped = true;
            }
            final Runnable[] holder = new Runnable[1];
            holder[0] = () -> {
                if (imageReader) {
                    int curCtx = Native.imagesContext();
                    if (boundTex && canOperateGlHandle(texCtx, curCtx)) {
                        texture(id, 0);
                        boundTex = false;
                    }
                    if (pendingImage != null && !releasePending(true, true)) {
                        MBView.toRetire(holder[0]);
                        Host.requestFrame();
                        return;
                    }
                    if (retiredReady != null) {
                        ReaderSlot rr = retiredReady;
                        retiredReady = null;
                        rr.reader.setOnImageAvailableListener(null, null);
                        rr.reader.close();
                    }
                    if (canOperateGlHandle(texCtx, curCtx)) {
                        texture(id, 0);
                        if (tex != 0) GLES30.glDeleteTextures(1, new int[] {tex}, 0);
                    }
                    boundTex = false;
                    tex = 0;
                    texW = texH = 0;
                    texCtx = -1;
                    part(id, 0, 1);
                    if (ext != 0 && canOperateGlHandle(extCtx, curCtx)) {
                        GLES30.glDeleteTextures(1, new int[] {ext}, 0);
                    }
                    ext = 0;
                    extCtx = -1;
                    planeScratch = null;
                    drawnPreview = null;
                    return;
                }
                texture(id, 0);
                boundTex = false;
                part(id, 0, 1);
                if (tex != 0) GLES30.glDeleteTextures(1, new int[] {tex}, 0);
                tex = 0;
                drawnPreview = null;
            };
            MBView.toRetire(holder[0]);
        }

        /** Its producer stopped (main thread): its surface let go of, its SurfaceTexture or ImageReader on the GL thread. */
        void letGo() {
            if (imageReader) {
                ReaderSlot old;
                synchronized (publishLock) {
                    old = readerSlot;
                    readerSlot = null;
                    surface = null;
                }
                retireReaderOnMain(old);
                return;
            }
            Surface s = surface;
            SurfaceTexture t = st;
            st = null;
            surface = null;
            if (s != null) s.release();
            if (t != null) doneWith.add(new RetiredSurface(t, this, null));
            Host.requestFrame();
        }

        Bitmap readPreview(CameraPreview requested) {
            if (dropped || !requested.canRead(camera.preview, drawnPreview)) return null;
            return read();
        }

        /**
         * What it shows now, its texture's pixels, its top row first (GL thread); null when it has shown nothing.
         */
        Bitmap read() {
            if (tex == 0 || texW <= 0 || texH <= 0) return null;
            int[] fb = {0};
            GLES30.glGenFramebuffers(1, fb, 0);
            GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, fb[0]);
            GLES30.glFramebufferTexture2D(GLES30.GL_FRAMEBUFFER, GLES30.GL_COLOR_ATTACHMENT0, GLES30.GL_TEXTURE_2D, tex, 0);
            java.nio.ByteBuffer px = java.nio.ByteBuffer.allocateDirect(texW * texH * 4).order(java.nio.ByteOrder.nativeOrder());
            GLES30.glReadPixels(0, 0, texW, texH, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, px);
            GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0);
            GLES30.glDeleteFramebuffers(1, fb, 0);
            Bitmap b = Bitmap.createBitmap(texW, texH, Bitmap.Config.ARGB_8888);
            px.rewind();
            b.copyPixelsFromBuffer(px);
            return b;
        }
    }

    static void control(int id, int op, double value) {
        NView v = views.get(id);
        if (v instanceof CameraView) {
            CameraView camera = (CameraView) v;
            if (op == CameraView.SWITCH) {
                camera.switchFacing(value > 0);
                return;
            }
            if (op == CameraView.REQUEST_LUMA) {
                camera.requestLuma(value);
                return;
            }
        }
        if (v != null) Host.main.post(() -> {
            if (!v.closed) v.control(op, value);
        });
    }

    static int info(int id, double[] out) {
        NView v = views.get(id);
        if (v == null) {
            if (!StreamLayer.has(id)) return -1;
            java.util.Arrays.fill(out, 0);
            return 1;
        }
        out[0] = v.duration;
        out[1] = v.position;
        out[2] = v.playing;
        if (v instanceof Video) {
            // buffering for the app only while it is to play and the player's reader waits on the app's bytes (Apple's
            // waiting to play): paused, a seek waiting on them (each move of a finger along the timeline) is no wait to
            // say; else it plays on, as asked
            Video vid = (Video) v;
            boolean waits = vid.bytesWaited.get() > 0;
            v.buffering = vid.exoBuffering && waits && vid.playWhenReady ? 1 : 0;
            if (vid.exoBuffering && !waits && vid.playWhenReady) out[2] = 1;
        }
        out[3] = v.nw;
        out[4] = v.nh;
        out[5] = v.bytes;
        out[6] = v.framed;
        out[7] = v.buffering;
        out[8] = v.buffered;
        out[9] = v.ended;
        return v instanceof CameraView ? ((CameraView) v).cameraInfo(out) : v.state;
    }

    /**
     * A video's frames' times (`what` 1: ms, comma between; null not read yet) or how its grab stands (2: "0".."2",
     * "-1"); a page's (or a site's) grab, the same.
     */
    static String text(int id, int what) {
        NView v = views.get(id);
        if (v instanceof Video) {
            Video vid = (Video) v;
            return what == 1 ? vid.frames : Integer.toString(vid.grab.state());
        }
        if (v != null && v.kind != 1 && what == 2) return Integer.toString(v.grab.state());
        return null;
    }

    /** A video's frame grabbed (PNG), or a page's, taken once. */
    static byte[] still(int id) {
        NView v = views.get(id);
        if (v == null) return new byte[0];
        return v.grab.takeStill();
    }

    /** A tightly packed Y8 frame, taken once by JNI. */
    static CameraLuma.Frame luma(int id) {
        NView v = views.get(id);
        return v instanceof CameraView ? ((CameraView) v).luma.take() : null;
    }

    /**
     * What the app tells a view beyond its controls (host_native.mbt view_tell): 1 a script for its page, 2 who takes
     * a finger on it ("MODE SLOP", the slop in points), 3 a site's settings (JSON: head_wait_ms, backlog), 4 where the
     * app draws what takes a press over it ("X0 Y0 X1 Y1 …", points from the canvas's top left; "" none), 6 how a
     * video's reads are read past the app (Direct), 8 a browser's background (0xRRGGBBAA in digits), 9 a browser's find
     * in its page ("f" or "b" then what to find, "" its end).
     */
    static void tell(int id, int what, String text) {
        NView v = views.get(id);
        if (what == 17) {
            int[] req = BrowserSnapshotState.parseRequest(text);
            if (req != null) {
                int reqId = req[0], maxDim = req[1];
                if (v instanceof Browser) {
                    Browser b = (Browser) v;
                    Host.main.post(() -> b.takeSnapshot(reqId, maxDim));
                } else {
                    Native.postWithData("system", BrowserSnapshotState.resultJson(reqId, false), null);
                    Host.requestFrame();
                }
            }
            return;
        }
        if (v == null) {
            // (a stream's layer raised over the others: StreamLayer)
            if (what == 5) StreamLayer.raise(id);
            return;
        }
        if (what == 5) {
            // raised over the others (the app paints it after them): what takes a touch where they meet
            Host.main.post(() -> {
                if (v.closed) return;
                zOrder.remove(v);
                zOrder.add(v);
                if (v.clip != null && v.clip.getParent() != null) v.clip.bringToFront();
            });
        } else if (what == 1) {
            // (a browser's page not bridged or an unbridged site runs nothing of the app's)
            if ((v instanceof Browser && !((Browser) v).bridged()) || v.unbridged) Host.log("view " + id + ": refused a script");
            else v.script(text);
        } else if (what == 2) {
            if (text == null) return;
            String[] p = text.split(" ");
            if (p.length == 0 || p[0].isEmpty()) return;
            String mode = p[0];
            float slop;
            try {
                slop = p.length > 1 ? Float.parseFloat(p[1]) : 0f;
            } catch (NumberFormatException e) {
                slop = 0f;
            }
            if (!Float.isFinite(slop) || slop < 0f) slop = 0f;
            float slopPt = slop;
            float d = frameDensity(v);
            Host.main.post(() -> {
                if (v.closed) return;
                v.touchMode = mode;
                v.touchSlopPt = slopPt;
                applyTouch(v, (v.touchDensityExplicit && v.touchDensity > 0f) ? v.touchDensity : d, false);
                if (v.clip != null && "through".equals(mode) && v instanceof Browser) ((Browser) v).cancelScrollDrag();
            });
        } else if (what == 4) {
            String[] p = (text == null || text.isEmpty()) ? new String[0] : text.split(" ");
            float[] covers = new float[p.length - p.length % 4];
            try {
                for (int j = 0; j < covers.length; j++) {
                    float val = Float.parseFloat(p[j]);
                    if (!Float.isFinite(val)) {
                        covers = new float[0];
                        break;
                    }
                    covers[j] = val;
                }
            } catch (NumberFormatException e) {
                covers = new float[0];
            }
            float[] coversPt = covers;
            float d = frameDensity(v);
            Host.main.post(() -> {
                if (v.closed) return;
                v.coversPt = coversPt;
                applyTouch(v, (v.touchDensityExplicit && v.touchDensity > 0f) ? v.touchDensity : d, false);
            });
        } else if (what == 8 && v instanceof Browser) {
            // a browser's background from now on (0xRRGGBBAA in digits, as its settings' `bg`)
            long rgba = BrowserSettings.colour(new BrowserSettings.Num(text == null ? "" : text));
            if (rgba >= 0) {
                Browser b = (Browser) v;
                Host.main.post(() -> b.background(BrowserSettings.argb(rgba)));
            }
        } else if (what == 9 && v instanceof Browser) {
            // a browser's find in its page ("f" or "b" then what to find; "" its end): the WebView's own find, nothing
            // run in the page
            Browser b = (Browser) v;
            String t = text == null ? "" : text;
            Host.main.post(() -> b.find(t));
        } else if (what == 6 && v instanceof Video) {
            // its reads from now on read by the host's own reader, where the app has one (Direct)
            if (direct != null && !text.isEmpty()) ((Video) v).direct = text;
        } else if (what == 12 && v instanceof Browser) {
            Browser browser = (Browser) v;
            BrowserSettings.DialogAnswer answer = BrowserSettings.parseDialogAnswer(text);
            if (answer != null) Host.main.post(() -> browser.answerDialog(answer));
        } else if (what == 10 && (v instanceof Browser || v instanceof Site)) {
            int[] ans = BrowserSettings.parseMediaAnswer(text);
            if (ans != null) {
                NView br = v;
                int ask = ans[0];
                boolean grant = ans[1] == 1;
                Host.main.post(() -> br.answerMedia(ask, grant));
            }
        } else if (what == 3 && v instanceof Site) {
            try {
                org.json.JSONObject o = new org.json.JSONObject(text);
                Site st = (Site) v;
                st.headWaitMs = o.optLong("head_wait_ms", st.headWaitMs);
                st.backlog = o.optLong("backlog", st.backlog);
            } catch (org.json.JSONException e) {
                Host.log("view " + id + ": settings unread: " + e);
            }
        }
    }

    /** The next read a video asks of the app (its id, its offset and length in `out`), one it let go of (minus its id), or 0. */
    static int readNext(int id, double[] out) {
        NView v = views.get(id);
        if (!(v instanceof Video)) return 0;
        Video vid = (Video) v;
        Integer gone = vid.lettingGo.poll();
        if (gone != null) return -gone;
        Read r = vid.asked.poll();
        if (r == null) return 0;
        out[0] = r.offset;
        out[1] = r.length;
        return r.id;
    }

    /** Read `req`'s next bytes (after those it was given before), as the app has them; `more` while more of it comes. */
    static void readAnswer(int id, int req, byte[] data, double total, boolean more) {
        NView v = views.get(id);
        if (!(v instanceof Video)) return;
        Video vid = (Video) v;
        Read r = vid.waiting.get(req);
        if (r == null) return;
        answered(vid, r, data, total, more);
    }

    /**
     * How a video's reads are read by the host itself, past the app and its (GL) thread, where its app has a reader
     * of its own and told the view how (view_tell 6): set once by the app's Java via {@link #setDirect(Direct)}.
     */
    public interface Direct {
        /**
         * `length` bytes from `offset` of what `how` names read, each piece handed to `to` as it comes (on any
         * thread), as the app answers a read (readAnswer); what stops it, or null where it cannot be read so (read
         * through the app then).
         */
        Runnable read(String how, long offset, int length, Answers to);
    }

    public interface Answers {
        void answer(byte[] data, double total, boolean more);
    }

    static volatile Direct direct;

    /** Installs (or clears with {@code null}) the out-of-band direct video byte reader. */
    public static void setDirect(Direct reader) {
        direct = reader;
    }

    /** Returns the currently installed direct video byte reader, or {@code null} if none is set. */
    public static Direct direct() {
        return direct;
    }

    /** Read `r`'s next bytes, from the app (readAnswer) or the host's own reader (Direct), on whichever thread. */
    static void answered(Video vid, Read r, byte[] data, double total, boolean more) {
        int id = vid.id;
        int k;
        synchronized (r) {
            if (r.done) return;
            k = Math.min(data.length, r.length - r.got);
            System.arraycopy(data, 0, r.data, r.got, k);
            r.got += k;
            r.heard = System.nanoTime();
            if (total >= 0) vid.total = (long) total;
            if (total == -2) r.failed = true;
            if (!more || total == -2) {
                r.done = true;
                vid.waiting.remove(r.id);
                vid.directs.remove(r.id);
            }
            r.notifyAll();
        }
        if (k > 0) {
            double before, after;
            boolean log;
            synchronized (vid.waiting) {
                before = vid.bytes;
                after = vid.bytes += k;
                // the first pieces, then one line every 4 MB
                log = vid.pieces++ < 4 || Math.floor(before / (4 << 20)) != Math.floor(after / (4 << 20));
            }
            vid.stood();
            if (log) {
                Host.log("view " + id + ": read @" + r.offset + ": " + r.got + " of " + r.length + " bytes through the "
                        + (vid.direct != null ? "host's reader" : "app") + (more ? "" : ", its last") + " (total "
                        + (long) vid.total + ", " + (long) after + " so far)");
            }
        } else if (total == -2) {
            Host.log("view " + id + ": read @" + r.offset + " failed");
        }
    }

    // ---- a site's (kind 3), on the app's thread ----

    static String siteNext(int id) {
        NView v = views.get(id);
        if (v == null || v.kind == 1) return null;
        return v.said.poll();
    }

    static byte[] siteBody(int id, int req) {
        return new byte[0];
    }

    static void siteHead(int id, int req, int status, String headers) {
        NView v = views.get(id);
        if (v instanceof Site) ((Site) v).head(req, status, headers);
    }

    static void siteChunk(int id, int req, byte[] data) {
        NView v = views.get(id);
        if (v instanceof Site) ((Site) v).chunk(req, data);
    }

    static void siteEnd(int id, int req, String error) {
        NView v = views.get(id);
        if (v instanceof Site) ((Site) v).end(req, error);
    }

    static String siteState(int id) {
        NView v = views.get(id);
        if (v instanceof Browser) return ((Browser) v).state();
        return v instanceof Site ? ((Site) v).state() : null;
    }

    static void siteLoad(int id, String path) {
        NView v = views.get(id);
        if (v instanceof Browser) {
            Browser b = (Browser) v;
            // (an http(s) address only, as the app checked: refused here too)
            if (!Browser.addressOk(path)) {
                Host.log("view " + id + ": browser refused a load");
                return;
            }
            Host.main.post(() -> {
                if (b.closed) return;
                // (one that loads no page at all: the address asked for shown, its refusal said again, never a page
                // waiting for a load that cannot come)
                if (b.refused != null) {
                    b.asked = path;
                    b.failed(b.refused.at(path));
                    return;
                }
                b.doc.error = PageError.NONE;
                // (its WebView not made yet (made once the window has had the focus), or its profile not yet cleared
                // (Profiles.prepare): the latest address kept for it)
                if (b.web == null || !b.loadable) {
                    b.loadStopped = false;
                    b.pending = path;
                    b.asked = path;
                    return;
                }
                b.asked = path;
                b.web.loadUrl(path);
            });
            return;
        }
        if (v instanceof Site) Host.main.post(() -> {
            Site s = (Site) v;
            if (!s.closed && s.web != null) s.web.loadUrl("https://" + Site.HOST + path);
        });
    }

    /** A file saved in the phone's Downloads (MediaStore), as the Android app's download() does. */
    static boolean save(String name, byte[] data) {
        Context c = Host.activity;
        if (c == null) return false;
        ContentValues values = new ContentValues();
        values.put(MediaStore.Downloads.DISPLAY_NAME, name);
        Uri uri = c.getContentResolver().insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
        if (uri == null) return false;
        try (OutputStream out = c.getContentResolver().openOutputStream(uri)) {
            if (out == null) return false;
            out.write(data);
            Host.log("saved a file (name of " + name.length() + ", " + data.length + " bytes) to Downloads");
            return true;
        } catch (IOException e) {
            Host.log("save a file (name of " + name.length() + "): " + e.getClass().getSimpleName());
            return false;
        }
    }

    // ---- a video ----

    static final class Video extends NView {
        final String type;
        /** Its reads asked of the app and not taken yet; those let go of (their ids) not told yet; those under way. */
        final ConcurrentLinkedQueue<Read> asked = new ConcurrentLinkedQueue<>();
        final ConcurrentLinkedQueue<Integer> lettingGo = new ConcurrentLinkedQueue<>();
        final ConcurrentHashMap<Integer, Read> waiting = new ConcurrentHashMap<>();
        /** How its reads are read past the app (view_tell 6; null: through it), and what stops each one under way so. */
        volatile String direct;
        final ConcurrentHashMap<Integer, Runnable> directs = new ConcurrentHashMap<>();
        final AtomicInteger nextRead = new AtomicInteger();
        volatile long total = -1;
        /** the pieces answered (under `waiting`'s lock): the first are logged */
        int pieces;
        /** since when it has waited once ready (elapsedRealtime; -1 it does not), and the bytes given by then (main thread) */
        long waitSince = -1;
        double waitBytes;
        ExoPlayer player;
        /** Whether `sample` is on its way to the main thread. */
        final AtomicBoolean sampleAsked = new AtomicBoolean();
        /**
         * (main thread) Where it is, how far on it has what it needs, how long it is: read of the player, the app told
         * where that changed (stood). As each frame of its picture is shown (its frames' listener), and on its own
         * clock (`tick`).
         */
        final Runnable sample = () -> {
            sampleAsked.set(false);
            if (closed || player == null) return;
            position = Math.max(0, player.getCurrentPosition());
            buffered = Math.max(0, player.getBufferedPosition());
            long dur = player.getDuration();
            if (dur != C.TIME_UNSET) duration = dur;
            stood();
        };
        /**
         * Its clock's tick: a sound playing has no frames shown to say where it is as it goes, so it is read 30 times a
         * second; a picture playing says so itself, each frame (and what it has on hand grows paused too: 4 a second).
         */
        final Runnable tick = new Runnable() {
            @Override
            public void run() {
                if (closed || player == null) return;
                sample.run();
                boolean sound = !player.getCurrentTracks().containsType(C.TRACK_TYPE_VIDEO);
                Host.main.postDelayed(this, playing > 0 && sound ? 33 : 250);
            }
        };

        /** When each frame of its video starts (ms, comma between, in time order): null not read yet, "" none to read. */
        volatile String frames;
        volatile boolean framesAsked;

        Video(int id, String type) {
            super(id, 1);
            this.type = type;
        }

        /**
         * The file's bytes as the app gave them, kept on the disk while the view is open (a file of its own in the
         * app's cache, in blocks of BLOCK at their place in the file): what the player, its index's reader and a frame
         * grabbed read is asked of the app once, and read from here again (a seek back over what has played, a finger
         * along the timeline to and fro). A reader missing a block asks for a run of them from it (DriveSource.kt's
         * window: one after a jump, twice as many while it reads on from its last run, up to RUN, a core's part of 4
         * MB), stopping short of one here or on its way for another reader, whose run it reads from instead. A run's
         * bytes are read as they come, not once the whole run is here: on a slow link a player waits for the bytes it
         * needs, not for the 4 MB around them. A run is let go of (the app stops reading it) once no reader is on it
         * any more and some of it has not come: the player seeking elsewhere (or ahead of where the run has come to by
         * a block or more: what lies between is not waited for), a reader done; what came of it is kept.
         * One that brings nothing for STALL_NS fails (its reader's load tried again by the player).
         */
        static final int BLOCK = 256 << 10, RUN = 16, AHEAD = 2;
        static final long STALL_NS = TimeUnit.SECONDS.toNanos(120);
        final Object keptLock = new Object();
        /** The blocks here whole (the file's last, to its end), and the runs on their way by the blocks they bring. */
        final java.util.BitSet have = new java.util.BitSet();
        final java.util.HashMap<Integer, Read> coming = new java.util.HashMap<>();
        java.io.File cacheDir, diskFile;
        java.nio.channels.FileChannel disk;
        /** No disk to keep it on (its file could not be made or written): each reader reads from its last run alone. */
        volatile boolean noDisk;
        static final java.util.concurrent.ExecutorService keepers = java.util.concurrent.Executors.newCachedThreadPool(r -> {
            Thread t = new Thread(r, "invar-keep");
            t.setDaemon(true);
            return t;
        });
        /** Whether this process has cleared what views of an earlier one left on the disk (main thread). */
        static boolean swept;

        /**
         * How one reader of it goes: where its last run of blocks ended and how long it was; the run it reads from;
         * whether it is the player's (its waiting is the view's: bytesWaited).
         */
        static final class Pace {
            int end = -1, run = 1;
            Read read;
            boolean player;
            /** The runs asked ahead of the one it reads (AHEAD), in their order, none of them read from yet. */
            final java.util.ArrayList<Read> ahead = new java.util.ArrayList<>();
        }

        /**
         * How many times the player's reader waits now for bytes still to come through the app; whether the player
         * says it buffers, and whether it is to play once it can (main thread's). It buffers for the app (info's 7)
         * only while it is to play and its reader waits so: a seek within what is here already (a finger along the
         * timeline over what has played), the player catching up to the very frame, is not waiting on the network,
         * and it plays on as it did (info's 2); paused, it waits for nothing to play.
         */
        final AtomicInteger bytesWaited = new AtomicInteger();
        volatile boolean exoBuffering, playWhenReady;

        /** Up to `len` bytes of the file at `p` into `buf` for the reader `pace`: how many (at least one), -1 at its end. */
        int bytesAt(long p, byte[] buf, int off, int len, Pace pace) throws IOException {
            if (len <= 0) return 0;
            for (;;) {
                if (closed) throw new InterruptedIOException("view " + id + " closed");
                if (total >= 0 && p >= total) return -1;
                // in the run it reads from, as it comes; but a jump ahead of where that run has come to by a block or
                // more (a seek) is not waited for through what lies between: that run let go of, one asked from there
                Read r = pace.read;
                if (r != null && p >= r.offset && p < r.offset + r.length && !r.done && p - (r.offset + r.got) >= BLOCK) {
                    synchronized (keptLock) {
                        leave(pace);
                    }
                    r = null;
                }
                if (r != null && p >= r.offset && p < r.offset + r.length) {
                    int k;
                    try {
                        k = r.take(this, pace, p, buf, off, len);
                    } catch (IOException e) {
                        // (one that failed: not read from again, its reader's load asking anew)
                        if (r.failed) {
                            synchronized (keptLock) {
                                leave(pace);
                            }
                        }
                        throw e;
                    }
                    if (k > 0) return k;
                    // it ended short of `p`: having brought nothing, at the file's end; else the rest asked again
                    if (r.got == 0) return -1;
                    synchronized (keptLock) {
                        leave(pace);
                    }
                }
                int b = (int) (p / BLOCK);
                boolean here;
                synchronized (keptLock) {
                    here = have.get(b);
                    // (read on through what is here: going on from it as from a run of its own)
                    if (here && b == pace.end) pace.end = b + 1;
                    if (here && pace.player && pace.run == RUN) askAhead(pace, b);
                    if (!here) {
                        Read on = coming.get(b);
                        // (one ended short, its keeper not done with it yet: not to be read from again; one read
                        // whole, asked ahead, is read from as it is while its keeper puts it on the disk)
                        if (on != null && on.done && (on.failed || on.got < on.length)) {
                            coming.remove(b, on);
                            on = null;
                        }
                        if (on == null) {
                            int run = b == pace.end ? Math.min(pace.run * 2, RUN) : 1;
                            // (a jump: what was asked ahead of where it was is not wanted)
                            if (run == 1) dropAhead(pace);
                            int n = 0;
                            while (n < run && !have.get(b + n) && !coming.containsKey(b + n)
                                    && (n == 0 || total < 0 || (long) (b + n) * BLOCK < total)) n++;
                            pace.end = b + n;
                            pace.run = run;
                            on = new Read(nextRead.incrementAndGet(), (long) b * BLOCK, n * BLOCK, b, n);
                            for (int i = 0; i < n; i++) coming.put(b + i, on);
                            ask(on);
                        } else if (pace.ahead.remove(on) && b == pace.end) {
                            // (reading on into what was asked ahead of it: on from its end as from its own run's)
                            pace.end = on.block + on.blocks;
                        }
                        if (pace.player && pace.run == RUN) askAhead(pace, b);
                        if (pace.read != on) {
                            leave(pace);
                            pace.read = on;
                            on.users++;
                        }
                    }
                }
                if (!here) continue;
                int k = (int) Math.min(len, (long) (b + 1) * BLOCK - p);
                if (total >= 0) k = (int) Math.min(k, total - p);
                if (fromDisk(p, buf, off, k)) return k;
                // (not read back: asked again)
                synchronized (keptLock) {
                    have.clear(b);
                }
            }
        }

        /**
         * The player reading on from one run to the next (its runs grown to RUN): the AHEAD runs after the one it reads
         * asked now, not once it has come to them. Each run is a request through the app and the core, the next one
         * asked only when the last is read through, so a reader that waits for each in turn has the bytes of one run at
         * a time, its asking and answering between them each time: on a phone ~4 MB in ~0.5 s however fast the link
         * is, less than a 4K film plays through. Asked ahead, they come one after another while it reads (keptLock held).
         */
        void askAhead(Pace pace, int at) {
            // (those come whole are on the disk, or on their way to it: read from there, not held here)
            pace.ahead.removeIf(r -> r.done);
            int from = Math.max(pace.end, at + 1);
            int to = at + 1 + AHEAD * RUN;
            while (from < to) {
                if (total >= 0 && (long) from * BLOCK >= total) return;
                if (have.get(from) || coming.containsKey(from)) {
                    from++;
                    continue;
                }
                // (a whole run at a time, as the window moves on by one)
                if (to - from < RUN && (total < 0 || (long) to * BLOCK < total)) return;
                int n = 0;
                while (n < RUN && !have.get(from + n) && !coming.containsKey(from + n)
                        && (total < 0 || (long) (from + n) * BLOCK < total)) n++;
                Read r = new Read(nextRead.incrementAndGet(), (long) from * BLOCK, n * BLOCK, from, n);
                for (int i = 0; i < n; i++) coming.put(from + i, r);
                ask(r);
                pace.ahead.add(r);
                from += n;
            }
        }

        /** What was asked ahead of `pace` and is not read from: let go of, as a run no reader is on (keptLock held). */
        void dropAhead(Pace pace) {
            for (Read r : pace.ahead) {
                if (r.users > 0) continue;
                boolean drop;
                synchronized (r) {
                    drop = !r.done && r.got < r.length;
                    if (drop) {
                        r.done = true;
                        r.gone = true;
                        r.notifyAll();
                    }
                }
                if (drop) letGo(r);
            }
            pace.ahead.clear();
        }

        /** The reader `pace` off the run it read from: that run let go of when no reader is on it and some of it is to come (keptLock held). */
        void leave(Pace pace) {
            Read r = pace.read;
            if (r == null) return;
            pace.read = null;
            if (--r.users > 0) return;
            boolean drop;
            synchronized (r) {
                drop = !r.done && r.got < r.length;
                if (drop) {
                    r.done = true;
                    r.gone = true;
                    r.notifyAll();
                }
            }
            if (drop) letGo(r);
        }

        /** A run no reader wants any more: the app told to stop it, its blocks not to come (keptLock held). */
        void letGo(Read r) {
            Host.log("view " + id + ": the read at " + r.offset + " let go of, " + r.got + " of its " + r.length + " bytes here");
            waiting.remove(r.id);
            for (int i = 0; i < r.blocks; i++) coming.remove(r.block + i, r);
            stop(r);
        }

        /** Whoever reads `r` (the app, or the host's own reader) told to stop. */
        void stop(Read r) {
            Runnable stop = directs.remove(r.id);
            if (stop != null) stop.run();
            else askApp(() -> lettingGo.add(r.id));
        }

        /**
         * The run `r` asked of the host's own reader where the app told the view how (Direct: its asking and its bytes
         * never wait on the app's thread, which draws the app and the video's picture in it), else of the app; its
         * bytes kept on the disk as they come, block by block (keptLock held).
         */
        void ask(Read r) {
            waiting.put(r.id, r);
            Direct d = NativeViews.direct;
            String how = this.direct;
            Runnable stop = d != null && how != null ? d.read(how, r.offset, r.length, (data, total, more) -> answered(this, r, data, total, more)) : null;
            if (stop != null) {
                // (one ended already: not to be stopped)
                if (!r.done) directs.put(r.id, stop);
            } else {
                askApp(() -> asked.add(r));
            }
            keepers.execute(() -> keepAsItComes(r));
        }

        /**
         * What comes of run `r`, written to the disk a whole block at a time (and the file's last, to its end), until
         * it ends; nothing for STALL_NS fails it. On a keeper's thread.
         */
        void keepAsItComes(Read r) {
            int kept = 0;
            for (;;) {
                int got;
                boolean done;
                synchronized (r) {
                    try {
                        while (!r.done && r.got < (kept + 1) * BLOCK && !closed) {
                            long silent = System.nanoTime() - r.heard;
                            if (silent >= STALL_NS) {
                                Host.log("view " + id + ": nothing for the read at " + r.offset + " in "
                                        + TimeUnit.NANOSECONDS.toSeconds(silent) + " s");
                                r.failed = true;
                                r.done = true;
                                r.notifyAll();
                                break;
                            }
                            r.wait(Math.max(1, Math.min(1000, TimeUnit.NANOSECONDS.toMillis(STALL_NS - silent))));
                        }
                    } catch (InterruptedException e) {
                        return;
                    }
                    got = r.got;
                    done = r.done || closed;
                }
                boolean last = total >= 0 && r.offset + got >= total;
                int upto = done && last ? (got + BLOCK - 1) / BLOCK : got / BLOCK;
                if (upto > kept) {
                    keep(r, kept, upto, got);
                    kept = upto;
                }
                if (done) {
                    synchronized (keptLock) {
                        // failed or stalled: told to stop, as one let go of
                        if (r.failed && waiting.remove(r.id) != null && !closed) stop(r);
                        for (int i = 0; i < r.blocks; i++) coming.remove(r.block + i, r);
                    }
                    return;
                }
            }
        }

        /** Blocks `from` to `to` of run `r` (its bytes to `got`), kept on the disk. */
        void keep(Read r, int from, int to, int got) {
            if (noDisk) return;
            try {
                synchronized (keptLock) {
                    if (closed) return;
                    if (disk == null) {
                        java.io.File dir = new java.io.File(cacheDir, "mbui-views");
                        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("no " + dir);
                        diskFile = new java.io.File(dir, "view-" + android.os.Process.myPid() + "-" + id);
                        disk = new java.io.RandomAccessFile(diskFile, "rw").getChannel();
                    }
                }
                int a = from * BLOCK, z = Math.min(to * BLOCK, got);
                java.nio.ByteBuffer bb = java.nio.ByteBuffer.wrap(r.data, a, z - a);
                while (bb.hasRemaining()) disk.write(bb, r.offset + bb.position());
            } catch (IOException e) {
                if (!closed) Host.log("view " + id + ": its bytes not kept on the disk: " + e);
                noDisk = true;
                return;
            }
            synchronized (keptLock) {
                for (int i = from; i < to; i++) have.set(r.block + i);
            }
        }

        /** `k` bytes at `p` read back from the disk into `buf`; false if they could not be. */
        boolean fromDisk(long p, byte[] buf, int off, int k) {
            java.nio.channels.FileChannel d = disk;
            if (d == null) return false;
            try {
                java.nio.ByteBuffer bb = java.nio.ByteBuffer.wrap(buf, off, k);
                while (bb.hasRemaining()) {
                    if (d.read(bb, p + (bb.position() - off)) < 0) return false;
                }
                return true;
            } catch (IOException e) {
                return false;
            }
        }

        /** The reader `pace` done: off the run it read from (let go of if no other reader is on it). */
        void done(Pace pace) {
            synchronized (keptLock) {
                dropAhead(pace);
                leave(pace);
            }
        }

        /** Until the file's whole size is known: the first run of reader `pace` read to its last answer, which says it. */
        void awaitTotal(Pace pace) throws IOException {
            Read r = pace.read;
            if (total >= 0 || r == null) return;
            synchronized (r) {
                try {
                    while (!r.done && total < 0) {
                        if (closed) throw new InterruptedIOException("view " + id + " closed");
                        r.wait(250);
                    }
                } catch (InterruptedException e) {
                    throw new InterruptedIOException();
                }
            }
            if (r.failed) throw new IOException("view " + id + ": the read at " + r.offset + " failed");
        }

        /** The file through the app's reads, for the system's retriever (as the player reads it). */
        final class Media extends MediaDataSource {
            final Pace pace = new Pace();

            @Override
            public int readAt(long position, byte[] buffer, int offset, int size) throws IOException {
                if (size == 0) return 0;
                int n = 0;
                while (n < size) {
                    int k = bytesAt(position + n, buffer, offset + n, size - n, pace);
                    if (k < 0) break;
                    n += k;
                }
                return n == 0 ? -1 : n;
            }

            @Override
            public long getSize() throws IOException {
                if (total < 0) {
                    bytesAt(0, new byte[1], 0, 1, pace);
                    awaitTotal(pace);
                }
                return total;
            }

            @Override
            public void close() {
                done(pace);
            }
        }

        /**
         * Its frames' times read from the file's index (an MP4's or a QuickTime file's sample table, in its moov, as
         * Media3's Mp4Extractor reads it for the player: the video track's samples' presentation times, sorted), off the
         * main thread. Only the index is read, never the samples (the file's whole video track, on a slow link a race
         * with the player for every byte); a file with none (another container, a fragmented MP4) has none to read.
         */
        void readFrames() {
            if (framesAsked) return;
            framesAsked = true;
            new Thread(() -> {
                StringBuilder out = new StringBuilder();
                ViewSource src = new ViewSource(this);
                try {
                    long[] times = indexTimes(src);
                    if (times != null) {
                        times = times.clone();
                        java.util.Arrays.sort(times);
                        for (int i = 0; i < times.length; i++) {
                            if (i > 0) out.append(',');
                            out.append(times[i] / 1000.0);
                        }
                    }
                    Host.log("view " + id + ": " + (times == null ? "no index to read its frames from" : times.length + " frames read"));
                } catch (Exception e) {
                    Host.log("view " + id + ": frames not read: " + e);
                } finally {
                    done(src.pace);
                }
                frames = out.toString();
                Host.requestFrame();
            }, "invar-frames").start();
        }

        /**
         * The video track's samples' times (µs, in decode order) from the file's index, read through `src` as far as
         * its moov (Mp4Extractor, stopped once it has it: its seek map told); null when it has no such index.
         */
        long[] indexTimes(ViewSource src) throws IOException {
            Mp4Extractor x = new Mp4Extractor(SubtitleParser.Factory.UNSUPPORTED, 0);
            int[] video = {-1};
            boolean[] indexed = {false};
            x.init(new ExtractorOutput() {
                @Override
                public TrackOutput track(int track, int kind) {
                    if (kind == C.TRACK_TYPE_VIDEO && video[0] < 0) video[0] = track;
                    return new DiscardingTrackOutput();
                }

                @Override
                public void endTracks() {
                }

                @Override
                public void seekMap(SeekMap map) {
                    indexed[0] = true;
                }
            });
            Uri uri = Uri.parse("mbview://" + id + "/index");
            PositionHolder at = new PositionHolder();
            long from = 0;
            boolean sniffed = false;
            while (!indexed[0]) {
                long length = src.open(new DataSpec.Builder().setUri(uri).setPosition(from).build());
                try {
                    ExtractorInput in = new DefaultExtractorInput(src, from, length == C.LENGTH_UNSET ? C.LENGTH_UNSET : from + length);
                    if (!sniffed) {
                        if (!x.sniff(in)) return null;
                        in.resetPeekPosition();
                        sniffed = true;
                    }
                    int r = Extractor.RESULT_CONTINUE;
                    while (r == Extractor.RESULT_CONTINUE && !indexed[0]) r = x.read(in, at);
                    if (indexed[0]) break;
                    if (r != Extractor.RESULT_SEEK) return null;
                    from = at.position;
                } finally {
                    src.close();
                }
            }
            return video[0] < 0 ? new long[0] : x.getSampleTimestampsUs(video[0]);
        }

        /**
         * The frame showing at `ms` grabbed whole at its own size, as a PNG: the system's retriever's (the closest),
         * which knows every format the device decodes (HDR's, a decoder's own); where it gives none, decoded here
         * (grabByCodec). The retriever decodes in the media server, which gives up on a decoder that has said nothing
         * for about a second of the clock (FrameDecoder's 100 waits of 10 ms): an emulator held up longer than that
         * (CI's, 10 s seen) had it give none at random (the Android host CI 43901247938, 44250621232).
         */
        void grab(double ms) {
            final int gen = grab.begin();
            try {
                new Thread(() -> {
                    Bitmap b = null;
                    String how = "";
                    MediaMetadataRetriever r = new MediaMetadataRetriever();
                    Media media = new Media();
                    try {
                        r.setDataSource(media);
                        b = r.getFrameAtTime((long) (ms * 1000), MediaMetadataRetriever.OPTION_CLOSEST);
                        if (b == null) Host.log("view " + id + ": no frame at " + ms + " ms from the system's retriever");
                    } catch (Throwable e) {
                        Host.log("view " + id + ": no frame at " + ms + " ms from the system's retriever: " + e);
                    } finally {
                        try { r.release(); } catch (Exception ignored) { }
                        media.close();
                    }
                    byte[] bytes = null;
                    try {
                        if (b == null && grab.isCurrent(gen)) {
                            b = grabByCodec(ms);
                            how = " via codec";
                        }
                        if (!grab.isCurrent(gen)) return;
                        if (b == null) throw new IOException("no frame at " + ms + " ms");
                        ByteArrayOutputStream out = new ByteArrayOutputStream();
                        if (!b.compress(Bitmap.CompressFormat.PNG, 100, out)) {
                            throw new IOException("PNG compress failed");
                        }
                        bytes = out.toByteArray();
                    } catch (Throwable e) {
                        Host.log("view " + id + ": frame not grabbed: " + e);
                    } finally {
                        if (b != null) b.recycle();
                    }
                    final byte[] got = bytes;
                    final String log = got != null
                            ? "view " + id + ": frame at " + ms + " ms grabbed" + how + " (" + got.length + " bytes)"
                            : null;
                    finishGrab(gen, got, log);
                }, "invar-grab").start();
            } catch (Throwable e) {
                Host.log("view " + id + ": frame not grabbed: " + e);
                commitGrab(gen, null, null);
            }
        }

        /**
         * The frame showing at `ms` decoded here (the grab thread), from the key frame before it: the first whose
         * time is `ms` or after, else the last there is (the retriever's closest). Each wait is for the decoder's
         * next word, however long it takes, the view's closing looked at between them; it ends at that frame, the
         * stream's end, a decoder's failure or the view closed, never at a time.
         */
        Bitmap grabByCodec(double ms) throws IOException {
            Media media = new Media();
            MediaExtractor x = new MediaExtractor();
            MediaCodec codec = null;
            try {
                x.setDataSource(media);
                int track = -1;
                MediaFormat format = null;
                for (int i = 0; i < x.getTrackCount(); i++) {
                    MediaFormat f = x.getTrackFormat(i);
                    String m = f.getString(MediaFormat.KEY_MIME);
                    if (m != null && m.startsWith("video/")) {
                        track = i;
                        format = f;
                        break;
                    }
                }
                if (track < 0) throw new IOException("no video track");
                x.selectTrack(track);
                String mime = format.getString(MediaFormat.KEY_MIME);
                int rotation = format.containsKey(MediaFormat.KEY_ROTATION) ? format.getInteger(MediaFormat.KEY_ROTATION) : 0;
                codec = MediaCodec.createDecoderByType(mime);
                try {
                    MediaFormat flexible = new MediaFormat(format);
                    flexible.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
                    codec.configure(flexible, null, null, 0);
                } catch (Exception e) {
                    // (a decoder that takes no colour format asked for: its own, read as YUV_420_888 all the same)
                    codec.reset();
                    codec.configure(format, null, null, 0);
                }
                codec.start();
                long target = Math.max(0L, Math.round(ms * 1000.0));
                x.seekTo(target, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                boolean fed = false;
                Bitmap last = null;
                MediaFormat out = codec.getOutputFormat();
                while (!closed) {
                    if (!fed) {
                        int in = codec.dequeueInputBuffer(100_000);
                        if (in >= 0) {
                            java.nio.ByteBuffer buf = codec.getInputBuffer(in);
                            int n = buf == null ? -1 : x.readSampleData(buf, 0);
                            if (n < 0) {
                                codec.queueInputBuffer(in, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                                fed = true;
                            } else {
                                codec.queueInputBuffer(in, 0, n, x.getSampleTime(), 0);
                                x.advance();
                            }
                        }
                    }
                    int o = codec.dequeueOutputBuffer(info, 100_000);
                    if (o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        out = codec.getOutputFormat();
                        continue;
                    }
                    if (o < 0) continue;
                    boolean end = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                    if (info.size > 0) {
                        android.media.Image img = codec.getOutputImage(o);
                        Bitmap b = img == null ? null : bitmapOf(img, out, rotation);
                        if (img != null) img.close();
                        codec.releaseOutputBuffer(o, false);
                        if (b != null && info.presentationTimeUs >= target) {
                            if (last != null) last.recycle();
                            return b;
                        }
                        if (b != null) {
                            if (last != null) last.recycle();
                            last = b;
                        }
                    } else {
                        codec.releaseOutputBuffer(o, false);
                    }
                    if (end) return last;
                }
                if (last != null) last.recycle();
                throw new InterruptedIOException("view " + id + " closed");
            } finally {
                if (codec != null) {
                    try { codec.stop(); } catch (Exception ignored) { }
                    codec.release();
                }
                x.release();
                media.close();
            }
        }

        /**
         * A decoded YUV_420_888 picture as an ARGB bitmap, its crop alone, turned as the track says: BT.709's matrix
         * where the format says so, else BT.601's, in the limited range unless it says full.
         */
        static Bitmap bitmapOf(android.media.Image img, MediaFormat format, int rotation) {
            android.graphics.Rect crop = img.getCropRect();
            int w = crop.width(), h = crop.height();
            if (w <= 0 || h <= 0) return null;
            android.media.Image.Plane[] planes = img.getPlanes();
            if (planes.length < 3) return null;
            java.nio.ByteBuffer yb = planes[0].getBuffer(), ub = planes[1].getBuffer(), vb = planes[2].getBuffer();
            int ys = planes[0].getRowStride(), yp = planes[0].getPixelStride();
            int us = planes[1].getRowStride(), up = planes[1].getPixelStride();
            int vs = planes[2].getRowStride(), vp = planes[2].getPixelStride();
            boolean bt709 = format != null && format.containsKey(MediaFormat.KEY_COLOR_STANDARD)
                && format.getInteger(MediaFormat.KEY_COLOR_STANDARD) == MediaFormat.COLOR_STANDARD_BT709;
            boolean full = format != null && format.containsKey(MediaFormat.KEY_COLOR_RANGE)
                && format.getInteger(MediaFormat.KEY_COLOR_RANGE) == MediaFormat.COLOR_RANGE_FULL;
            // (Y' and the two differences to R'G'B', scaled by 1024)
            double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
            double ys1 = full ? 1.0 : 255.0 / 219.0, cs = full ? 1.0 : 255.0 / 224.0;
            int cy = (int) Math.round(ys1 * 1024), crv = (int) Math.round(2 * (1 - kr) * cs * 1024);
            int cbu = (int) Math.round(2 * (1 - kb) * cs * 1024);
            int cgu = (int) Math.round(2 * (1 - kb) * kb / kg * cs * 1024), cgv = (int) Math.round(2 * (1 - kr) * kr / kg * cs * 1024);
            int y0 = full ? 0 : 16;
            int[] px = new int[w * h];
            for (int j = 0; j < h; j++) {
                int sy = crop.top + j, sc = sy / 2;
                for (int i = 0; i < w; i++) {
                    int sx = crop.left + i, cx = sx / 2;
                    int y = (yb.get(sy * ys + sx * yp) & 0xff) - y0;
                    int u = (ub.get(sc * us + cx * up) & 0xff) - 128;
                    int v = (vb.get(sc * vs + cx * vp) & 0xff) - 128;
                    int l = cy * y;
                    int r = (l + crv * v) >> 10, g = (l - cgu * u - cgv * v) >> 10, b = (l + cbu * u) >> 10;
                    r = r < 0 ? 0 : Math.min(r, 255);
                    g = g < 0 ? 0 : Math.min(g, 255);
                    b = b < 0 ? 0 : Math.min(b, 255);
                    px[j * w + i] = 0xff000000 | (r << 16) | (g << 8) | b;
                }
            }
            Bitmap bm = Bitmap.createBitmap(px, w, h, Bitmap.Config.ARGB_8888);
            if (rotation % 360 == 0) return bm;
            android.graphics.Matrix m = new android.graphics.Matrix();
            m.postRotate(rotation);
            Bitmap turned = Bitmap.createBitmap(bm, 0, 0, w, h, m, true);
            if (turned != bm) bm.recycle();
            return turned;
        }

        /**
         * The frame showing now, its picture's (its content at the video's proportions, not the transform the app's
         * zoom puts on it), at most `side` pixels on its longer side, as a JPEG: `still` once it is made (main thread;
         * read on the app's thread).
         * As the app's Android app keeps the frame a video was left at.
         */
        void grabShown(double side) {
            final int gen = grab.begin();
            Picture p = picture;
            // Fail open immediately when the host view is absent (required in ONE mode where
            // MBView.toRender drops runnables, and avoids stalling detached non-ONE views).
            if (p == null || framed <= 0 || nw <= 0 || nh <= 0 || Host.view == null) {
                commitGrab(gen, null, null);
                return;
            }
            double k = Math.min(1.0, side / Math.max(nw, nh));
            int gw = Math.max(1, (int) Math.round(nw * k)), gh = Math.max(1, (int) Math.round(nh * k));
            MBView.toRender(() -> {
                if (!grab.isCurrent(gen)) return;
                Bitmap b = null;
                try {
                    b = p.read();
                } catch (Throwable e) {
                    Host.log("view " + id + ": the frame shown not grabbed: " + e);
                }
                grabbedShown(gen, b, gw, gh);
            });
        }

        /** The frame shown, read (null: none), made a JPEG of `gw` × `gh` on a thread of its own. */
        private void grabbedShown(int gen, Bitmap b, int gw, int gh) {
            if (!grab.isCurrent(gen)) {
                if (b != null) b.recycle();
                return;
            }
            if (b == null) {
                finishGrab(gen, null, null);
                return;
            }
            try {
                new Thread(() -> {
                    Bitmap shot = null;
                    byte[] bytes = null;
                    try {
                        if (grab.isCurrent(gen)) {
                            shot = Bitmap.createScaledBitmap(b, gw, gh, true);
                            ByteArrayOutputStream out = new ByteArrayOutputStream();
                            if (shot.compress(Bitmap.CompressFormat.JPEG, 90, out)) {
                                bytes = out.toByteArray();
                            }
                        }
                    } catch (Throwable e) {
                        Host.log("view " + id + ": the frame shown not grabbed: " + e);
                    } finally {
                        if (shot != null && shot != b) shot.recycle();
                        b.recycle();
                    }
                    final byte[] got = bytes;
                    final String log = got != null
                            ? "view " + id + ": the frame shown grabbed (" + got.length + " bytes)"
                            : null;
                    finishGrab(gen, got, log);
                }, "invar-grab").start();
            } catch (Throwable e) {
                b.recycle();
                Host.log("view " + id + ": the frame shown not grabbed: " + e);
                finishGrab(gen, null, null);
            }
        }

        @Override
        void make(Context c) {
            cacheDir = c.getCacheDir();
            // what an earlier process's views left on the disk (it ended without closing them), cleared once
            if (!swept) {
                swept = true;
                java.io.File[] left = new java.io.File(cacheDir, "mbui-views").listFiles();
                if (left != null) for (java.io.File f : left) f.delete();
            }
            // the frames between a key frame and the one a seek goes to decoded without being put out (Android 14 on:
            // MediaCodec's decode-only flag), so an exact seek gets there sooner
            player = new ExoPlayer.Builder(c, new DefaultRenderersFactory(c).experimentalSetEnableMediaCodecBufferDecodeOnlyFlag(true)).build();
            player.setSeekParameters(SeekParameters.EXACT);
            // its frames onto its picture, which the canvas draws where the app puts the video
            player.setVideoSurface(picture.surface);
            // each frame as it is shown: where it is then, the app told (on the main thread, the player's own)
            player.setVideoFrameMetadataListener((presentationUs, releaseNs, format, mediaFormat) -> {
                if (sampleAsked.compareAndSet(false, true)) Host.main.post(sample);
            });
            player.addListener(new Player.Listener() {
                @Override
                public void onPlaybackStateChanged(int s) {
                    if (s == Player.STATE_READY && state == 0) {
                        state = 1;
                        long dur = player.getDuration();
                        if (dur != C.TIME_UNSET) duration = dur;
                        Host.log("view " + id + ": ready, " + (long) duration + " ms");
                    }
                    // a player with no picture (a sound) is ready for the app once it can play; one with a picture once
                    // its first frame shows (onRenderedFirstFrame)
                    if (s == Player.STATE_READY && !player.getCurrentTracks().containsType(C.TRACK_TYPE_VIDEO)) tell(1);
                    exoBuffering = s == Player.STATE_BUFFERING;
                    // a wait once ready (a seek, its bytes not here yet), said with how long it took and what came
                    // through the app meanwhile (none: it waited on its own decoding, not on the network)
                    if (s == Player.STATE_BUFFERING && state == 1 && waitSince < 0) {
                        waitSince = android.os.SystemClock.elapsedRealtime();
                        waitBytes = bytes;
                        Host.log("view " + id + ": waiting at " + player.getCurrentPosition() + " ms");
                    } else if (s != Player.STATE_BUFFERING && waitSince >= 0) {
                        Host.log("view " + id + ": waited " + (android.os.SystemClock.elapsedRealtime() - waitSince) + " ms, "
                                + (long) (bytes - waitBytes) + " bytes through the app meanwhile");
                        waitSince = -1;
                    }
                    ended = s == Player.STATE_ENDED ? 1 : 0;
                    if (s == Player.STATE_ENDED) playing = 0;
                    stood();
                }

                @Override
                public void onPlayWhenReadyChanged(boolean will, int reason) {
                    playWhenReady = will;
                    stood();
                }

                @Override
                public void onIsPlayingChanged(boolean is) {
                    playing = is ? 1 : 0;
                    if (is) {
                        Host.main.removeCallbacks(tick);
                        Host.main.post(tick);
                    }
                    stood();
                }

                @Override
                public void onVideoSizeChanged(VideoSize s) {
                    if (s.width > 0 && s.height > 0) {
                        nw = s.width * s.pixelWidthHeightRatio;
                        nh = s.height;
                        // (its picture as large as its frames, drawn at the video's proportions where the app puts it)
                        picture.w = s.width;
                        picture.h = s.height;
                        stood();
                    }
                }

                @Override
                public void onRenderedFirstFrame() {
                    if (framed == 0) Host.log("view " + id + ": first frame shown");
                    framed = 1;
                    tell(1);  // ready for the app: its first frame shows
                    stood();
                }

                @Override
                public void onPlayerError(PlaybackException e) {
                    int code = e.errorCode;
                    if (code == PlaybackException.ERROR_CODE_PARSING_CONTAINER_UNSUPPORTED
                            || code == PlaybackException.ERROR_CODE_DECODING_FORMAT_UNSUPPORTED
                            || code == PlaybackException.ERROR_CODE_DECODING_FORMAT_EXCEEDS_CAPABILITIES) {
                        state = -2;
                    } else if (code == PlaybackException.ERROR_CODE_PARSING_CONTAINER_MALFORMED) {
                        state = -3;
                    } else {
                        state = -1;
                    }
                    playing = 0;
                    // (its code alone: its message may name the address)
                    Host.log("view " + id + ": cannot play: " + e.getErrorCodeName());
                    tell(-1);
                    stood();
                }
            });
            ProgressiveMediaSource source = new ProgressiveMediaSource.Factory(() -> new ViewSource(this, true))
                    .createMediaSource(MediaItem.fromUri("mbview://" + id + "/file"));
            player.setMediaSource(source);
            player.prepare();
            Host.main.post(tick);
        }

        @Override
        void pictureAnew() {
            if (player != null) player.setVideoSurface(picture.surface);
        }

        /** How far from the time asked a near seek's key frame may be (NativeView::seek_near). */
        static final long NEAR_US = 1_000_000L;
        static final SeekParameters NEAR = new SeekParameters(NEAR_US, NEAR_US);

        @Override
        void control(int op, double value) {
            if (op == 23) {
                cancelGrab();
                return;
            }
            if (player == null) {
                if (op == 21 || op == 22) {
                    int gen = grab.begin();
                    commitGrab(gen, null, null);
                }
                return;
            }
            switch (op) {
                case 1:
                    if (player.getPlaybackState() == Player.STATE_ENDED) player.seekTo(0);
                    player.play();
                    break;
                case 2: player.pause(); break;
                case 3:
                    // whole ms, floored: Media3 shows the first frame from there, so a frame's start (1583.33) is
                    // that frame (to 1584, the next)
                    player.setSeekParameters(SeekParameters.EXACT);
                    player.seekTo((long) Math.floor(value));
                    position = value;
                    stood();
                    break;
                // about there, at once: the key frame nearest it within NEAR_US (nothing before the frame asked
                // decoded first), else the very frame: a film with key frames far apart (a screen's recording) would
                // otherwise show its one key frame all along a finger's way through it
                case 11:
                    player.setSeekParameters(NEAR);
                    player.seekTo((long) Math.floor(value));
                    position = value;
                    stood();
                    break;
                case 4: player.setPlaybackParameters(new PlaybackParameters((float) value)); break;
                // a finger along its timeline: its seeks one after another, each shown (Media3's scrubbing mode)
                case 9: player.setScrubbingModeEnabled(value > 0); break;
                // how loud, 0 to 1 (NativeView::volume)
                case 10: player.setVolume((float) Math.max(0, Math.min(1, value))); break;
                case 20: readFrames(); break;
                case 21: grab(value); break;
                case 22: grabShown(value); break;
                default: break;
            }
        }

        @Override
        void destroy() {
            fileChoosers.cancelOwner(id);
            grab.close();
            Host.main.removeCallbacks(tick);
            // its readers and keepers woken: the view is closed (the app stops its reads as it closes it)
            for (Read r : waiting.values()) {
                synchronized (r) {
                    r.notifyAll();
                }
            }
            if (player != null) player.release();
            player = null;
            // what was kept of its file, gone with it
            synchronized (keptLock) {
                try {
                    if (disk != null) disk.close();
                } catch (IOException ignored) {
                }
                disk = null;
                if (diskFile != null) diskFile.delete();
            }
        }
    }

    /**
     * What the player reads the file through: the view's bytes as they are kept (Video.bytesAt: on the disk once the
     * app has given them, asked of it in runs that grow while reads go on from each other, small again after a jump).
     */
    static final class ViewSource extends BaseDataSource {
        final Video v;
        final Video.Pace pace = new Video.Pace();
        final byte[] probe = new byte[1];
        Uri uri;
        long position, remaining;
        boolean opened;

        ViewSource(Video v) {
            this(v, false);
        }

        /** The view's file read through the app; `player`: the player's own reader (Pace.player). */
        ViewSource(Video v, boolean player) {
            super(true);
            this.v = v;
            pace.player = player;
        }

        @Override
        public long open(DataSpec spec) throws IOException {
            uri = spec.uri;
            long start = spec.position;
            position = start;
            transferInitializing(spec);
            // its size, from the first read (none there: it ends where it is opened; its size said with its last answer)
            if (v.total < 0 && v.bytesAt(start, probe, 0, 1, pace) < 0 && v.total < 0) v.total = start;
            v.awaitTotal(pace);
            if (start > v.total) throw new IOException("the file is " + v.total + " bytes, opened at " + start);
            remaining = spec.length == C.LENGTH_UNSET ? v.total - start : Math.min(spec.length, v.total - start);
            opened = true;
            transferStarted(spec);
            return remaining;
        }

        @Override
        public int read(byte[] buffer, int offset, int length) throws IOException {
            if (length == 0) return 0;
            if (remaining <= 0) return C.RESULT_END_OF_INPUT;
            int n = v.bytesAt(position, buffer, offset, (int) Math.min(length, remaining), pace);
            if (n < 0) return C.RESULT_END_OF_INPUT;
            position += n;
            remaining -= n;
            bytesTransferred(n);
            return n;
        }

        @Override
        public Uri getUri() {
            return uri;
        }

        @Override
        public void close() {
            if (opened) {
                opened = false;
                transferEnded();
            }
        }
    }

    // ---- a page ----

    /**
     * A page, its WebView as large as its frame. One taller than its picture can be (partMost; a page placed in a
     * message is as tall as its content: a catalogue of icons twenty screens and 50,000 pixels tall, past the 16,384
     * a phone's GPU takes, had no picture at all) is drawn a part of it at a time: its frame and its WebView that part,
     * the page scrolled to it (scrollToPart), moved on as what is seen of the page nears the part's edge (partOf). Each
     * picture says which part of the page it is (drawnPart), and the canvas draws it there and nothing of the page
     * outside it.
     */
    static final class Page extends NView {
        /**
         * Its HTML as UTF-8, served to its WebView as the page at PAGE_HOST (shouldInterceptRequest), read from as it
         * loads: not given to loadDataWithBaseURL, which made a base64 string of all of it in the Java heap at once (a
         * 10 MB page's 27 MB string, past a phone's 256 MB heap: 0.1.8278 and 0.1.8569 stopped by OutOfMemoryError).
         */
        final byte[] page;
        /** (main thread) The top of the part of it its frame is, its page scrolled to (pixels); -1: all of it. */
        int partTop = -1;

        /**
         * Where its page is said to be: a host no network has (.invalid), only its own WebView answering for it, of the
         * app's site name (siteName).
         */
        static volatile String PAGE_HOST = "page.mbui.invalid";

        /**
         * Its `<audio>` and `<video>` wait for a person's tap to sound (ui's NativeView::page `media_needs_tap`): the
         * WebView's own default, said so that it holds whatever that becomes. Web Audio in the page itself the WebView
         * holds back with neither (Chromium's policy for it there: a frame of another origin's alone).
         */
        final boolean needsTap;

        Page(int id, String html, boolean needsTap) {
            super(id, 2);
            this.needsTap = needsTap;
            this.page = html.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        }

        /**
         * The tallest part of a page drawn at once (pixels): three of the screen's heights (what is seen, and a screen's
         * worth either side of it to scroll into before the next part is drawn), at most the GPU's largest texture.
         */
        static int partMost() {
            int most = textureMost > 0 ? textureMost : 2048;
            MBView m = Host.view;
            int screen = m != null ? m.layoutHeight : 0;
            return screen > 0 ? Math.min(3 * screen, most) : most;
        }

        @Override
        void partOf(float[] to, float[] was, boolean shown) {
            float full = to[3], most = partMost();
            if (full <= most) {
                super.partOf(to, was, shown);
                return;
            }
            float top = was != null && Math.abs(was[10] - most) < 0.5f ? Math.min(was[9], full - most) : -1;
            // what is seen of it, from its top
            float s0 = Math.max(0, to[5] - to[1]), s1 = Math.min(full, to[7] - to[1]);
            if (shown && s1 > s0) {
                // kept while what is seen is no nearer its edge than a quarter of the room left around it (where there
                // is more of the page that way); else the part about what is seen, as much of it above as below
                float near = (most - (s1 - s0)) / 4;
                boolean keeps = top >= 0 && (top <= 0 || s0 - top >= near) && (top + most >= full || top + most - s1 >= near);
                if (!keeps) top = Math.max(0, Math.min(full - most, Math.round((s0 + s1 - most) / 2)));
            } else if (top < 0) {
                top = 0;
            }
            to[9] = Math.round(top);
            to[10] = most;
        }

        @Override
        float[] drawnPart(int h) {
            float full = at[3];
            if (partTop < 0 || web == null || full <= 0) return WHOLE;
            // (the part the page is scrolled to now, which the WebView's scroll mirrors, whatever the part asked: not
            // there yet (the page not loaded, or not that tall yet), or scrolled elsewhere (by a finger, by the page),
            // it is asked again)
            int top = web.getScrollY();
            if (!atPart(top)) web.post(this::scrollToPart);
            if (drawLog()) Host.log("VIEWPIC " + id + " scrolled " + top + " part " + partTop + " tall " + h + " of " + full + " page "
                    + Math.round(web.getContentHeight() * Host.view.density));
            return new float[] {top / full, h / full};
        }

        @Override
        boolean partDrawn() {
            return partTop < 0 || web == null || atPart(web.getScrollY());
        }

        /** Whether the page is scrolled to the part its frame is, but for the rounding of its CSS pixels (main thread). */
        private boolean atPart(int top) {
            return Math.abs(top - partTop) <= 1;
        }

        @Override
        void moved() {
            if (web == null) return;
            boolean part = at[10] < at[3] - 0.5f;
            boolean was = partTop >= 0;
            int top = part ? Math.round(at[9]) : -1;
            boolean moves = top != partTop;
            partTop = top;
            if (part != was) {
                web.setVerticalScrollBarEnabled(!part);
                if (!part) script(SCROLL_TOP.replace("$", "0"));
            }
            scrollToPart();
            if (moves && part) drawnAgain();
        }

        /**
         * The page scrolled to the part its frame is, by its own script (main thread). A page's own scroll: the WebView's
         * (WebView.scrollTo) is a user's, which a page whose root does not scroll takes nothing of (as a viz's does not:
         * viz.css, overflow: hidden), and a picture of its top said to be a part of it far down (0.1.5309).
         */
        void scrollToPart() {
            if (web == null || partTop < 0 || atPart(web.getScrollY())) return;
            script(SCROLL_TOP.replace("$", Float.toString(partTop / Host.view.density)));
        }

        /** The page's script to scroll its root to `$` (CSS pixels) at once, whatever its scroll-behavior. */
        static final String SCROLL_TOP = "try{scrollTo({top:$,behavior:'instant'})}catch(e){scrollTo(0,$)}";

        @SuppressLint("SetJavaScriptEnabled")
        @Override
        void make(Context c) {
            web = new WebView(c);
            web.setBackgroundColor(Color.WHITE);
            WebSettings s = web.getSettings();
            s.setJavaScriptEnabled(true);
            s.setAllowFileAccess(false);
            s.setAllowContentAccess(false);
            s.setDomStorageEnabled(false);
            if (needsTap) s.setMediaPlaybackRequiresUserGesture(true);
            // all of its page drawn, not only what was on the screen as it last drew: its picture is moved by the
            // canvas, the page not told (a page scrolled in from off the screen shows whole)
            s.setOffscreenPreRaster(true);
            bridge(web);
            web.setWebViewClient(new WebViewClient() {
                // no link followed; one its main frame would go to (a target=_blank's and a window.open's too: with
                // no window of another, the WebView has them go in this one) said to the app (leave), with whether a
                // person's gesture set it off, where UrlParts.leaveOk lets it be told (never its own host's)
                @Override
                public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                    if (request.isForMainFrame()) leftBy(request, "https://" + PAGE_HOST);
                    return true;
                }

                @Override
                public void onPageStarted(WebView view, String url, android.graphics.Bitmap favicon) {
                    pageStarted();
                }

                @Override
                public void onPageFinished(WebView view, String url) {
                    pageLoaded();
                    if (state == 0) {
                        state = 1;
                        framed = 1;
                        Host.log("view " + id + ": page loaded (" + bytes + " bytes of HTML)");
                    }
                    stood();
                    pageReady(view);
                    Host.requestFrame();
                }

                @Override
                public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
                    if (request.isForMainFrame()) {
                        state = -1;
                        Host.log("view " + id + ": the page failed: " + error.getDescription());
                        tell(-1);
                        Host.requestFrame();
                    }
                }

                // its page from its bytes, read as the WebView takes them; nothing else of its host (none is there)
                @Override
                public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
                    if (!PAGE_HOST.equals(request.getUrl().getHost())) return null;
                    if (!request.isForMainFrame()) return Site.text(404, "");
                    return new WebResourceResponse("text/html", "utf-8", 200, "OK", new LinkedHashMap<>(),
                            new ByteArrayInputStream(page));
                }
            });
            bytes = page.length;
            // (its frame is its rect: put moves and sizes it, nothing here)
            clip.addView(web, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
            web.loadUrl("https://" + PAGE_HOST + "/");
        }

        @Override
        void control(int op, double value) {
            if (op == 21) grabPage();
            else if (op == 23) cancelGrab();
        }

        @Override
        void destroy() {
            fileChoosers.cancelOwner(id);
            grab.close();
            if (web != null) {
                clip.removeView(web);
                web.destroy();
            }
            web = null;
        }
    }

    // ---- a site: a web view whose own host is answered by the app ----

    /**
     * A site served by the app (the app's preview of a service): a WebView at a host of
     * its own; every request it makes of that host is said to the app (`siteNext`, on the app's thread), which answers it
     * (`siteHead`, `siteChunk`s, `siteEnd`) from the station through the core while the WebView's thread waits here for
     * the head (a minute at most) and then reads the body as it comes. A body the page lets go of is said (`gone`). A
     * link to anywhere else is not followed, only said (`leave`). Scripts and DOM storage on, as the Android app's.
     * Request bodies are not handed over by a WebView: none here (the Android app's page script carries them). Its
     * cookies are the WebView's (CookieManager, for its host: a request's Cookie from there, an answer's Set-Cookie
     * kept there, as PreviewWeb.kt follow does), so the page's document.cookie is theirs too. A request whose head has
     * not come in `headWaitMs` is said `late` (the app answers it); an answer more of which waits for the page than
     * `backlog` is said `slow` and taken no more (the app ends it).
     */
    static final class Site extends NView {
        /** A site's own host, of the app's site name (siteName). */
        static volatile String HOST = "preview.mbui.invalid";
        static final Object END = new Object();
        /** Where one cookie ends in a Set-Cookie header holding several (an Expires date's comma is not followed by name=). */
        static final java.util.regex.Pattern COOKIES_JOINED = java.util.regex.Pattern.compile(",\\s*(?=[!#$%&'*+.^_`|~0-9A-Za-z-]+=)");
        final String start;
        final ConcurrentHashMap<Integer, Req> reqs = new ConcurrentHashMap<>();
        /** The app's settings (view_tell 3: ui's site_head_wait_ms, site_backlog_max). */
        volatile long headWaitMs = 60000, backlog = 32L << 20;
        final AtomicInteger nextReq = new AtomicInteger();
        volatile String path, title = "";
        volatile boolean back, forward, loading = true;
        float scale = 1;

        /** One request: its head once the app gives it, its body's pieces as they come, how much of it waits unread. */
        static final class Req {
            final int id;
            boolean headed, failed;
            int status;
            String error;
            final LinkedHashMap<String, String> headers = new LinkedHashMap<>();
            final LinkedBlockingQueue<Object> body = new LinkedBlockingQueue<>();
            final java.util.concurrent.atomic.AtomicLong waiting = new java.util.concurrent.atomic.AtomicLong();
            volatile boolean over;
            /** Its URL, for its cookies. */
            String url;

            Req(int id) {
                this.id = id;
            }
        }

        Site(int id, String start) {
            super(id, 3);
            this.start = start.isEmpty() ? "/" : start;
            this.path = this.start;
        }

        static String pathOf(Uri u) {
            String p = u.getEncodedPath();
            String q = u.getEncodedQuery();
            return (p == null || p.isEmpty() ? "/" : p) + (q != null ? "?" + q : "");
        }

        /** On the WebView's own thread: the request said to the app (its cookies with it), its head waited for. */
        WebResourceResponse answer(WebResourceRequest r) {
            Req q = new Req(nextReq.incrementAndGet());
            q.url = "https://" + HOST + pathOf(r.getUrl());
            reqs.put(q.id, q);
            boolean page = r.isForMainFrame();
            boolean cookied = false;
            org.json.JSONArray hs = new org.json.JSONArray();
            for (Map.Entry<String, String> h : r.getRequestHeaders().entrySet()) {
                if (h.getKey().equalsIgnoreCase("accept") && h.getValue().startsWith("text/html")) page = true;
                if (h.getKey().equalsIgnoreCase("cookie")) cookied = true;
                hs.put(new org.json.JSONArray().put(h.getKey()).put(h.getValue()));
            }
            if (!cookied) {
                String jar = CookieManager.getInstance().getCookie(q.url);
                if (jar != null && !jar.isEmpty()) hs.put(new org.json.JSONArray().put("Cookie").put(jar));
            }
            try {
                String asked = new org.json.JSONObject().put("req", q.id).put("method", r.getMethod())
                        .put("path", pathOf(r.getUrl())).put("headers", hs).put("page", page).toString();
                askApp(() -> said.add(asked));
            } catch (org.json.JSONException e) {
                reqs.remove(q.id);
                return text(500, e.toString());
            }
            // its head waited for as long as the app takes: past headWaitMs the app is told (`late`), which answers it
            long until = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(headWaitMs);
            boolean late = false;
            synchronized (q) {
                while (!q.headed && !q.failed && !closed) {
                    long left = until - System.nanoTime();
                    if (left <= 0 && !late) {
                        late = true;
                        say("{\"late\":" + q.id + "}");
                    }
                    try {
                        q.wait(late ? 250 : Math.min(250, TimeUnit.NANOSECONDS.toMillis(left) + 1));
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            }
            if (!q.headed) {
                reqs.remove(q.id);
                if (!q.failed) say("{\"gone\":" + q.id + "}");
                return text(502, q.failed ? q.error : "closed");
            }
            String type = null;
            for (Map.Entry<String, String> h : q.headers.entrySet()) if (h.getKey().equalsIgnoreCase("content-type")) type = h.getValue();
            if (type == null) type = "application/octet-stream";
            String mime = type.split(";")[0].trim();
            String charset = null;
            java.util.regex.Matcher m = java.util.regex.Pattern.compile("charset=([^;]+)").matcher(type);
            if (m.find()) charset = m.group(1).trim().replace("\"", "");
            int status = q.status >= 200 && q.status <= 599 && (q.status < 300 || q.status > 399) ? q.status : 200;
            boolean encoded = false;
            for (Map.Entry<String, String> h : q.headers.entrySet())
                if (h.getKey().equalsIgnoreCase("content-encoding") && !h.getValue().equalsIgnoreCase("identity")) encoded = true;
            Body body = new Body(this, q);
            body.events = mime.equals("text/event-stream") && !encoded;
            return new WebResourceResponse(mime, charset, status, reason(status), q.headers, body);
        }

        static String reason(int status) {
            return status >= 200 && status < 300 ? "OK" : status == 404 ? "Not Found" : status >= 500 ? "Error" : "Status";
        }

        /** Whether `url` is one of the site's own pages: an https address of HOST, no user, port none or 443. */
        private static boolean isOwnSiteUrl(Uri url) {
            return url != null
                    && "https".equalsIgnoreCase(url.getScheme())
                    && HOST.equalsIgnoreCase(url.getHost())
                    && (url.getPort() == -1 || url.getPort() == 443)
                    && url.getUserInfo() == null
                    && UrlParts.siteOwnHttpsUrl(url.toString(), HOST);
        }

        static WebResourceResponse text(int status, String message) {
            return new WebResourceResponse("text/plain", "utf-8", status, reason(status), new LinkedHashMap<>(),
                    new ByteArrayInputStream((message == null ? "" : message).getBytes(java.nio.charset.StandardCharsets.UTF_8)));
        }

        void head(int req, int status, String headers) {
            Req q = reqs.get(req);
            if (q == null) return;
            try {
                org.json.JSONArray a = new org.json.JSONArray(headers);
                CookieManager jar = CookieManager.getInstance();
                for (int i = 0; i < a.length(); i++) {
                    org.json.JSONArray h = a.getJSONArray(i);
                    String k = h.getString(0), v = h.getString(1);
                    q.headers.put(k, q.headers.containsKey(k) ? q.headers.get(k) + ", " + v : v);
                    // the service's cookies kept by the WebView (several may come joined in one header: each kept)
                    if (k.equalsIgnoreCase("set-cookie")) for (String one : COOKIES_JOINED.split(v)) jar.setCookie(q.url, one);
                }
            } catch (org.json.JSONException e) {
                Host.log("view " + id + ": a head's headers unread: " + e);
            }
            synchronized (q) {
                q.status = status;
                q.headed = true;
                q.notifyAll();
            }
        }

        void chunk(int req, byte[] data) {
            Req q = reqs.get(req);
            if (q == null || q.over || data.length == 0) return;
            // more of it waiting for the page than backlog: the app told (it ends it), none more taken
            if (q.waiting.addAndGet(data.length) > backlog) {
                q.over = true;
                say("{\"slow\":" + q.id + "}");
                return;
            }
            q.body.add(data);
        }

        void end(int req, String error) {
            Req q = reqs.remove(req);
            if (q == null) return;
            synchronized (q) {
                if (!q.headed) {
                    q.failed = true;
                    q.error = error.isEmpty() ? "no answer" : error;
                    q.notifyAll();
                    return;
                }
            }
            q.body.add(error.isEmpty() ? END : new IOException(error));
        }

        String state() {
            try {
                return new org.json.JSONObject().put("path", path).put("back", back).put("forward", forward)
                        .put("loading", loading).put("title", title).put("cookies", true).toString();
            } catch (org.json.JSONException e) {
                return null;
            }
        }

        /** Where the page is now, its history, whether it loads: on the main thread. */
        void moved(WebView w, Boolean busy) {
            String url = w.getUrl();
            if (url != null) {
                Uri u = Uri.parse(url);
                path = HOST.equals(u.getHost()) ? pathOf(u) : url;
            }
            back = w.canGoBack();
            forward = w.canGoForward();
            if (busy != null) loading = busy;
            String t = w.getTitle();
            title = t == null ? "" : t;
            Host.requestFrame();
        }

        @SuppressLint("SetJavaScriptEnabled")
        @Override
        void make(Context c) {
            web = new WebView(c);
            web.setBackgroundColor(Color.WHITE);
            WebSettings st = web.getSettings();
            st.setJavaScriptEnabled(true);
            st.setDomStorageEnabled(true);
            st.setAllowFileAccess(false);
            st.setAllowContentAccess(false);
            // (all of its page drawn, as a page's: its picture is moved by the canvas)
            st.setOffscreenPreRaster(true);
            CookieManager.getInstance().setAcceptCookie(true);
            if (!unbridged) bridge(web);
            web.setWebChromeClient(new WebChromeClient() {
                @Override
                public boolean onJsAlert(WebView view, String url, String message, android.webkit.JsResult result) {
                    result.cancel();
                    return true;
                }

                @Override
                public boolean onJsConfirm(WebView view, String url, String message, android.webkit.JsResult result) {
                    result.cancel();
                    return true;
                }

                @Override
                public boolean onJsPrompt(WebView view, String url, String message, String defaultValue, android.webkit.JsPromptResult result) {
                    result.cancel();
                    return true;
                }

                @Override
                public boolean onJsBeforeUnload(WebView view, String url, String message, android.webkit.JsResult result) {
                    result.cancel();
                    return true;
                }

                @Override
                public boolean onShowFileChooser(WebView view, ValueCallback<Uri[]> filePathCallback, FileChooserParams fileChooserParams) {
                    if (closed) {
                        if (filePathCallback != null) filePathCallback.onReceiveValue(null);
                        return true;
                    }
                    return showFileChooser(id, filePathCallback, fileChooserParams);
                }

                // (its camera/microphone requests: from its own host alone (`https://<HOST>`, a frame of another origin
                // in it denied), told as `site://svc`, where the app asked, `media_ask`; else denied)
                @Override
                public void onPermissionRequest(android.webkit.PermissionRequest request) {
                    if (request == null) return;
                    Uri o = request.getOrigin();
                    boolean own = o != null && "https".equals(o.getScheme()) && HOST.equalsIgnoreCase(o.getHost())
                            && (o.getPort() == -1 || o.getPort() == 443) && o.getUserInfo() == null;
                    if (!own) {
                        request.deny();
                        return;
                    }
                    askMedia(request, "site://svc");
                }

                @Override
                public void onPermissionRequestCanceled(android.webkit.PermissionRequest request) {
                    mediaCanceled(request);
                }
            });
            web.setWebViewClient(new WebViewClient() {
                @Override
                public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                    // (what is done: SitePolicy.navAction, an unbridged site's and a bridged one's; an unbridged
                    // site's frames only its own host's https addresses, about:blank, about:srcdoc and blob:. A
                    // bridged site's frames show what they like, its page itself stays the site; a target=_blank's
                    // and a window.open's too: with no window of another, the WebView has them go in this one)
                    Uri url = request.getUrl();
                    String u = url == null ? null : url.toString();
                    SitePolicy.Nav act = SitePolicy.navAction(unbridged, url != null, request.isForMainFrame(),
                            isOwnSiteUrl(url), UrlParts.siteUnbridgedLocalUrl(u),
                            url != null && HOST.equalsIgnoreCase(url.getHost())
                                    && ("https".equalsIgnoreCase(url.getScheme()) || "http".equalsIgnoreCase(url.getScheme())),
                            url != null && "about".equalsIgnoreCase(url.getScheme()));
                    if (act == SitePolicy.Nav.ALLOW) return false;
                    if (unbridged && url != null)
                        Host.log("view " + id + ": unbridged site navigation to " + UrlParts.said(u) + " stopped");
                    if (act == SitePolicy.Nav.LEAVE_APP) leftBy(request, "https://" + HOST);
                    return true;
                }

                @Override
                public void doUpdateVisitedHistory(WebView view, String url, boolean isReload) {
                    moved(view, null);
                }

                @Override
                public void onPageStarted(WebView view, String url, android.graphics.Bitmap favicon) {
                    // (a new page: its pending media requests denied, withdrawn)
                    denyPendingMedia(true);
                    pageStarted();
                    moved(view, true);
                }

                @Override
                public boolean onRenderProcessGone(WebView view, android.webkit.RenderProcessGoneDetail detail) {
                    // (its page's process gone: its pending media requests denied, withdrawn; what follows as before)
                    denyPendingMedia(true);
                    return super.onRenderProcessGone(view, detail);
                }

                @Override
                public void onPageFinished(WebView view, String url) {
                    pageLoaded();
                    if (state == 0) {
                        state = 1;
                        framed = 1;
                        Host.log("view " + id + ": site page loaded (a path of "
                                + (path == null ? 0 : path.length()) + ")");
                    }
                    stood();
                    pageReady(view);
                    moved(view, false);
                }

                @Override
                public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
                    if (request.isForMainFrame() && state == 0) {
                        Host.log("view " + id + ": the site's page failed: " + error.getDescription());
                        tell(-1);
                    }
                }

                @Override
                public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
                    // (what is done: SitePolicy.interceptAction. An unbridged site: no request of its leaves the
                    // device, a frame's first load included, which shouldOverrideUrlLoading is not asked of: its own
                    // host's answered, about: and blob: its page's own, any other refused. A bridged one: its own
                    // host's answered, any other the WebView's)
                    Uri url = request == null ? null : request.getUrl();
                    switch (SitePolicy.interceptAction(unbridged, url != null, isOwnSiteUrl(url),
                            url != null && UrlParts.siteUnbridgedLocalUrl(url.toString()),
                            url != null && HOST.equals(url.getHost()))) {
                        case ANSWER:
                            return answer(request);
                        case DENY_403:
                            return text(403, "");
                        default:
                            return null;
                    }
                }
            });
            clip.addView(web, new FrameLayout.LayoutParams(0, 0));
            web.loadUrl("https://" + HOST + start);
        }

        @Override
        void moved() {
            if (web == null) return;
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) web.getLayoutParams();
            // laid out at its rect over its scale, drawn at its scale from its top left (its frame's: the frame is its
            // rect, put moves it)
            int w = Math.round(at[2] / scale), h = Math.round(at[3] / scale);
            if (p.leftMargin != 0 || p.topMargin != 0 || p.width != w || p.height != h) {
                p.leftMargin = 0;
                p.topMargin = 0;
                p.width = w;
                p.height = h;
                web.setLayoutParams(p);
            }
            web.setPivotX(0);
            web.setPivotY(0);
            web.setScaleX(scale);
            web.setScaleY(scale);
        }

        @Override
        void control(int op, double value) {
            if (op == 21) {
                grabPage();
                return;
            }
            if (op == 23) {
                cancelGrab();
                return;
            }
            if (web == null) return;
            switch (op) {
                case 5: if (web.canGoBack()) web.goBack(); break;
                case 6: if (web.canGoForward()) web.goForward(); break;
                case 7: web.reload(); break;
                case 12: web.stopLoading(); break;
                case 8:
                    if (value > 0) {
                        scale = (float) value;
                        moved();
                    }
                    break;
                default: break;
            }
        }

        @Override
        void destroy() {
            fileChoosers.cancelOwner(id);
            denyPendingMedia(false);
            grab.close();
            for (Req q : reqs.values()) {
                synchronized (q) {
                    q.failed = true;
                    q.error = "closed";
                    q.notifyAll();
                }
                q.body.add(END);
            }
            reqs.clear();
            if (web != null) {
                clip.removeView(web);
                web.destroy();
            }
            web = null;
        }
    }

    // ---- a browser: the open web, untrusted ----

    /**
     * A browser's view of the open web (kind 5: ui's NativeView::browser): a WebView at an http(s) address, nothing of the
     * app's in its page (no bridge, no script of the app's, no request answered by it). Its page goes only to http(s)
     * addresses: the device's files, javascript:, data: and blob: stopped, another scheme (mailto:, tel:, intent:, an
     * app's) said to the app (`leave`), not followed. A new window it asks for opens in it (multiple windows off: the
     * WebView loads target=_blank and window.open's address itself, through the same rule), or, where the app asked to
     * be told of them (`open_tab`), is told to the app as a tab to open (NewWindows: never shown, nothing loaded in
     * it). No download is ever written: one is told to the app where it asked (`download`, DownloadNames). How far its
     * load has come is said in its state (`progress`); `bg` is what it shows before and around its page. Why its last
     * page did not load (offline, a certificate, a refused address) is said in its state (`error`), not a blank page.
     * Its cookies and storage are a WebView profile's of its partition's own (Profiles: AndroidX WebKit's
     * MULTI_PROFILE, where the app has it and the system's WebView does; one kept on the device for a named partition
     * asked to keep it, `persistent`), none of another partition's nor the app's sites'; where there is none, one of
     * the default partition keeps the app's WebView's (one store for an app: shared with its sites', not the system
     * browser's), and one of any other opens no page (fail-closed: its `error` says why). A main frame going into one of
     * its zones (leave_zones) is not loaded but said as a link left by, as another scheme is, with whether a person's
     * gesture set it off (a redirect: the navigation's it redirects).
     */
    static final class Browser extends NView {
        final String start;
        final String partition;
        final String[] zones;
        /** Its settings past its partition and zones (BrowserSettings: `persistent`, `open_tab`, `download`, `bg`). */
        final BrowserSettings settings;
        /** (main thread) Its WebView profile's name (null: the app's WebView's own). */
        String profile;
        /** (main thread) The new windows its page asks for, where the app is told of them (`open_tab`). */
        final NewWindows windows = new NewWindows(Host.main);
        /** (main thread) What its WebView shows before and around its page (Android's 0xAARRGGBB). */
        int bg;
        /** (main thread) What its page was last asked to find ("" none). */
        String finding = "";
        /** How far its page's load has come (0 to 1), as its WebView says it. */
        volatile double progress;
        /** How many times its partition had been dropped as it was opened (dropGens): one dropped since makes none. */
        final int boundGen;
        /** (main thread) Whether its WebView may load a page: made, its profile ready (Profiles.prepare). */
        boolean loadable;
        /** (main thread) Its first load stopped (stop_loading) before it could begin: none begun till another asked. */
        boolean loadStopped;
        /** (main thread) An address the app asked for before its WebView was made: loaded in place of `start`. */
        String pending;
        /**
         * (main thread) Why it loads no page at all (its partition dropped before it opened, none it may be kept in
         * here, or its page's process gone with its WebView), null while it may: said again, never cleared, whatever
         * the app asks of it after (an address, a reload).
         */
        PageError refused;
        /** The document on screen and the failure standing (`page_at`, `page_error`). */
        final PageLoad doc = new PageLoad();
        volatile String title = "", icon = "";
        /** (main thread) The address the app last asked for. */
        String asked;
        volatile boolean back, forward, loading = true;
        float scale = 1;

        static final class ScrollWebView extends WebView {
            ScrollWebView(Context context) {
                super(context);
            }

            int verticalScrollRange() {
                return computeVerticalScrollRange();
            }
        }

        private final BrowserScrollState scrollState = new BrowserScrollState();
        private final BrowserBottomInsetState bottomInsetState = new BrowserBottomInsetState();
        private final BrowserBottomInsetState.Sink bottomInsetSink = script -> {
            if (!closed && web != null) web.evaluateJavascript(script, null);
        };
        private final BrowserSnapshotState snapshotState = new BrowserSnapshotState();
        private final BrowserSnapshotState.Sink snapshotSink = (reqId, pngBytes) -> {
            boolean ok = pngBytes != null && pngBytes.length > 0;
            Native.postWithData("system", BrowserSnapshotState.resultJson(reqId, ok), ok ? pngBytes : null);
            Host.requestFrame();
        };
        private boolean scrollFlushScheduled;
        private final Choreographer.FrameCallback scrollFlushCallback = this::onScrollFlush;

        private void onScrollFlush(long frameTimeNanos) {
            scrollFlushScheduled = false;
            scrollState.flush(scrollSink);
        }
        private final BrowserScrollState.Sink scrollSink = new BrowserScrollState.Sink() {
            @Override
            public void emit(double y, double contentHeight, double viewportHeight, boolean dragging) {
                if (closed) return;
                try {
                    org.json.JSONObject s = new org.json.JSONObject()
                            .put("y", y)
                            .put("content_height", contentHeight)
                            .put("viewport_height", viewportHeight)
                            .put("dragging", dragging);
                    say(new org.json.JSONObject().put("scroll", s).toString());
                } catch (org.json.JSONException ignored) {
                }
            }

            @Override
            public void scheduleFlush() {
                if (closed || scrollFlushScheduled) return;
                scrollFlushScheduled = true;
                Choreographer.getInstance().postFrameCallback(scrollFlushCallback);
            }

            @Override
            public void cancelFlush() {
                if (!scrollFlushScheduled) return;
                scrollFlushScheduled = false;
                Choreographer.getInstance().removeFrameCallback(scrollFlushCallback);
            }
        };

        private float scrollDensity() {
            if (Host.view != null && Host.view.density > 0f) return Host.view.density;
            if (web != null && web.getResources() != null && web.getResources().getDisplayMetrics() != null) {
                float d = web.getResources().getDisplayMetrics().density;
                if (d > 0f) return d;
            }
            return 1f;
        }

        private double scrollContentHeightDp(WebView w, float density, float sc, double viewportDp) {
            double s = sc > 0f ? (double) sc : 1.0;
            double rangeDp = (w instanceof ScrollWebView)
                    ? BrowserScrollState.pxToScreenDp(((ScrollWebView) w).verticalScrollRange(), density, sc)
                    : (w.getContentHeight() * s);
            return Math.max(viewportDp, rangeDp);
        }

        void cancelScrollDrag() {
            if (!settings.scroll || closed || web == null) return;
            float d = scrollDensity();
            float s = scale > 0f ? scale : 1f;
            double vh = BrowserScrollState.pxToScreenDp(web.getHeight(), d, s);
            double ch = scrollContentHeightDp(web, d, s, vh);
            double y = BrowserScrollState.pxToScreenDp(web.getScrollY(), d, s);
            scrollState.onTouchEnd(y, ch, vh, scrollSink);
        }

        void observeTouch(MotionEvent e) {
            if (!settings.scroll || closed || web == null) return;
            int act = e.getActionMasked();
            if (act == MotionEvent.ACTION_DOWN) {
                scrollState.onTouchDown();
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                cancelScrollDrag();
            }
        }

        // WebChromeClient gives us a URL but no reliable frame identity.
        final java.util.HashMap<Integer, android.webkit.JsResult> dialogs = new java.util.HashMap<>();
        int dialogSeq;

        boolean askDialog(String kind, String url, String message, String initial, android.webkit.JsResult result) {
            // Browser previously inherited WebChromeClient's default. Site has
            // its own unconditional cancellation handlers and stays separate.
            if (!settings.dialogAsk && !closed && web != null) return false;
            if (closed || web == null || dialogs.size() >= 64 || dialogSeq == Integer.MAX_VALUE
                    || (url != null && url.length() > 16384) || (message != null && message.length() > 16384)
                    || (initial != null && initial.length() > 16384)) {
                result.cancel();
                return true;
            }
            int ask = ++dialogSeq;
            try {
                String event = new org.json.JSONObject().put("dialog_ask", ask).put("kind", kind)
                        .put("url", url == null ? "" : url).put("main_frame", false)
                        .put("message", message == null ? "" : message)
                        .put("default", initial == null ? "" : initial).toString();
                dialogs.put(ask, result);
                say(event);
            } catch (org.json.JSONException e) {
                result.cancel();
            }
            return true;
        }

        void answerDialog(BrowserSettings.DialogAnswer answer) {
            android.webkit.JsResult result = dialogs.remove(answer.ask);
            if (result == null) return;
            if (closed || !answer.accept) result.cancel();
            else if (result instanceof android.webkit.JsPromptResult)
                ((android.webkit.JsPromptResult) result).confirm(answer.text);
            else result.confirm();
        }

        void dismissDialogs(boolean notify) {
            if (dialogs.isEmpty()) return;
            java.util.ArrayList<android.webkit.JsResult> pending = new java.util.ArrayList<>(dialogs.values());
            dialogs.clear();
            if (notify && !closed) say("{\"dialog_gone\":0}");
            for (android.webkit.JsResult result : pending) result.cancel();
        }

        Browser(int id, String url, BrowserSettings settings) {
            super(id, 5);
            this.start = url;
            this.asked = url;
            this.settings = settings;
            this.mediaAsk = settings.mediaAsk;
            this.partition = settings.partition;
            this.zones = settings.zones;
            this.bg = settings.hasBg ? BrowserSettings.argb(settings.bg) : Color.WHITE;
            this.boundGen = dropGens.getOrDefault(this.partition, 0);
        }

        /** Its background from now on (main thread): before and around its page, no white flash of a dark app's. */
        void background(int argb) {
            bg = argb;
            if (web != null) web.setBackgroundColor(argb);
        }

        /**
         * Its page searched (main thread; `t` "f" or "b" then what to find, "" its end): the next match (or the one
         * before) where it is what was looked for last, else its first; the WebView's own find, case not minded,
         * wrapping round.
         */
        void find(String t) {
            if (web == null) return;
            if (t.isEmpty()) {
                finding = "";
                web.clearMatches();
                return;
            }
            String q = t.substring(1);
            if (q.isEmpty()) return;
            if (q.equals(finding)) {
                web.findNext(t.charAt(0) != 'b');
            } else {
                finding = q;
                web.findAllAsync(q);
            }
        }

        /**
         * A new window its page asked for, its address learnt (NewWindows): told to the app as a tab, or left by.
         * `inputAge` and `inputSeq`: a person's own input as the window was asked for, not as its address came.
         */
        void newWindow(String u, boolean gesture, long inputAge, long inputSeq) {
            Uri p = Uri.parse(u);
            String r = ruleOf(p);
            String sc = p.getScheme() == null ? "" : p.getScheme().toLowerCase(java.util.Locale.ROOT);
            if ("go".equals(r) && ("http".equals(sc) || "https".equals(sc))) {
                try {
                    say(new org.json.JSONObject().put("open_tab", u).put("gesture", gesture)
                            .put("input_age_ms", inputAge).put("input_seq", inputSeq).toString());
                } catch (org.json.JSONException ignored) {
                }
                Host.log("view " + id + ": browser new window told as a tab (" + sc + ")"
                        + (gesture ? " (gesture)" : ""));
            } else if ("leave".equals(r)) {
                leave(u, gesture);
            } else {
                Host.log("view " + id + ": browser new window to a " + r + " address not told");
            }
        }

        /** A download its page set off (none written): told to the app where it asked, an http(s) address alone. */
        void download(String u, String disposition) {
            String name = DownloadNames.told(u, disposition);
            Host.log("view " + id + ": browser download not written" + (name != null ? ", told" : ""));
            if (name == null) return;
            try {
                say(new org.json.JSONObject().put("download", u).put("name", name).toString());
            } catch (org.json.JSONException ignored) {
            }
        }

        /** Canonical origin (`scheme://host[:port]`, default ports 80/443 omitted) for a validated http(s) URI. */
        static String originOf(Uri u) {
            if (u == null) return "";
            String sc = u.getScheme() == null ? "" : u.getScheme().toLowerCase(java.util.Locale.ROOT);
            String host = u.getHost();
            if ((!"http".equals(sc) && !"https".equals(sc)) || host == null || host.isEmpty()) return "";
            String h = host.toLowerCase(java.util.Locale.ROOT);
            if (h.indexOf(':') >= 0 && !h.startsWith("[")) h = "[" + h + "]";
            int port = u.getPort();
            boolean def = port <= 0 || ("http".equals(sc) && port == 80) || ("https".equals(sc) && port == 443);
            return def ? (sc + "://" + h) : (sc + "://" + h + ":" + port);
        }

        /** Whether `p` may name a partition: UrlParts.partitionOk's. */
        static boolean partitionOk(String p) {
            return UrlParts.partitionOk(p);
        }

        /** What its main frame does going to `u`: rule's, but "leave" for an http(s) address in one of its zones. */
        String ruleOf(Uri u) {
            String r = rule(u);
            return "go".equals(r) && inZones(u.toString(), zones) ? "leave" : r;
        }

        /** A link left by (not followed), said to the app with whether a person's gesture set it off. */
        void leave(String u, boolean gesture) {
            try {
                say(new org.json.JSONObject().put("leave", u).put("gesture", gesture).toString());
            } catch (org.json.JSONException ignored) {
            }
            Host.log("view " + id + ": browser left by a link" + (gesture ? " (gesture)" : ""));
        }

        /** Whether the address `u` is in one of `zones`: UrlParts.inZones's. */
        static boolean inZones(String u, String[] zones) {
            return UrlParts.inZones(u, zones);
        }

        /** What its page does going to `u`: "go", "file", "stop" or "leave". */
        static String rule(Uri u) {
            String sc = u.getScheme() == null ? "" : u.getScheme().toLowerCase(java.util.Locale.ROOT);
            if (("http".equals(sc) || "https".equals(sc)) && u.getHost() != null && !u.getHost().isEmpty()) return "go";
            if ("about".equals(sc)) return "about:blank".equalsIgnoreCase(u.toString()) ? "go" : "stop";
            if ("file".equals(sc)) return "file";
            if (sc.isEmpty() || "javascript".equals(sc) || "data".equals(sc) || "blob".equals(sc) || "content".equals(sc)
                    || "http".equals(sc) || "https".equals(sc)) return "stop";
            return "leave";
        }

        /** Whether the app may send it to `u` (open, load): an http(s) address with a host, no space or backslash in it. */
        static boolean addressOk(String u) {
            if (u == null || u.isEmpty()) return false;
            for (int i = 0; i < u.length(); i++) {
                char c = u.charAt(i);
                if (c <= 0x20 || c == 0x7f || c == '\\') return false;
            }
            String l = u.toLowerCase(java.util.Locale.ROOT);
            if (!l.startsWith("http://") && !l.startsWith("https://")) return false;
            Uri p = Uri.parse(u);
            // (a host not empty, no user or password in it, a port all digits)
            String auth = p.getEncodedAuthority();
            if (auth == null || auth.isEmpty() || auth.indexOf('@') >= 0) return false;
            String host = p.getHost();
            if (host == null || host.isEmpty() || host.equals("[]")) return false;
            // (its port after its host's first colon, a bracketed IPv6 host's after its bracket: a name or an IPv4
            // address has no colon in it)
            int close = auth.startsWith("[") ? auth.indexOf(']') : -1;
            if (auth.startsWith("[") && close < 2) return false;
            int colon = auth.indexOf(':', close + 1);
            if (close >= 0 && close + 1 < auth.length() && colon != close + 1) return false;
            if (colon >= 0) {
                for (int i = colon + 1; i < auth.length(); i++) if (!Character.isDigit(auth.charAt(i))) return false;
            }
            return "go".equals(rule(p));
        }

        String state() {
            PageError e = doc.error;
            try {
                return new org.json.JSONObject().put("path", doc.url).put("back", back).put("forward", forward)
                        .put("loading", loading).put("title", title).put("icon", icon).put("error", e.why)
                        .put("error_kind", e.kind).put("error_url", e.url).put("progress", progress)
                        .toString();
            } catch (org.json.JSONException bad) {
                return null;
            }
        }

        /** The address its page is at, or was to be at first. */
        String at() {
            return doc.url.isEmpty() ? asked : doc.url;
        }

        /** Its history, whether it loads, its title now: on the main thread. */
        void moved(WebView w, Boolean busy) {
            back = w.canGoBack();
            forward = w.canGoForward();
            if (busy != null) loading = busy;
            String t = w.getTitle();
            title = t == null ? "" : t;
            Host.requestFrame();
        }

        void failed(PageError e) {
            icon = "";
            doc.error = e;
            loading = false;
            Host.log("view " + id + ": browser page failed: " + e.why);
            if (state == 0) {
                state = 1;
                stood();
            }
            tell(1);
            Host.requestFrame();
        }

        /** Whether the app asked for a bridge (`said`: `bridge`; a preload script): scripts of the app's run in it. */
        boolean bridged() {
            return settings.bridge || !settings.preload.isEmpty();
        }

        /**
         * Its bridge given to `w` before anything loads (main thread): AndroidX WebKit's WebMessageListener
         * (`invarHostPort`, every frame) behind `window.invarHost.post` where `bridge` was asked, each word told with the
         * frame's origin and whether it is the main frame as the WebView gives them (`sourceOrigin`, `isMainFrame`),
         * and its preload, a document-start script of its own after invarHost's (in the order added; its own first
         * statement its own, a "use strict" kept), in every frame. False where the system's WebView has not those
         * (none of it given).
         */
        boolean bridgeTo(WebView w) {
            boolean listen = settings.bridge;
            if (listen && !androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.WEB_MESSAGE_LISTENER))
                return false;
            if (!androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.DOCUMENT_START_SCRIPT))
                return false;
            java.util.Set<String> every = java.util.Collections.singleton("*");
            if (listen) {
                // (text alone: a binary message's getData() throws, so its type is asked first and any other dropped)
                androidx.webkit.WebViewCompat.addWebMessageListener(w, "invarHostPort", every,
                        (view, message, sourceOrigin, isMainFrame, reply) -> {
                            if (message.getType() != androidx.webkit.WebMessageCompat.TYPE_STRING) return;
                            pageSaid(message.getData(), sourceOrigin, isMainFrame);
                        });
                androidx.webkit.WebViewCompat.addDocumentStartJavaScript(w,
                        // (what it calls taken before a script of the page's can stand in for it, and strict: web_host_bridge.h)
                        "(function(w,S){'use strict';var h=invarHostPort,s=h.postMessage.bind(h);"
                                + "w.invarHost={post:function(t){s(typeof t==='string'?t:S(t))}}})(window,String);", every);
            }
            if (!settings.preload.isEmpty())
                androidx.webkit.WebViewCompat.addDocumentStartJavaScript(w, settings.preload, every);
            return true;
        }

        /** What a frame of its page said (main thread): told with its origin as the WebView gives it ("null" none). */
        void pageSaid(String text, Uri sourceOrigin, boolean mainFrame) {
            if (closed || text == null || !settings.bridge) return;
            String origin = originOf(sourceOrigin);
            try {
                // (with how long ago a person's own input last reached it: none of a script's counted; -1 none yet)
                long age = inputAge();
                say(new org.json.JSONObject().put("said", text).put("origin", origin.isEmpty() ? "null" : origin)
                        .put("main_frame", mainFrame).put("input_age_ms", age).toString());
            } catch (org.json.JSONException e) {
                return;
            }
            there = true;
            runScripts();
        }

        /** It loads no page at all (`why`): said as its error, and again whatever the app asks of it after. */
        void refuse(String why) {
            refuse(PageError.loadFailed(why, asked));
        }

        void refuse(PageError e) {
            refused = e;
            if (clip != null) clip.sayNext = false;
            if (picture != null) picture.suppress();
            failed(e);
        }

        @SuppressLint("SetJavaScriptEnabled")
        @Override
        void make(Context c) {
            // (its own profile, before anything else of its WebView is asked: none where there is no such thing, and then
            // a partition of its own opens no page)
            // (its partition dropped since it was opened, while it waited to be made (the window's first focus, the
            // cookies of a run cleared): made in none, neither the old data's nor the new's)
            if (dropGens.getOrDefault(partition, 0) != boundGen) {
                Host.log("view " + id + ": browser refused: its partition was dropped before it opened");
                refuse("its partition was dropped before it opened");
                return;
            }
            BrowserProfiles.Where where = Profiles.where(partition);
            boolean apart = where == BrowserProfiles.Where.PROFILE;
            if (where == BrowserProfiles.Where.APP_STORE) defaultOpened = true;
            if (where == BrowserProfiles.Where.REFUSED) {
                Host.log("view " + id + ": browser refused: this system's WebView cannot keep a partition apart");
                refuse("this system's WebView cannot keep the browser's data apart from the app's other web views");
                return;
            }
            web = new ScrollWebView(c);
            if (apart) {
                profile = Profiles.use(web, partition, settings.persistent);
                // (profiles here but this one not set: none opened, the default partition's neither, never the app's
                // own WebView store in its place)
                if (profile == null) {
                    web.destroy();
                    web = null;
                    refuse("this system's WebView cannot keep the browser's data apart from the app's other web views");
                    return;
                }
            }
            web.setBackgroundColor(bg);
            WebSettings st = web.getSettings();
            st.setJavaScriptEnabled(true);
            st.setDomStorageEnabled(true);
            st.setAllowFileAccess(false);
            st.setAllowContentAccess(false);
            // (a new window its page asks for: loaded in this view, as a link followed, where the app is not told of
            // them; else handed to NewWindows, which only learns its address. Never opened by a script on its own.)
            st.setSupportMultipleWindows(settings.openTab);
            st.setJavaScriptCanOpenWindowsAutomatically(false);
            st.setMixedContentMode(WebSettings.MIXED_CONTENT_NEVER_ALLOW);
            if (android.os.Build.VERSION.SDK_INT >= 26) st.setSafeBrowsingEnabled(true);
            // (all of its page drawn, as a page's: its picture is moved by the canvas)
            st.setOffscreenPreRaster(true);
            if (!settings.userAgentApp.isEmpty()) {
                String baseUa = st.getUserAgentString();
                st.setUserAgentString((baseUa == null || baseUa.isEmpty())
                        ? settings.userAgentApp
                        : (baseUa + " " + settings.userAgentApp));
            }
            // (its bridge, only where the app asked for one; where this system's WebView cannot give it as asked, the
            // view loads no page at all, never one without it)
            if (bridged() && !bridgeTo(web)) {
                web.destroy();
                web = null;
                Host.log("view " + id + ": browser refused: this system's WebView cannot bridge its page");
                refuse("this system's WebView cannot give the browser's page its bridge");
                return;
            }
            web.setWebChromeClient(new android.webkit.WebChromeClient() {
                @Override
                public boolean onJsAlert(WebView view, String url, String message, android.webkit.JsResult result) {
                    return askDialog("alert", url, message, "", result);
                }

                @Override
                public boolean onJsConfirm(WebView view, String url, String message, android.webkit.JsResult result) {
                    return askDialog("confirm", url, message, "", result);
                }

                @Override
                public boolean onJsPrompt(WebView view, String url, String message, String initial, android.webkit.JsPromptResult result) {
                    return askDialog("prompt", url, message, initial, result);
                }

                @Override
                public void onReceivedTitle(WebView view, String t) {
                    moved(view, null);
                }

                @Override
                public void onReceivedTouchIconUrl(WebView view, String u, boolean precomposed) {
                    if (closed || u == null || u.length() > 2048 || !addressOk(u)) return;
                    if (!u.equals(icon)) {
                        icon = u;
                        Host.requestFrame();
                    }
                }

                @Override
                public void onPermissionRequest(android.webkit.PermissionRequest request) {
                    if (request == null) return;
                    Uri originUri = request.getOrigin();
                    String rawOrigin = originUri == null ? "" : originUri.toString();
                    String origin = addressOk(rawOrigin) ? originOf(originUri) : "";
                    if (origin.isEmpty() || !addressOk(origin)) {
                        request.deny();
                        return;
                    }
                    askMedia(request, origin);
                }

                @Override
                public void onPermissionRequestCanceled(android.webkit.PermissionRequest request) {
                    mediaCanceled(request);
                }

                @Override
                public void onProgressChanged(WebView view, int p) {
                    progress = Math.max(0, Math.min(100, p)) / 100.0;
                    Host.requestFrame();
                }

                @Override
                public boolean onCreateWindow(WebView view, boolean dialog, boolean gesture, android.os.Message msg) {
                    if (!settings.openTab || closed) return false;
                    // (its address comes later: a person may have pressed again by then)
                    InputMark.Told told = input.asked(android.os.SystemClock.uptimeMillis(), Browser.this::newWindow);
                    String in = profile;
                    NewWindows.Prepare put = in == null ? null : w -> Profiles.set(w, in);
                    return windows.take(view, gesture, msg, put, told::told);
                }

                @Override
                public boolean onShowFileChooser(WebView view, ValueCallback<Uri[]> filePathCallback, FileChooserParams fileChooserParams) {
                    if (closed) {
                        if (filePathCallback != null) filePathCallback.onReceiveValue(null);
                        return true;
                    }
                    return showFileChooser(id, filePathCallback, fileChooserParams);
                }
            });
            // (no download is ever written: none started where the app asked nothing (a WebView with no listener starts
            // none), only told where it asked)
            if (settings.download) {
                web.setDownloadListener((u, agent, disposition, mime, length) -> download(u, disposition));
            }
            web.setFindListener((at, matches, done) -> {
                if (done) Host.log("view " + id + ": browser find: " + matches + " found");
            });
            if (settings.scroll) {
                web.setOnScrollChangeListener((v, scrollX, scrollY, oldScrollX, oldScrollY) -> {
                    if (closed || web == null) return;
                    float d = scrollDensity();
                    float s = scale > 0f ? scale : 1f;
                    double vh = BrowserScrollState.pxToScreenDp(web.getHeight(), d, s);
                    double ch = scrollContentHeightDp(web, d, s, vh);
                    double y = BrowserScrollState.pxToScreenDp(scrollY, d, s);
                    scrollState.onScroll(y, ch, vh, scrollSink);
                });
            }
            web.setWebViewClient(new WebViewClient() {
                @Override
                public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                    // a frame in its page loads what its page has it load, but none of the device's files
                    if (!request.isForMainFrame()) return "file".equals(rule(request.getUrl()));
                    String r = ruleOf(request.getUrl());
                    // (a person's gesture as the WebView says it of this request itself, a redirect's too; nothing taken
                    // over from a navigation before)
                    boolean gesture = request.hasGesture();
                    if ("go".equals(r)) return false;
                    if ("leave".equals(r)) {
                        leave(request.getUrl().toString(), gesture);
                    } else {
                        Host.log("view " + id + ": browser navigation to a " + r + " address stopped");
                    }
                    return true;
                }

                @Override
                public void doUpdateVisitedHistory(WebView view, String u, boolean isReload) {
                    doc.committed(u);
                    moved(view, null);
                }

                @Override
                public void onPageStarted(WebView view, String u, android.graphics.Bitmap favicon) {
                    // (its main frame going into one of its zones by a way the WebView asks nothing of: the app's own
                    // load, a POST: stopped as its load starts, its request maybe sent already, and left by with no
                    // gesture, as the WebView says none of it here)
                    if (u != null && inZones(u, zones)) {
                        view.stopLoading();
                        leave(u, false);
                        return;
                    }
                    dismissDialogs(true);
                    denyPendingMedia(true);
                    icon = "";
                    bottomInsetState.onPageStarted();
                    boolean loads = doc.started(u);
                    if (loads) pageStarted();
                    moved(view, loads ? true : null);
                }

                @Override
                public void onPageCommitVisible(WebView view, String u) {
                    bottomInsetState.onPageReady(bottomInsetSink);
                }

                @Override
                public void onPageFinished(WebView view, String u) {
                    doc.finished(u);
                    if (profile != null) Profiles.flush(profile);
                    bottomInsetState.onPageReady(bottomInsetSink);
                    pageLoaded();
                    if (state == 0) {
                        state = 1;
                        framed = 1;
                        Host.log("view " + id + ": browser page loaded");
                    }
                    stood();
                    pageReady(view);
                    moved(view, false);
                }

                @Override
                public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError e) {
                    if (request.isForMainFrame()) {
                        PageError f = doc.failed(String.valueOf(e.getDescription()), request.getUrl().toString());
                        if (f == null) return;
                        failed(f);
                        moved(view, false);
                    }
                }

                @Override
                public void onReceivedSslError(WebView view, android.webkit.SslErrorHandler h, android.net.http.SslError e) {
                    h.cancel();
                    failed(PageError.loadFailed("the site's certificate was refused", e.getUrl()));
                }

                @Override
                public boolean onRenderProcessGone(WebView view, android.webkit.RenderProcessGoneDetail detail) {
                    // (its page's process gone: said, not a blank page; this WebView is done for, the app closes it)
                    dismissDialogs(true);
                    denyPendingMedia(true);
                    // (its own WebView's, for good: a reload or an address asked of it after says this again,
                    // never a load that cannot come)
                    if (web == view) refuse(PageError.rendererExited(at()));
                    else failed(PageError.rendererExited(at()));
                    if (web == view) {
                        clip.removeView(view);
                        web = null;
                    }
                    view.destroy();
                    return true;
                }
            });
            clip.addView(web, new FrameLayout.LayoutParams(0, 0));
            bottomInsetState.onWebReady();
            // (a profile new in this run cleared before its first page loads: Profiles.prepare)
            WebView w = web;
            Runnable load = () -> {
                if (closed || web != w) return;
                // (its partition dropped while its profile was being cleared: nothing loaded in it)
                if (dropGens.getOrDefault(partition, 0) != boundGen) {
                    refuse("its partition was dropped before it opened");
                    return;
                }
                loadable = true;
                // (its load stopped meanwhile: nothing loaded till the app asks for an address)
                if (loadStopped) {
                    pending = null;
                    return;
                }
                web.loadUrl(pending != null ? pending : start);
                pending = null;
            };
            if (profile != null) {
                Profiles.prepare(profile, w, load, () -> {
                    if (!closed && web == w)
                        refuse("this system's WebView cannot keep the browser's data apart from the app's other web views");
                });
            } else {
                load.run();
            }
        }

        @Override
        void moved() {
            if (web == null) return;
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) web.getLayoutParams();
            int w = Math.round(at[2] / scale), h = Math.round(at[3] / scale);
            if (p.leftMargin != 0 || p.topMargin != 0 || p.width != w || p.height != h) {
                p.leftMargin = 0;
                p.topMargin = 0;
                p.width = w;
                p.height = h;
                web.setLayoutParams(p);
            }
            web.setPivotX(0);
            web.setPivotY(0);
            web.setScaleX(scale);
            web.setScaleY(scale);
        }

        @Override
        void control(int op, double value) {
            if (op == 21) {
                grabPage();
                return;
            }
            if (op == 23) {
                cancelGrab();
                return;
            }
            // (one that loads no page at all: a reload says its refusal again, nothing else done)
            if (refused != null) {
                if (op == 7) failed(refused.at(asked));
                return;
            }
            if (op == 42) {
                bottomInsetState.setBottomInset(value, bottomInsetSink);
                return;
            }
            // (a reload before its first load could begin (its WebView not made, or its profile being cleared): its
            // stop let go of, its first load begun as soon as it can be)
            if (op == 7 && (web == null || !loadable)) {
                loadStopped = false;
                doc.error = PageError.NONE;
                loading = true;
                Host.requestFrame();
                return;
            }
            // (its load stopped: what came of it stays; one not begun yet (its WebView not made, or its profile being
            // cleared), never begun)
            if (op == 12 && (web == null || !loadable)) {
                loadStopped = true;
                loading = false;
                Host.requestFrame();
                return;
            }
            if (web == null) return;
            switch (op) {
                case 5: if (web.canGoBack()) web.goBack(); break;
                case 6: if (web.canGoForward()) web.goForward(); break;
                case 7:
                    doc.error = PageError.NONE;
                    // (no page in it yet, its first load stopped before it began: the address last asked for loaded,
                    // as a WebView's reload of no page loads nothing)
                    if (web.getUrl() == null && addressOk(asked)) web.loadUrl(asked);
                    else web.reload();
                    break;
                case 12:
                    web.stopLoading();
                    moved(web, false);
                    break;
                case 8:
                    if (value > 0) {
                        scale = (float) value;
                        moved();
                        bottomInsetState.setScale(scale, bottomInsetSink);
                    }
                    break;
                default: break;
            }
        }

        void takeSnapshot(int reqId, int maxDim) {
            if (!snapshotState.begin(reqId, snapshotSink)) return;
            WebView w = web;
            if (closed || w == null || !shown || w.getWidth() <= 0 || w.getHeight() <= 0) {
                snapshotState.complete(reqId, null, snapshotSink);
                return;
            }
            int[] dims = BrowserSnapshotState.scaledSize(w.getWidth(), w.getHeight(), maxDim);
            if (dims == null) {
                snapshotState.complete(reqId, null, snapshotSink);
                return;
            }
            final int dstW = dims[0], dstH = dims[1];
            android.media.ImageReader reader = null;
            android.os.HandlerThread ht = null;
            android.os.Handler catchHandler = null;
            Runnable catchGiveUp = null;
            try {
                reader = android.media.ImageReader.newInstance(dstW, dstH, android.graphics.PixelFormat.RGBA_8888, 2);
                ht = new android.os.HandlerThread("invar-browser-snap");
                ht.start();
                final android.os.HandlerThread bgThread = ht;
                final android.os.Handler bgHandler = new android.os.Handler(bgThread.getLooper());
                final java.util.concurrent.atomic.AtomicBoolean handled = new java.util.concurrent.atomic.AtomicBoolean(false);
                // This queued message is what holds the reader until the picture comes (its Surface alone does not keep
                // it from being collected), and what answers where none ever does. quitSafely() drops it.
                final android.media.ImageReader held = reader;
                final Runnable giveUp = () -> {
                    if (!handled.compareAndSet(false, true)) return;
                    try { held.close(); } catch (Throwable ignored) {}
                    bgThread.quitSafely();
                    Host.log("view " + id + ": snapshot: no picture came");
                    snapshotState.complete(reqId, null, snapshotSink);
                };
                catchHandler = bgHandler;
                catchGiveUp = giveUp;
                bgHandler.postDelayed(giveUp, 3000);
                reader.setOnImageAvailableListener(ir -> {
                    if (!handled.compareAndSet(false, true)) return;
                    byte[] bytes = null;
                    android.media.Image img = null;
                    Bitmap bmp = null;
                    try {
                        img = ir.acquireLatestImage();
                        if (img != null && !snapshotState.isClosed()) {
                            android.media.Image.Plane plane = img.getPlanes()[0];
                            java.nio.ByteBuffer buf = plane.getBuffer();
                            int pixelStride = plane.getPixelStride();
                            int rowStride = plane.getRowStride();
                            int rowPadding = rowStride - pixelStride * dstW;
                            bmp = Bitmap.createBitmap(dstW + rowPadding / pixelStride, dstH, Bitmap.Config.ARGB_8888);
                            bmp.copyPixelsFromBuffer(buf);
                            Bitmap cropped = (bmp.getWidth() == dstW) ? bmp : Bitmap.createBitmap(bmp, 0, 0, dstW, dstH);
                            try {
                                ByteArrayOutputStream out = new ByteArrayOutputStream();
                                if (cropped.compress(Bitmap.CompressFormat.PNG, 100, out)) {
                                    bytes = out.toByteArray();
                                }
                            } finally {
                                if (cropped != bmp) cropped.recycle();
                            }
                        }
                    } catch (Throwable e) {
                        Host.log("view " + id + ": snapshot encode failed: " + e);
                    } finally {
                        if (bmp != null) bmp.recycle();
                        if (img != null) img.close();
                        try { ir.close(); } catch (Throwable ignored) {}
                        bgThread.quitSafely();
                    }
                    snapshotState.complete(reqId, bytes, snapshotSink);
                }, bgHandler);
                Surface s = reader.getSurface();
                android.graphics.Canvas c = s.lockHardwareCanvas();
                try {
                    c.scale((float) dstW / (float) w.getWidth(), (float) dstH / (float) w.getHeight());
                    c.translate(-w.getScrollX(), -w.getScrollY());
                    w.draw(c);
                } finally {
                    s.unlockCanvasAndPost(c);
                }
                reader = null;
                ht = null;
                catchHandler = null;
                catchGiveUp = null;
            } catch (Throwable e) {
                Host.log("view " + id + ": snapshot failed: " + e);
                if (catchHandler != null && catchGiveUp != null) {
                    catchHandler.post(catchGiveUp);
                } else {
                    if (reader != null) {
                        try { reader.close(); } catch (Throwable ignored) {}
                    }
                    if (ht != null) ht.quitSafely();
                    snapshotState.complete(reqId, null, snapshotSink);
                }
            }
        }

        @Override
        void destroy() {
            scrollState.close(scrollSink);
            bottomInsetState.close();
            snapshotState.close(snapshotSink);
            fileChoosers.cancelOwner(id);
            dismissDialogs(false);
            denyPendingMedia(false);
            grab.close();
            windows.close();
            if (profile != null) Profiles.flush(profile);
            if (web != null) {
                if (settings.scroll) web.setOnScrollChangeListener(null);
                clip.removeView(web);
                web.destroy();
            }
            web = null;
            if (profile != null) Profiles.letGo(profile);
            profile = null;
        }
    }

    /**
     * The browsers' WebView profiles (AndroidX WebKit's MULTI_PROFILE, main thread): which one each browser is made in,
     * and when one is deleted, BrowserProfiles' (a run's own for a partition kept for the run alone, one named by its
     * hash for a partition kept on the device, its tombstones in the app's SharedPreferences). Where the app has no
     * AndroidX WebKit, or the system's WebView no such profiles or no DELETE_BROWSING_DATA: here() is false.
     */
    static final class Profiles {
        static Boolean here;
        static BrowserProfiles core;

        /** Where a browser of `partition` opens, as this system's WebView can (BrowserProfiles.where). */
        static BrowserProfiles.Where where(String partition) {
            boolean profiles, clears = false;
            try {
                profiles = androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.MULTI_PROFILE);
            } catch (Throwable t) {
                // (no AndroidX WebKit in the app, or one older than its profiles)
                profiles = false;
            }
            // (asked apart: an AndroidX WebKit too old to know DELETE_BROWSING_DATA keeps the profiles there, and so
            // none opens, never the app's own store)
            try {
                clears = profiles && clearsAll();
            } catch (Throwable t) {
                clears = false;
            }
            BrowserProfiles.Where w = BrowserProfiles.where(profiles, clears, partition);
            // (profiles there but not set up: none opened, never the app's own store in their place)
            return w == BrowserProfiles.Where.PROFILE && !here() ? BrowserProfiles.Where.REFUSED : w;
        }

        static boolean here() {
            if (here != null) return here;
            try {
                // (profiles, and the deletion of all of one's data said done, which a new one is cleared with before its
                // first page: prepare; a system's WebView with the first and not the second keeps none apart)
                here = androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.MULTI_PROFILE)
                        && clearsAll();
                if (here) {
                    core = new BrowserProfiles(new SystemStore(), new PrefMarks(),
                            Long.toHexString(new java.security.SecureRandom().nextLong()));
                    core.sweep();
                }
            } catch (Throwable t) {
                // (no AndroidX WebKit in the app, or one older than its profiles)
                Host.log("views: no WebView profiles (" + t.getClass().getSimpleName() + ")");
                here = false;
                core = null;
            }
            return here;
        }

        /** `w`, just made, put in `partition`'s profile (`keep`: kept on the device): its name, or null where not. */
        static String use(WebView w, String partition, boolean keep) {
            String name = core.use(partition, keep);
            try {
                // (a kept one new to the device marked unready on it before it is made: cleared whole by whichever run
                // first gets to, whatever the system writes down of it meanwhile)
                if (core.isNew(name) && !ready.contains(name) && !core.making(name)) {
                    Host.log("views: browser profile not made (its unready mark not written)");
                    core.unuse(name);
                    return null;
                }
                androidx.webkit.ProfileStore.getInstance().getOrCreateProfile(name);
                androidx.webkit.WebViewCompat.setProfile(w, name);
            } catch (Throwable t) {
                Host.log("views: browser profile not set (" + t.getClass().getSimpleName() + ")");
                core.unuse(name);
                return null;
            }
            if (name.startsWith(BrowserProfiles.KEEP) != keep)
                Host.log("views: browser kept for the run alone (its partition being deleted)");
            return name;
        }

        /** The profiles new in this run cleared (prepare), and those being cleared with what waits on each. */
        static final java.util.HashSet<String> ready = new java.util.HashSet<>();
        static final java.util.HashMap<String, Attempt> readying = new java.util.HashMap<>();

        /**
         * `then` run (main thread) once profile `name` may load a page in `w`: at once for one the system's WebView
         * listed as the run started; else once it is cleared (its cookies, storage, and `w`'s cache), once a run: the
         * system's WebView may have made it in the folder of one it lost (its list of profiles written some seconds
         * after a change: a run killed before that leaves a folder no profile names, whose data a new one would take
         * up).
         * `refused` in its place where it cannot be cleared (none loaded in it: fail-closed).
         */
        static void prepare(String name, WebView w, Runnable then, Runnable refused) {
            if (core == null || !core.isNew(name) || ready.contains(name)) {
                then.run();
                return;
            }
            Attempt waiting = readying.get(name);
            if (waiting != null) {
                waiting.waiters.add(new Runnable[] {then, refused});
                return;
            }
            Attempt at = new Attempt(name);
            at.waiters.add(new Runnable[] {then, refused});
            readying.put(name, at);
            try {
                androidx.webkit.Profile p = androidx.webkit.ProfileStore.getInstance().getProfile(name);
                if (p == null) throw new IllegalStateException("no profile");
                // (all of its browsing data, service workers and Cache Storage too, each said done: none loaded in it
                // before both are; a system's WebView that cannot say it, none at all)
                if (!clearsAll()) throw new IllegalStateException("no DELETE_BROWSING_DATA");
                w.clearCache(true);
                int[] left = {2};
                Runnable one = () -> {
                    if (--left[0] == 0) readied(at, true);
                };
                // (neither said done in time: refused, never loaded half cleared)
                Host.main.postDelayed(at.timeout, PREPARE_MS);
                androidx.webkit.WebStorageCompat.deleteBrowsingData(p.getWebStorage(), Host.main::post, one);
                CookieManager cm = p.getCookieManager();
                cm.removeAllCookies(v -> {
                    cm.flush();
                    Host.main.post(one);
                });
            } catch (Throwable t) {
                Host.log("views: a new browser profile not cleared (" + t.getClass().getSimpleName() + ")");
                Host.main.post(() -> readied(at, false));
            }
        }

        /** One clearing of a profile (prepare): settled once, by its end, its failure or its timeout, whichever first. */
        static final class Attempt {
            final String name;
            final java.util.ArrayList<Runnable[]> waiters = new java.util.ArrayList<>();
            final Runnable timeout;
            boolean settled;

            Attempt(String name) {
                this.name = name;
                this.timeout = () -> readied(this, false);
            }
        }

        /** The longest a new profile's clearing may take before its browsers are refused. */
        static final long PREPARE_MS = 10000;

        /** Whether the system's WebView deletes all of a profile's browsing data and says when (DELETE_BROWSING_DATA). */
        static boolean clearsAll() {
            return androidx.webkit.WebViewFeature.isFeatureSupported(androidx.webkit.WebViewFeature.DELETE_BROWSING_DATA);
        }

        /**
         * Clearing `at` ended (`ok`: cleared whole) or not: what waited on it run, or refused; once, and only while it is
         * its profile's clearing under way (a late word of one settled, or of one before, changes nothing).
         */
        static void readied(Attempt at, boolean ok) {
            if (at.settled || readying.get(at.name) != at) return;
            at.settled = true;
            Host.main.removeCallbacks(at.timeout);
            readying.remove(at.name);
            // (cleared, and its unready mark taken off the device: else none loaded in it)
            boolean done = ok && (core == null || core.cleared(at.name));
            if (done) ready.add(at.name);
            for (Runnable[] r : at.waiters) r[done ? 0 : 1].run();
        }

        /** `w`, just made, put in the profile `name` there is already (a new window's of a browser in it). */
        static boolean set(WebView w, String name) {
            try {
                androidx.webkit.WebViewCompat.setProfile(w, name);
                return true;
            } catch (Throwable t) {
                Host.log("views: browser profile not set (" + t.getClass().getSimpleName() + ")");
                return false;
            }
        }

        /** A browser of profile `name` closed. */
        static void letGo(String name) {
            if (core != null) core.letGo(name);
        }

        /** `partition`'s data let go of (BrowserProfiles.drop). */
        static void drop(String partition) {
            if (here() && core != null) core.drop(partition);
        }

        /** Profile `name`'s cookies written to the device now (a kept one's survive the process killed). */
        static void flush(String name) {
            try {
                androidx.webkit.Profile p = androidx.webkit.ProfileStore.getInstance().getProfile(name);
                if (p != null) p.getCookieManager().flush();
            } catch (Throwable ignored) {
            }
        }

        /** The system's profiles: AndroidX WebKit's ProfileStore. */
        static final class SystemStore implements BrowserProfiles.Store {
            @Override
            public java.util.List<String> names() {
                return androidx.webkit.ProfileStore.getInstance().getAllProfileNames();
            }

            @Override
            public void clear(String name) {
                try {
                    androidx.webkit.Profile p = androidx.webkit.ProfileStore.getInstance().getProfile(name);
                    if (p == null) return;
                    CookieManager cm = p.getCookieManager();
                    cm.removeAllCookies(v -> cm.flush());
                    // (service workers and Cache Storage too, where the system's WebView can)
                    if (clearsAll()) androidx.webkit.WebStorageCompat.deleteBrowsingData(p.getWebStorage(), () -> {});
                    else p.getWebStorage().deleteAllData();
                } catch (Throwable t) {
                    Host.log("views: browser profile not cleared (" + t.getClass().getSimpleName() + ")");
                }
            }

            @Override
            public boolean delete(String name) {
                try {
                    androidx.webkit.ProfileStore.getInstance().deleteProfile(name);
                    return true;
                } catch (Throwable t) {
                    // (still in use: deleted as the last of its browsers closes, or as the next run's first opens)
                    Host.log("views: browser profile not deleted yet (" + t.getClass().getSimpleName() + ")");
                    return false;
                }
            }
        }

        /** The tombstones: the app's SharedPreferences (written at once, before a deletion goes on). */
        static final class PrefMarks implements BrowserProfiles.Marks {
            static final String FILE = "invar.browser.profiles", KEY = "deleting", UNREADY = "unready";

            static android.content.SharedPreferences prefs() {
                Context c = layer != null ? layer.getContext() : Host.urlAppCtx;
                return c == null ? null : c.getApplicationContext().getSharedPreferences(FILE, Context.MODE_PRIVATE);
            }

            /**
             * (one change at a time, from the app's thread and the main thread: none lost to the other's; each written
             * whether or not it changes what is read, SharedPreferences keeping a change in memory whose commit failed)
             */
            static final Object LOCK = new Object();

            @Override
            public java.util.Set<String> load() {
                synchronized (LOCK) {
                    android.content.SharedPreferences sp = prefs();
                    java.util.Set<String> v = sp == null ? null : sp.getStringSet(KEY, null);
                    return v == null ? new java.util.TreeSet<>() : new java.util.TreeSet<>(v);
                }
            }

            @Override
            public boolean add(String name) {
                synchronized (LOCK) {
                    java.util.TreeSet<String> t = new java.util.TreeSet<>(load());
                    t.add(name);
                    boolean ok = write(t);
                    if (!ok) Host.log("views: a browser partition's tombstone not written: its deletion kept for the run alone");
                    return ok;
                }
            }

            @Override
            public boolean remove(java.util.Collection<String> names) {
                synchronized (LOCK) {
                    java.util.TreeSet<String> t = new java.util.TreeSet<>(load());
                    t.removeAll(names);
                    return write(t);
                }
            }

            static boolean write(java.util.Set<String> names) {
                return write(KEY, names);
            }

            static boolean write(String key, java.util.Set<String> names) {
                android.content.SharedPreferences sp = prefs();
                return sp != null && sp.edit().putStringSet(key, names).commit();
            }

            static java.util.TreeSet<String> read(String key) {
                android.content.SharedPreferences sp = prefs();
                java.util.Set<String> v = sp == null ? null : sp.getStringSet(key, null);
                return v == null ? new java.util.TreeSet<>() : new java.util.TreeSet<>(v);
            }

            @Override
            public java.util.Set<String> loadUnready() {
                synchronized (LOCK) {
                    return read(UNREADY);
                }
            }

            @Override
            public boolean addUnready(String name) {
                synchronized (LOCK) {
                    java.util.TreeSet<String> t = read(UNREADY);
                    t.add(name);
                    boolean ok = write(UNREADY, t);
                    if (!ok) Host.log("views: a browser profile's unready mark not written");
                    return ok;
                }
            }

            @Override
            public boolean removeUnready(java.util.Collection<String> names) {
                synchronized (LOCK) {
                    java.util.TreeSet<String> t = read(UNREADY);
                    t.removeAll(names);
                    return write(UNREADY, t);
                }
            }
        }
    }

    /** (main thread) Whether a browser of the default partition was opened in the app's own WebView store (no profiles). */
    static boolean defaultOpened;

    /** How many times each partition was dropped (any thread): a browser opened before a drop is made in none after it. */
    static final java.util.concurrent.ConcurrentHashMap<String, Integer> dropGens = new java.util.concurrent.ConcurrentHashMap<>();

    /**
     * The browsers' data of `partition` let go of (android_host.c's mb_host_browser_drop_partition, the app's thread):
     * on the main thread, its profile's cleared and a new one made for the next browser of it; its browsers open have
     * their caches cleared too. A partition with a control character in it (none a browser may have) is ignored. Where
     * there are no profiles, the default partition's browsers keep the app's own WebView store: dropping it clears that
     * store's cookies (the app's sites' too) only if a browser of it was opened in this run, and nothing otherwise.
     */
    static void dropPartition(String partition) {
        String p = partition == null ? "" : partition;
        if (!Browser.partitionOk(p)) return;
        // (at once, on the app's thread: a browser of it opened before and waiting to be made is made in none)
        dropGens.merge(p, 1, Integer::sum);
        // (its kept profile's tombstone written now, whatever comes of the rest: the window not focused yet, the
        // system's WebView with no profiles in this run, the process killed before the main thread gets to it; the
        // first run with profiles deletes it before its first browser opens)
        BrowserProfiles.tombstone(new Profiles.PrefMarks(), p);
        Host.log("views: browser partition dropped (" + p.length() + " characters)");
        Host.main.post(() -> {
            Runnable drop = () -> {
                for (NView v : views.values()) {
                    if (v instanceof Browser && p.equals(((Browser) v).partition) && v.web != null) v.web.clearCache(true);
                }
                // (its profiles' data cleared, its kept one deleted from the device: a run before's too, one no browser
                // of this run has opened; the system's WebView asked for its profiles even where none has opened yet)
                if (Profiles.here()) Profiles.drop(p);
                else if (p.isEmpty() && defaultOpened) CookieManager.getInstance().removeAllCookies(null);
            };
            // (the system's WebView first loaded once the window has had the focus: Browser's make)
            if (!focusedOnce) afterFocus.add(drop);
            else drop.run();
        });
    }

    /** A request's body as the app sends it, read by the WebView; let go of before its end, the app is told. */
    static final class Body extends InputStream {
        final Site site;
        final Site.Req q;
        byte[] cur;
        int at;
        boolean ended, told;
        /** An event stream (text/event-stream): what comes goes to the page at once (PreviewWeb.kt Chunks). */
        boolean events, gave;
        byte lastByte;

        Body(Site site, Site.Req q) {
            this.site = site;
            this.q = q;
        }

        private boolean next() throws IOException {
            while (cur == null || at >= cur.length) {
                if (ended) return false;
                Object o;
                try {
                    // as long as the service takes (a long poll, an event stream): the page lets it go when it will
                    o = q.body.take();
                } catch (InterruptedException e) {
                    throw new InterruptedIOException();
                }
                if (o == Site.END) {
                    ended = true;
                    return false;
                }
                if (o instanceof IOException) {
                    ended = true;
                    throw (IOException) o;
                }
                cur = (byte[]) o;
                at = 0;
                q.waiting.addAndGet(-cur.length);
            }
            return true;
        }

        @Override
        public int read() throws IOException {
            if (!next()) return -1;
            return cur[at++] & 0xff;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            if (len == 0) return 0;
            // The WebView reads on until its buffer is full before it hands anything to the page. An event stream's
            // events are to come as they are sent: with nothing more here yet, after a piece that ended its line, the
            // rest of the buffer is filled with a comment (which the page's EventSource passes over).
            if (events && gave && lastByte == '\n' && (cur == null || at >= cur.length) && q.body.isEmpty() && !ended) {
                gave = false;
                if (len == 1) {
                    b[off] = '\n';
                    return 1;
                }
                b[off] = ':';
                java.util.Arrays.fill(b, off + 1, off + len - 1, (byte) ' ');
                b[off + len - 1] = '\n';
                return len;
            }
            if (!next()) return -1;
            int n = Math.min(len, cur.length - at);
            System.arraycopy(cur, at, b, off, n);
            at += n;
            gave = true;
            lastByte = b[off + n - 1];
            return n;
        }

        @Override
        public int available() {
            return cur == null ? 0 : cur.length - at;
        }

        @Override
        public void close() {
            if (!ended && !told) {
                told = true;
                site.reqs.remove(q.id);
                site.say("{\"gone\":" + q.id + "}");
            }
            ended = true;
        }
    }
}
