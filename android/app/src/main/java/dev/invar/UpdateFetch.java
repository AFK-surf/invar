package dev.invar;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.util.function.Consumer;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLContext;

/**
 * An update's package downloaded (Updates.java's): plain Java, no Android, so its tests run on the JDK
 * (android/updates/UpdateFetchTest.java). A cut connection is tried again where it was left ("retrying"); bytes that
 * are not the feed's (more than its size, another SHA-256) never are: they are asked once more whole, past any cache
 * between (a copy a cache kept of a file put again under its name, FB-138), then given up as "mismatch", what the app
 * tells as such.
 */
final class UpdateFetch {
    /** Tries in a row that got no further before a download gives up (pauses 1, 2, 4, 8, 16 s between them). */
    static final int RETRIES = 6;

    private UpdateFetch() {}

    /** More bytes than the feed's size came: not the feed's file, which no try again of the same request mends. */
    static final class Longer extends IOException {
        Longer(long size) {
            super("more than the feed's " + size + " bytes came");
        }
    }

    /**
     * `url` downloaded into `part` and checked against `sha256`: its SHA-256, or IOException("mismatch") once it was not
     * the feed's file twice (the second time asked whole, past caches).
     */
    static String verified(UpdatesQueue q, Consumer<String> log, String url, File part, long size, String sha256)
            throws IOException, InterruptedException {
        for (boolean fresh = false;; fresh = true) {
            String why;
            try {
                whole(q, url, part, size, fresh);
                String got = sha256(part);
                if (got.equalsIgnoreCase(sha256)) return got;
                why = "its SHA-256 is not the feed's";
            } catch (Longer e) {
                why = e.getMessage();
            }
            part.delete();
            log.accept("update: " + url + ": not the feed's file: " + why + (fresh ? "" : "; asked again whole, past caches"));
            if (fresh) throw new IOException("mismatch");
            q.progress(UpdatesQueue.DOWNLOADING, 0);
        }
    }

    /**
     * `url` downloaded into `part` till it is `size` bytes (or whole, size unknown), picking up where it was left; `fresh`,
     * its first try from the first byte past caches. Throws Longer at once for more bytes than `size`.
     */
    static void whole(UpdatesQueue q, String url, File part, long size, boolean fresh) throws IOException, InterruptedException {
        if (fresh || (size > 0 && part.length() > size)) part.delete();
        int failures = 0;
        while (size <= 0 || part.length() < size) {
            long before = part.length();
            try {
                if (fetch(q, url, part, size, fresh)) break;
            } catch (Longer e) {
                throw e;
            } catch (IOException e) {
                if (part.length() > before) failures = 0;
                if (++failures >= RETRIES) throw e;
                q.progress(UpdatesQueue.RETRYING, q.percent());
                Thread.sleep(1000L << (failures - 1));
                q.progress(UpdatesQueue.DOWNLOADING, q.percent());
            } finally {
                fresh = false;
            }
        }
    }

    /**
     * Configures a single-shot update download connection: closes the socket after the transfer and gives each HTTPS
     * attempt a fresh SSLContext so Conscrypt/BoringSSL cannot hit TLS 1.3
     * ATTEMPT_TO_REUSE_SESSION_IN_DIFFERENT_CONTEXT against Cloudflare / anycast edges or stale process-wide tickets.
     */
    static void configureConnection(HttpURLConnection conn) {
        if (conn instanceof HttpsURLConnection) {
            try {
                SSLContext ctx = SSLContext.getInstance("TLS");
                ctx.init(null, null, null);
                ((HttpsURLConnection) conn).setSSLSocketFactory(ctx.getSocketFactory());
            } catch (GeneralSecurityException ignored) {
                // Keep platform default SSLSocketFactory if TLS initialization fails.
            }
        }
        conn.setConnectTimeout(15_000);
        conn.setReadTimeout(30_000);
        conn.setRequestProperty("Connection", "close");
    }

    /** One try: appends to `part` from where it ends (`fresh`: the whole of it, past caches). Whether the file is whole. */
    static boolean fetch(UpdatesQueue q, String url, File part, long size, boolean fresh) throws IOException {
        long have = part.length();
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        configureConnection(conn);
        if (fresh) {
            conn.setUseCaches(false);
            conn.setRequestProperty("Cache-Control", "no-cache");
            conn.setRequestProperty("Pragma", "no-cache");
        } else if (have > 0) {
            conn.setRequestProperty("Range", "bytes=" + have + "-");
        }
        try {
            int status = conn.getResponseCode();
            if (status == 416) return true;
            if (status >= 500) throw new IOException("status " + status);
            if (status != 200 && status != 206) throw new IllegalStateException("status " + status);
            boolean append = status == 206;
            long done = append ? have : 0;
            try (InputStream in = conn.getInputStream(); OutputStream out = new FileOutputStream(part, append)) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) >= 0) {
                    if (size > 0 && done + n > size) throw new Longer(size);
                    out.write(buf, 0, n);
                    done += n;
                    int p = size > 0 ? (int) (done * 100 / size) : -1;
                    if (p != q.percent()) q.progress(null, p);
                }
            }
            if (size > 0 && done < size) throw new IOException("connection closed at " + done + " of " + size);
            return true;
        } finally {
            conn.disconnect();
        }
    }

    static String sha256(File f) throws IOException {
        try {
            MessageDigest d = MessageDigest.getInstance("SHA-256");
            try (InputStream in = new FileInputStream(f)) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) >= 0) d.update(buf, 0, n);
            }
            StringBuilder sb = new StringBuilder();
            for (byte b : d.digest()) sb.append(String.format("%02x", b));
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
    }
}
