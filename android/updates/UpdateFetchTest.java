package dev.invar;

import com.sun.net.httpserver.HttpServer;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.lang.reflect.Proxy;
import java.net.InetSocketAddress;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.cert.Certificate;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLSocketFactory;

/**
 * Deterministic tests for {@link UpdateFetch} (plain Java, no Android) against a server on 127.0.0.1.
 * FB-138: a data center kept the first of two packages put under one name and answered it (longer) against a feed naming
 * the second's size and SHA-256. Bytes that are not the feed's are asked once more whole, past caches, then given up as
 * "mismatch": never "retrying", never six downloads of the whole file.
 */
public final class UpdateFetchTest {
    private static int failures;

    private static void check(String what, boolean ok, String detail) {
        System.out.println((ok ? "ok   " : "FAIL ") + what + (detail.isEmpty() ? "" : ": " + detail));
        if (!ok) failures++;
    }

    /** A queue whose Ops do nothing but note each phase said. */
    private static UpdatesQueue queue(List<String> phases) {
        UpdatesQueue[] q = new UpdatesQueue[1];
        UpdatesQueue.Ops ops = (UpdatesQueue.Ops) Proxy.newProxyInstance(UpdateFetchTest.class.getClassLoader(),
                new Class<?>[] {UpdatesQueue.Ops.class}, (p, m, a) -> {
                    if (m.getName().equals("changed") && q[0] != null) phases.add(q[0].state(null).phase);
                    Class<?> r = m.getReturnType();
                    return r == boolean.class ? false : r == int.class ? 0 : r == long.class ? 0L : null;
                });
        q[0] = new UpdatesQueue(ops, false);
        return q[0];
    }

    /** Each request answered in turn with one of `bodies`; each request's headers noted. */
    private static final class Server implements AutoCloseable {
        final HttpServer http;
        final List<String> asked = Collections.synchronizedList(new ArrayList<>());

        Server(String... bodies) throws IOException {
            http = HttpServer.create(new InetSocketAddress("127.0.0.1", 0), 0);
            int[] at = {0};
            http.createContext("/", x -> {
                asked.add("range=" + x.getRequestHeaders().getFirst("Range") + " cache=" + x.getRequestHeaders().getFirst("Cache-Control")
                        + " pragma=" + x.getRequestHeaders().getFirst("Pragma") + " conn=" + x.getRequestHeaders().getFirst("Connection"));
                byte[] b = bodies[Math.min(at[0]++, bodies.length - 1)].getBytes(StandardCharsets.US_ASCII);
                x.sendResponseHeaders(200, b.length);
                try (OutputStream o = x.getResponseBody()) {
                    o.write(b);
                }
            });
            http.start();
        }

        String url() {
            return "http://127.0.0.1:" + http.getAddress().getPort() + "/releases/app-7.apk";
        }

        @Override public void close() {
            http.stop(0);
        }
    }

    private static final class StubHttpsConnection extends HttpsURLConnection {
        final Map<String, String> headers = new HashMap<>();

        StubHttpsConnection(URL u) { super(u); }
        @Override public String getCipherSuite() { return ""; }
        @Override public Certificate[] getLocalCertificates() { return new Certificate[0]; }
        @Override public Certificate[] getServerCertificates() { return new Certificate[0]; }
        @Override public void disconnect() {}
        @Override public boolean usingProxy() { return false; }
        @Override public void connect() {}
        @Override public void setRequestProperty(String key, String value) { headers.put(key, value); }
        @Override public String getRequestProperty(String key) { return headers.get(key); }
    }

    public static void main(String[] args) throws Exception {
        File dir = Files.createTempDirectory("update-fetch-test").toFile();
        File part = new File(dir, "app-7.apk.part");
        File probe = new File(dir, "probe");
        Files.write(probe.toPath(), "0123456789abcdef".getBytes(StandardCharsets.US_ASCII));
        String want = UpdateFetch.sha256(probe);
        List<String> log = Collections.synchronizedList(new ArrayList<>());

        // 1. a cache's longer copy, then the origin's own bytes asked whole past caches: taken
        List<String> phases = Collections.synchronizedList(new ArrayList<>());
        try (Server s = new Server("0123456789abcdefXXXX", "0123456789abcdef")) {
            String got = UpdateFetch.verified(queue(phases), log::add, s.url(), part, 16, want);
            check("longer copy, then the origin's: taken", want.equals(got), String.valueOf(got));
            check("never retrying", !phases.contains(UpdatesQueue.RETRYING), phases.toString());
            check("asked twice, the second whole past caches", s.asked.size() == 2
                    && s.asked.get(0).endsWith(" conn=close")
                    && s.asked.get(1).equals("range=null cache=no-cache pragma=no-cache conn=close"), s.asked.toString());
        }
        part.delete();

        // 2. longer every time: "mismatch" after two asks, nothing kept
        phases.clear();
        try (Server s = new Server("0123456789abcdefXXXX")) {
            String said = "";
            try {
                UpdateFetch.verified(queue(phases), log::add, s.url(), part, 16, want);
            } catch (IOException e) {
                said = e.getMessage();
            }
            check("longer twice: mismatch", "mismatch".equals(said), said);
            check("longer twice: two asks", s.asked.size() == 2, s.asked.toString());
            check("longer twice: never retrying", !phases.contains(UpdatesQueue.RETRYING), phases.toString());
            check("longer twice: nothing kept", !part.exists(), "");
        }

        // 3. the right size, other bytes, twice: "mismatch" after one more ask
        phases.clear();
        try (Server s = new Server("fedcba9876543210")) {
            String said = "";
            try {
                UpdateFetch.verified(queue(phases), log::add, s.url(), part, 16, want);
            } catch (IOException e) {
                said = e.getMessage();
            }
            check("other bytes twice: mismatch", "mismatch".equals(said), said);
            check("other bytes twice: two asks", s.asked.size() == 2, s.asked.toString());
            check("other bytes twice: never retrying", !phases.contains(UpdatesQueue.RETRYING), phases.toString());
        }

        // 4. each HTTPS attempt receives a fresh SSLSocketFactory and Connection: close
        StubHttpsConnection c1 = new StubHttpsConnection(new URL("https://example.invalid/app-1.apk"));
        StubHttpsConnection c2 = new StubHttpsConnection(new URL("https://example.invalid/app-2.apk"));
        UpdateFetch.configureConnection(c1);
        UpdateFetch.configureConnection(c2);
        SSLSocketFactory f1 = c1.getSSLSocketFactory();
        SSLSocketFactory f2 = c2.getSSLSocketFactory();
        check("fresh SSLSocketFactory per HTTPS attempt", f1 != null && f2 != null && f1 != f2, f1 + " vs " + f2);
        check("Connection: close set on HTTPS attempts",
                "close".equals(c1.getRequestProperty("Connection")) && "close".equals(c2.getRequestProperty("Connection")),
                c1.headers + " / " + c2.headers);

        for (File f : dir.listFiles()) f.delete();
        dir.delete();
        if (failures > 0) {
            System.out.println(failures + " failed");
            System.exit(1);
        }
        System.out.println("UpdateFetchTest: ok");
    }
}
