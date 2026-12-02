package com.example.app;

import dev.invar.Natives;
import dev.invar.NativesTestBridge;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** Pure-JDK external-package runtime test for {@link dev.invar.Natives}. */
public final class ExternalNativesRuntimeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        // 1. Register handler from an external Java package, verify once-only reply guard.
        int tellsBefore = NativesTestBridge.tellCount();
        Natives.put("ext.echo", (params, reply) -> {
            reply.ok("{\"got\":" + params + "}");
            reply.fail("ignored-second-reply");
        });
        int id1 = NativesTestBridge.call("ext.echo", "\"hi\"");
        check(NativesTestBridge.state(id1) == 1, "expected state 1, got " + NativesTestBridge.state(id1));
        check("{\"got\":\"hi\"}".equals(NativesTestBridge.result(id1)), "unexpected result: " + NativesTestBridge.result(id1));
        check(NativesTestBridge.tellCount() == tellsBefore + 1, "expected exactly 1 Native.tell notification");
        NativesTestBridge.end(id1);

        // 1b. Handler exception is logged and fails cleanly.
        Natives.put("ext.boom", (params, reply) -> { throw new IllegalStateException("boom"); });
        int idBoom = NativesTestBridge.call("ext.boom", "{}");
        check(NativesTestBridge.state(idBoom) == -1, "expected state -1 on thrown exception");
        check(NativesTestBridge.result(idBoom).contains("boom"), "expected exception message in result");
        check(NativesTestBridge.lastLog().contains("ext.boom"), "expected Host.log to record handler failure");
        NativesTestBridge.end(idBoom);
        Natives.remove("ext.boom");

        // 2. Async handler replying from a background thread.
        CountDownLatch started = new CountDownLatch(1);
        Natives.put("ext.async", (params, reply) -> {
            Thread t = new Thread(() -> {
                started.countDown();
                reply.ok("{\"async\":true}");
            });
            t.start();
        });
        int id2 = NativesTestBridge.call("ext.async", "{}");
        check(started.await(5, TimeUnit.SECONDS), "async thread did not start");
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
        while (NativesTestBridge.state(id2) == 0 && System.nanoTime() < deadline) {
            Thread.sleep(5);
        }
        check(NativesTestBridge.state(id2) == 1, "expected async state 1");
        check("{\"async\":true}".equals(NativesTestBridge.result(id2)), "unexpected async result");
        NativesTestBridge.end(id2);

        // 3. Remove handler + null-safe remove.
        Natives.remove("ext.echo");
        Natives.remove("ext.async");
        Natives.remove(null);
        int id3 = NativesTestBridge.call("ext.echo", "{}");
        check(NativesTestBridge.state(id3) == -1, "expected missing handler state -1");
        NativesTestBridge.end(id3);

        // 4. Encapsulation: no public constructor, internal dispatch methods stay non-public.
        for (Constructor<?> ctor : Natives.class.getDeclaredConstructors()) {
            check(!Modifier.isPublic(ctor.getModifiers()), "Natives constructor must not be public");
        }
        for (String internal : new String[] {"call", "state", "result", "end"}) {
            Method m = null;
            for (Method cand : Natives.class.getDeclaredMethods()) {
                if (cand.getName().equals(internal)) { m = cand; break; }
            }
            check(m != null, "missing internal method " + internal);
            check(!Modifier.isPublic(m.getModifiers()), "Natives." + internal + " must remain non-public");
        }

        System.out.println("ExternalNativesRuntimeTest: OK");
    }
}
