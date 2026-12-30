package com.example.app;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.view.MotionEvent;

import dev.invar.Host;
import dev.invar.Keeps;
import dev.invar.Loopback;
import dev.invar.MainActivity;
import dev.invar.Native;
import dev.invar.Natives;
import dev.invar.Notices;
import dev.invar.Picks;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Collections;

/**
 * Compile-time contract test verifying that an Android app living in its own Java package
 * ({@code com.example.app}) can use every public {@code dev.invar.*} host extension entry point
 * without rewriting its package declaration into {@code dev.invar}.
 */
public final class ExternalHostApiCompileTest {
    private ExternalHostApiCompileTest() {}

    public static final class AppActivity extends MainActivity {
        @Override
        protected void onCreate(Bundle saved) {
            super.onCreate(saved);
        }

        @Override
        public boolean dispatchTouchEvent(MotionEvent ev) {
            return super.dispatchTouchEvent(ev);
        }
    }

    public static void exerciseHost(Context context) throws Exception {
        // Host state, main-thread handler, logging, and theme preference persistence
        MainActivity active = Host.activity();
        boolean resumed = Host.isResumed();
        Handler main = Host.mainHandler();
        if (active != null && resumed && main != null) {
            main.post(() -> Host.log("external package host ping"));
        }
        Host.saveThemePref(context, "dark");
        String pref = Host.cachedThemePref(context);
        boolean dark = Host.initialDark(context, false);
        Host.log("theme=" + pref + " dark=" + dark);

        // MainActivity metadata constants and background timestamp
        String envKey = MainActivity.META_ENV;
        String edgeKey = MainActivity.META_EDGE;
        String groundKey = MainActivity.META_GROUND;
        long hiddenAt = MainActivity.hiddenAt();
        Host.log(envKey + "," + edgeKey + "," + groundKey + ":" + hiddenAt);

        // Native message posting (String & pre-encoded UTF-8 bytes) and headless invar-logic dispatch
        Native.post("native:ext", "{\"ok\":true}");
        Native.postBytes("native:ext", "{\"ok\":true}".getBytes(StandardCharsets.UTF_8));
        Native.runOnLogic(() -> Host.log("external package logic ping"));

        // Natives bidirectional call handlers
        Natives.Handler handler = (params, reply) -> {
            if (params == null) reply.fail("missing");
            else reply.ok("{}");
        };
        Natives.put("ext.ping", handler);
        Natives.remove("ext.ping");

        // Notices intent extra, show, cancel, push token
        Intent open = new Intent(context, MainActivity.class).putExtra(Notices.OPENS, "chat:1");
        Host.log("intent=" + open.getStringExtra(Notices.OPENS));
        Notices.token("fcm-token-demo");
        Notices.show(context, "Messages", "tag-1", "Title", "Body", "chat:1");
        Notices.cancel("tag-1");

        // Keeps & Picks ranged file access
        byte[] kept = Keeps.read("Download/sample.bin", 0L, 64L);
        Host.log("kept=" + (kept == null ? 0 : kept.length));
        try {
            byte[] chunk = Picks.read(1, 0L, 64L);
            String sha = Picks.hash(1);
            Host.log("picked=" + chunk.length + " sha=" + sha);
        } catch (IOException ignored) {
            // expected when no pick is held
        } finally {
            Picks.release(1);
        }

        // Loopback HTTP listener
        Loopback.Taker taker = (Loopback.Asked req) -> {
            if (req == null) return;
            Host.log(req.method + " " + req.path + " " + req.header("Host") + " " + req.json()
                    + " body=" + req.body.length);
            Loopback.respond(1, req.request, 200,
                    Collections.singletonList(new String[] {"Content-Type", "text/plain"}),
                    "ok".getBytes(StandardCharsets.UTF_8));
        };
        int lid = Loopback.open("127.0.0.1", 0, taker);
        int port = Loopback.port(lid);
        Host.log("loopback=" + port);
        Loopback.close(lid);
    }
}
