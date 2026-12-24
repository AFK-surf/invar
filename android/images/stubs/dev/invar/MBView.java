package dev.invar;

import java.util.List;

/** MBView's queues as Images uses them, the real FrameMail and ImageUploadQueue under them (ImagesNowTest). */
final class MBView {
    static final boolean ONE = false;
    static final ImageUploadQueue uploads = new ImageUploadQueue();
    static final FrameMail<Object> mail = new FrameMail<>(new FrameMail.Frames<Object>() {
        @Override public boolean publish() { return true; }
        @Override public boolean quiet() { return false; }
        @Override public void dropMade() {}
        @Override public boolean take(boolean shown) { return true; }
        @Override public void dropPending() {}
        @Override public int built() { return -1; }
        @Override public void merged(int from, int to) {}
        @Override public String frameName() { return null; }
        @Override public void dropped(List<Object> glyphs) {}
        @Override public void failed(RuntimeException e) { throw e; }
    });

    static void beforeNextFrame(Runnable r) { mail.texture(r); }

    static void enqueueImageUpload(Runnable r) { uploads.enqueue(r); }

    static void toRetire(Runnable r) { mail.retire(r); }

    static void onApp(Runnable r) { r.run(); }
}
