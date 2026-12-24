package dev.invar;

/** Deterministic unit tests for {@link DebugProps} (plain Java, no Android): unset, unknown and set switches. */
public final class DebugPropsTest {
    private static int failures;

    private static void check(String what, Object got, Object want) {
        boolean ok = want == null ? got == null : want.equals(got);
        System.out.println((ok ? "ok   " : "FAIL ") + what + (ok ? "" : ": got " + got + ", want " + want));
        if (!ok) failures++;
    }

    public static void main(String[] args) throws Exception {
        // MainActivity.testHooks's decision: unknown switches open nothing
        check("emulator, as_phone not set: open", DebugProps.hooksOpen(true, false, () -> "", () -> null), true);
        check("emulator, as_phone 0: open", DebugProps.hooksOpen(true, false, () -> "0", () -> null), true);
        check("emulator taken as a phone, release build: shut", DebugProps.hooksOpen(true, false, () -> "1", () -> "1"), false);
        check("emulator, as_phone unknown, release build: shut", DebugProps.hooksOpen(true, false, () -> null, () -> "1"), false);
        check("emulator, as_phone unknown, debug build, hooks 1: open", DebugProps.hooksOpen(true, true, () -> null, () -> "1"), true);
        check("phone, debug build, hooks 1: open", DebugProps.hooksOpen(false, true, () -> null, () -> "1"), true);
        check("phone, debug build, hooks unknown: shut", DebugProps.hooksOpen(false, true, () -> null, () -> null), false);
        check("phone, release build, hooks 1: shut", DebugProps.hooksOpen(false, false, () -> null, () -> "1"), false);
        int[] reads = {0};
        DebugProps.hooksOpen(true, false, () -> "0", () -> {
            reads[0]++;
            return "1";
        });
        check("hooks not read where as_phone decides", reads[0], 0);

        if (failures > 0) {
            System.out.println(failures + " failure(s)");
            System.exit(1);
        }
        System.out.println("DebugPropsTest: all passed");
    }
}
