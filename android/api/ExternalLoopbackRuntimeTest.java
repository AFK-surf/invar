package com.example.app;

import dev.invar.Loopback;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Modifier;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

/** Pure-JDK external-package runtime test for {@link dev.invar.Loopback}. */
public final class ExternalLoopbackRuntimeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void expectIllegalArg(Runnable r, String label) {
        try {
            r.run();
            throw new AssertionError("expected IllegalArgumentException for " + label);
        } catch (IllegalArgumentException expected) {
            // ok
        }
    }

    private static String sendRaw(int port, String rawReq) throws Exception {
        try (Socket s = new Socket("127.0.0.1", port)) {
            s.setSoTimeout(5000);
            OutputStream out = s.getOutputStream();
            out.write(rawReq.getBytes(StandardCharsets.UTF_8));
            out.flush();
            InputStream in = s.getInputStream();
            ByteArrayOutputStream resp = new ByteArrayOutputStream();
            byte[] buf = new byte[1024];
            for (int r; (r = in.read(buf)) > 0; ) resp.write(buf, 0, r);
            return new String(resp.toByteArray(), StandardCharsets.UTF_8);
        }
    }

    public static void main(String[] args) throws Exception {
        // 1. Argument validation from external package.
        expectIllegalArg(() -> {
            try { Loopback.open(null, 0, r -> {}); } catch (Exception e) { if (e instanceof RuntimeException) throw (RuntimeException) e; throw new AssertionError(e); }
        }, "null host");
        expectIllegalArg(() -> {
            try { Loopback.open("127.0.0.1", 0, null); } catch (Exception e) { if (e instanceof RuntimeException) throw (RuntimeException) e; throw new AssertionError(e); }
        }, "null taker");
        expectIllegalArg(() -> {
            try { Loopback.open("8.8.8.8", 0, r -> {}); } catch (Exception e) { if (e instanceof RuntimeException) throw (RuntimeException) e; throw new AssertionError(e); }
        }, "non-loopback host");

        // 2. End-to-end HTTP POST + custom headers + null headers/body response + close notification.
        BlockingQueue<Loopback.Asked> received = new LinkedBlockingQueue<>();
        CountDownLatch closed = new CountDownLatch(1);
        int lid = Loopback.open("127.0.0.1", 0, r -> {
            if (r == null) closed.countDown();
            else received.add(r);
        });
        int port = Loopback.port(lid);
        check(port > 0, "expected ephemeral port > 0, got " + port);

        Thread client1 = new Thread(() -> {
            try {
                String body = "hello-invar";
                String req = "POST /cb?code=ok HTTP/1.1\r\n"
                        + "Host: 127.0.0.1\r\n"
                        + "X-Custom: val-42\r\n"
                        + "Content-Length: " + body.length() + "\r\n\r\n"
                        + body;
                String resp = sendRaw(port, req);
                check(resp.startsWith("HTTP/1.1 200 OK\r\n"), "unexpected status line: " + resp);
                check(resp.contains("X-Reply: yes\r\n"), "missing X-Reply header: " + resp);
                check(resp.endsWith("\r\n\r\nworld"), "unexpected body: " + resp);
            } catch (Throwable t) {
                throw new RuntimeException(t);
            }
        });
        final Throwable[] err1 = new Throwable[1];
        client1.setUncaughtExceptionHandler((t, e) -> err1[0] = e);
        client1.start();

        Loopback.Asked req1 = received.poll(5, TimeUnit.SECONDS);
        check(req1 != null, "timed out waiting for POST request");
        check("POST".equals(req1.method), "expected POST, got " + req1.method);
        check("/cb?code=ok".equals(req1.path), "expected /cb?code=ok, got " + req1.path);
        check("val-42".equals(req1.header("x-custom")), "expected case-insensitive header lookup");
        check("".equals(req1.header(null)), "expected empty string for null header name");
        check("hello-invar".equals(new String(req1.body, StandardCharsets.UTF_8)), "unexpected request body");
        check(req1.json().contains("\"method\":\"POST\"") && req1.json().contains("\"/cb?code=ok\""),
                "unexpected json: " + req1.json());
        Loopback.respond(lid, req1.request, 200,
                Collections.singletonList(new String[] {"X-Reply", "yes"}),
                "world".getBytes(StandardCharsets.UTF_8));
        client1.join(5000);
        if (err1[0] != null) throw new AssertionError("client1 failed", err1[0]);

        // 3. Respond with null headers & null body (must not NPE).
        final Throwable[] err2 = new Throwable[1];
        Thread client2 = new Thread(() -> {
            try {
                String resp = sendRaw(port, "GET /empty HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
                check(resp.startsWith("HTTP/1.1 204 "), "expected 204, got: " + resp);
            } catch (Throwable t) {
                throw new RuntimeException(t);
            }
        });
        client2.setUncaughtExceptionHandler((t, e) -> err2[0] = e);
        client2.start();
        Loopback.Asked req2 = received.poll(5, TimeUnit.SECONDS);
        check(req2 != null, "timed out waiting for GET request");
        Loopback.respond(lid, req2.request, 204, null, null);
        client2.join(5000);
        if (err2[0] != null) throw new AssertionError("client2 failed", err2[0]);

        // 4. Close notifies taker with null and clears port.
        Loopback.close(lid);
        check(closed.await(5, TimeUnit.SECONDS), "expected close notification");
        check(Loopback.port(lid) == 0, "expected port 0 after close");

        // 5. Encapsulation: Loopback & Loopback.Asked have no public constructors.
        for (Constructor<?> ctor : Loopback.class.getDeclaredConstructors()) {
            check(!Modifier.isPublic(ctor.getModifiers()), "Loopback constructor must not be public");
        }
        for (Constructor<?> ctor : Loopback.Asked.class.getDeclaredConstructors()) {
            check(!Modifier.isPublic(ctor.getModifiers()), "Loopback.Asked constructor must not be public");
        }

        System.out.println("ExternalLoopbackRuntimeTest: OK");
    }
}
