package dev.invar;

import android.Manifest;
import android.app.Activity;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.provider.MediaStore;
import android.provider.Settings;

import java.util.concurrent.ConcurrentHashMap;

/**
 * The phone's gallery for a picker's recent photos and videos (src/hostapi/gallery.mbt; the app's Android app,
 * chat/screens/Attach.kt photoAccess, AttachLaunchers.askPhotos, recentPhotos): how much of it the app may read, asking
 * for it (asked and turned down for good, the app's page of the system's settings), and its photos and videos with
 * their times, read off the main thread. One is drawn by its content://
 * address (Images.java: the gallery's thumbnail, a video's still) and read by Picks.photo (held, where it is big).
 */
final class Gallery {
    /** The request code of the permissions' answer (MainActivity.onRequestPermissionsResult). */
    static final int ASK = 0x7100;
    private static final String ASKED = "attach.gallery.asked";
    static volatile int answers;

    private static boolean has(Context c, String p) {
        return c.checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * 1 all of it (photos and videos), 2 some (the ones chosen for the app on Android 14 on, or the photos alone: a
     * phone that allowed them before videos were asked for), 0 none.
     */
    static int access() {
        Activity a = Host.activity;
        if (a == null) return 0;
        if (Build.VERSION.SDK_INT < 33) return has(a, Manifest.permission.READ_EXTERNAL_STORAGE) ? 1 : 0;
        boolean photos = has(a, Manifest.permission.READ_MEDIA_IMAGES);
        boolean videos = has(a, Manifest.permission.READ_MEDIA_VIDEO);
        if (photos && videos) return 1;
        if (photos || videos) return 2;
        if (Build.VERSION.SDK_INT >= 34 && has(a, Manifest.permission.READ_MEDIA_VISUAL_USER_SELECTED)) return 2;
        return 0;
    }

    private static String[] asked() {
        if (Build.VERSION.SDK_INT >= 34) return new String[] {
            Manifest.permission.READ_MEDIA_IMAGES, Manifest.permission.READ_MEDIA_VIDEO, Manifest.permission.READ_MEDIA_VISUAL_USER_SELECTED};
        if (Build.VERSION.SDK_INT >= 33) return new String[] {Manifest.permission.READ_MEDIA_IMAGES, Manifest.permission.READ_MEDIA_VIDEO};
        return new String[] {Manifest.permission.READ_EXTERNAL_STORAGE};
    }

    /** The system's dialog; asked before and turned down for good (it shows none any more), the app's settings. */
    static void ask() {
        Activity a = Host.activity;
        if (a == null) return;
        Host.main.post(() -> {
            SharedPreferences prefs = a.getSharedPreferences("mbui", Context.MODE_PRIVATE);
            boolean refused = prefs.getBoolean(ASKED, false) && access() == 0;
            if (refused) for (String p : asked()) if (a.shouldShowRequestPermissionRationale(p)) refused = false;
            if (refused) {
                Host.log("gallery: refused for good, the app's settings");
                a.startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.fromParts("package", a.getPackageName(), null)));
            } else {
                prefs.edit().putBoolean(ASKED, true).apply();
                a.requestPermissions(asked(), ASK);
            }
        });
    }

    /** MainActivity: the system answered (whatever it said: the view reads the gallery again). */
    static void answered() {
        answers++;
        Host.log("gallery: answered, access " + access());
        Host.requestFrame();
    }

    static int answers() {
        return answers;
    }

    /** A read: 0 reading, 1 read, -1 failed; its rows (id, src, added, modified, taken, video, w, h: a tab between, a line each). */
    static final class Read {
        volatile int state;
        volatile String rows = "";
    }

    static final ConcurrentHashMap<Integer, Read> reads = new ConcurrentHashMap<>();
    private static int next = 1;

    private static int readCursor(Cursor c, GalleryTopN top) {
        int count = 0;
        while (c != null && c.moveToNext()) {
            count++;
            long id_ = c.getLong(0);
            long added = c.isNull(1) ? -1L : c.getLong(1);
            long modified = c.isNull(2) ? -1L : c.getLong(2);
            // taken is in milliseconds: in seconds as the others
            long taken = c.isNull(3) ? -1L : c.getLong(3) / 1000L;
            boolean video = c.getInt(4) == MediaStore.Files.FileColumns.MEDIA_TYPE_VIDEO;
            int w = c.isNull(5) ? 0 : c.getInt(5);
            int h = c.isNull(6) ? 0 : c.getInt(6);
            int orient = c.isNull(7) ? 0 : c.getInt(7);
            top.offer(id_, added, modified, taken, video, w, h, orient);
        }
        return count;
    }

    private static int queryBounded(
            ContentResolver cr, Uri from, String[] cols, String selection, String sortOrder, int limit, GalleryTopN top) {
        Bundle args = new Bundle();
        args.putString(ContentResolver.QUERY_ARG_SQL_SELECTION, selection);
        if (sortOrder != null && !sortOrder.isEmpty()) {
            // Use QUERY_ARG_SQL_SORT_ORDER instead of QUERY_ARG_SORT_COLUMNS + QUERY_ARG_SORT_DIRECTION:
            // AOSP ContentResolver.createSqlSortClause appends " DESC" only to the final column, turning
            // multi-column sorts like {date_added, _id} into "date_added ASC, _id DESC" (oldest rows first).
            args.putString(ContentResolver.QUERY_ARG_SQL_SORT_ORDER, sortOrder);
        }
        args.putInt(ContentResolver.QUERY_ARG_LIMIT, limit);
        try (Cursor c = cr.query(from, cols, args, null)) {
            return readCursor(c, top);
        }
    }

    private static GalleryTopN queryTopN(ContentResolver cr, Uri from, String[] cols, String visual, long nowSec) {
        int limit = GalleryTopN.DEFAULT_LIMIT;
        long maxSec = GalleryTopN.maxBelievedSec(nowSec);
        long maxMs = GalleryTopN.maxBelievedMs(nowSec);
        String colId = MediaStore.Files.FileColumns._ID;
        String colAdded = MediaStore.Files.FileColumns.DATE_ADDED;
        String colModified = MediaStore.Files.FileColumns.DATE_MODIFIED;
        String colTaken = MediaStore.Files.FileColumns.DATE_TAKEN;
        GalleryTopN top = new GalleryTopN(limit, nowSec);
        try {
            // Pass 1: normal rows with believed second-precision date_added (indexed top-N inside MediaProvider).
            String normalAdded = visual + " AND " + colAdded + " >= 1 AND " + colAdded + " <= " + maxSec;
            queryBounded(cr, from, cols, normalAdded, GalleryTopN.descSortOrder(colAdded, colId), limit, top);

            // Pass 2: outliers (null/zero/future/ms date_added). On normal phones this returns < limit rows
            // (typically 0), giving an exact match to a full-table scan in just two tiny bounded IPCs.
            String outliers = visual + " AND (" + colAdded + " IS NULL OR " + colAdded + " < 1 OR " + colAdded + " > " + maxSec + ")";
            int outlierRows = queryBounded(cr, from, cols, outliers, GalleryTopN.descSortOrder(colId), limit, top);
            if (outlierRows >= limit) {
                // Rare device with >= limit outlier rows: run bounded passes for ms date_added and fallback timestamps.
                long msMin = GalleryTopN.MS_THRESHOLD;
                String msAdded = visual + " AND " + colAdded + " > " + msMin + " AND " + colAdded + " <= " + maxMs;
                queryBounded(cr, from, cols, msAdded, GalleryTopN.descSortOrder(colAdded, colId), limit, top);

                String badAdded = visual + " AND (" + colAdded + " IS NULL OR " + colAdded + " < 1 OR ("
                        + colAdded + " > " + maxSec + " AND " + colAdded + " <= " + msMin + ") OR " + colAdded + " > " + maxMs + ")";
                queryBounded(cr, from, cols,
                        badAdded + " AND " + colModified + " >= 1 AND " + colModified + " <= " + maxSec,
                        GalleryTopN.descSortOrder(colModified, colId), limit, top);
                queryBounded(cr, from, cols,
                        badAdded + " AND " + colModified + " > " + msMin + " AND " + colModified + " <= " + maxMs,
                        GalleryTopN.descSortOrder(colModified, colId), limit, top);
                queryBounded(cr, from, cols,
                        badAdded + " AND " + colTaken + " >= 1000 AND " + colTaken + " <= " + maxMs,
                        GalleryTopN.descSortOrder(colTaken, colId), limit, top);
                if (top.size < limit) {
                    queryBounded(cr, from, cols, badAdded, GalleryTopN.descSortOrder(colId), limit, top);
                }
            }
            return top;
        } catch (IllegalArgumentException | UnsupportedOperationException | android.database.sqlite.SQLiteException e) {
            // Non-standard OEM provider rejected Bundle LIMIT/SORT args: fall back to full scan.
            Host.log("gallery: bounded query unsupported, falling back: " + e);
            GalleryTopN fallback = new GalleryTopN(limit, nowSec);
            try (Cursor c = cr.query(from, cols, visual, null, null)) {
                readCursor(c, fallback);
            }
            return fallback;
        }
    }

    static synchronized int read() {
        Activity a = Host.activity;
        if (a == null) return 0;
        int id = next++;
        Read r = new Read();
        reads.put(id, r);
        Thread t = new Thread(() -> {
            Process.setThreadPriority(Process.THREAD_PRIORITY_BACKGROUND);
            // photos and videos (its media type), each by its own collection's
            // address (Images' or Video's: what the thumbnail and the read take);
            // keep only the newest GalleryTopN.DEFAULT_LIMIT rows off the UI thread so
            // large libraries do not allocate tens of thousands of URIs or multi-MB TSV strings.
            Uri from = MediaStore.Files.getContentUri(MediaStore.VOLUME_EXTERNAL);
            String type = MediaStore.Files.FileColumns.MEDIA_TYPE;
            String[] cols = {
                    MediaStore.Files.FileColumns._ID,
                    MediaStore.Files.FileColumns.DATE_ADDED,
                    MediaStore.Files.FileColumns.DATE_MODIFIED,
                    MediaStore.Files.FileColumns.DATE_TAKEN,
                    type,
                    MediaStore.Files.FileColumns.WIDTH,
                    MediaStore.Files.FileColumns.HEIGHT,
                    MediaStore.Files.FileColumns.ORIENTATION,
            };
            String visual = type + " IN (" + MediaStore.Files.FileColumns.MEDIA_TYPE_IMAGE + ", " + MediaStore.Files.FileColumns.MEDIA_TYPE_VIDEO + ")";
            try {
                GalleryTopN top = queryTopN(a.getContentResolver(), from, cols, visual, System.currentTimeMillis() / 1000L);
                StringBuilder out = new StringBuilder(top.size * 96);
                for (int idx : top.sortedIndices()) {
                    long id_ = top.ids[idx];
                    boolean video = top.videos[idx];
                    Uri collection = video ? MediaStore.Video.Media.EXTERNAL_CONTENT_URI : MediaStore.Images.Media.EXTERNAL_CONTENT_URI;
                    out.append(id_).append('\t').append(ContentUris.withAppendedId(collection, id_)).append('\t')
                            .append(top.addeds[idx]).append('\t')
                            .append(top.modifieds[idx]).append('\t')
                            .append(top.takens[idx]).append('\t')
                            .append(video ? 1 : 0).append('\t')
                            .append(top.widths[idx]).append('\t')
                            .append(top.heights[idx]).append('\n');
                }
                r.rows = out.toString();
                r.state = 1;
            } catch (Exception e) {
                Host.log("gallery: " + e);
                r.state = -1;
            }
            Native.tell(Native.OUTSIDE_GALLERY, id, r.state);
        }, "invar-gallery");
        t.setDaemon(true);
        t.start();
        return id;
    }

    static int readState(int id) {
        Read r = reads.get(id);
        return r == null ? -1 : r.state;
    }

    static String readRows(int id) {
        Read r = reads.get(id);
        return r == null ? "" : r.rows;
    }

    static void readEnd(int id) {
        reads.remove(id);
    }
}
