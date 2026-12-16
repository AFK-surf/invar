package dev.invar;

public final class DisplayDensityTest {
    public static void main(String[] args) {
        float[] invalid = {0f, -0f, -1f, Float.NaN, Float.POSITIVE_INFINITY, Float.NEGATIVE_INFINITY};
        float density = DisplayDensity.updated(1f, 2.625f);
        check(density == 2.625f, "valid initial density");
        for (float bad : invalid) {
            check(DisplayDensity.updated(1f, bad) == 1f, "constructor fallback for " + bad);
            check(DisplayDensity.updated(density, bad) == density, "invalid update " + bad);
        }
        check(DisplayDensity.updated(density, 2.625f) == density, "same density");
        float changed = DisplayDensity.updated(density, 1.5f);
        check(changed != density && changed == 1.5f, "changed density");
        check(DisplayDensity.updated(changed, 1.5f) == changed, "repeated change");
        check(DisplayDensity.updated(changed, 2.625f) == density, "return to the original density");
        System.out.println("DisplayDensityTest: all passed");
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }
}
