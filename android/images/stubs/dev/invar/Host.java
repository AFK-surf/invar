package dev.invar;

/** Host as far as Images needs it (ImagesNowTest). */
final class Host {
    static android.app.Activity activity;
    static int bench;

    static String said(String s) { return s; }

    static void log(String s) { System.err.println(s); }
}
