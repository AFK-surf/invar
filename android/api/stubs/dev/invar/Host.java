package dev.invar;

/** Test-only pure-JDK stub for Host when running Natives/Loopback unit tests outside Android. */
final class Host {
    static volatile String lastLog = "";

    static void log(String s) {
        lastLog = s;
    }
}
