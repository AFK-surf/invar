package dev.invar;

/** Test-only package bridge to invoke package-private Natives dispatch from external-package tests. */
public final class NativesTestBridge {
    private NativesTestBridge() {}

    public static int call(String name, String params) {
        return Natives.call(name, params);
    }

    public static int state(int id) {
        return Natives.state(id);
    }

    public static String result(int id) {
        return Natives.result(id);
    }

    public static void end(int id) {
        Natives.end(id);
    }

    public static int tellCount() {
        return Native.tellCount.get();
    }

    public static String lastLog() {
        return Host.lastLog;
    }
}
