package com.example.app;

import dev.invar.NativeViews;

/**
 * Compile-time contract test verifying external-package access to {@link NativeViews}
 * direct byte-stream hooks ({@link NativeViews.Direct}, {@link NativeViews.Answers},
 * {@link NativeViews#setDirect}, {@link NativeViews#direct}).
 */
public final class ExternalNativeViewsApiCompileTest {
    private ExternalNativeViewsApiCompileTest() {}

    private static Runnable directRead(String how, long offset, int length, NativeViews.Answers to) {
        to.answer(new byte[0], 0, false);
        return () -> {};
    }

    public static void exerciseNativeViews() {
        NativeViews.Direct reader = ExternalNativeViewsApiCompileTest::directRead;
        NativeViews.setDirect(reader);
        NativeViews.Direct installed = NativeViews.direct();
        if (installed != null) {
            Runnable cancel = installed.read("{}", 0L, 4096, (data, total, more) -> {});
            if (cancel != null) cancel.run();
        }
        NativeViews.setDirect(null);
    }
}
