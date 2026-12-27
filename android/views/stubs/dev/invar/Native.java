package dev.invar;

final class Native {
    static final int OUTSIDE_STOOD = 2;
    static int contexts;

    static int imagesContext() {
        return contexts;
    }

    static void outside(int kind, int a, int b) {}
}
