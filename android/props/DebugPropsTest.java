package dev.invar;

import java.io.BufferedReader;
import java.io.StringReader;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;

/** Deterministic unit tests for {@link DebugProps} (plain Java, no Android): unset, set empty and set switches. */
public final class DebugPropsTest {
    private static int failures;

    private static void check(String what, Object got, Object want) {
        boolean ok = want == null ? got == null : want.equals(got);
        System.out.println((ok ? "ok   " : "FAIL ") + what + (ok ? "" : ": got " + got + ", want " + want));
        if (!ok) failures++;
    }

    private static final String NAME = "debug.invar.probe", OLD = "debug.old.probe";

    /** The device: its set properties; getprop prints "" for one not set; `listed` false: the listing fails. */
    private static String said(Map<String, String> set, boolean listed, int[] listings) {
        return DebugProps.said(NAME, OLD, n -> set.getOrDefault(n, ""), () -> {
            listings[0]++;
            return listed ? set.keySet() : null;
        });
    }

    public static void main(String[] args) throws Exception {
        int[] listings = {0};
        Map<String, String> set = new HashMap<>();
        check("neither set", said(set, true, listings), "");
        set.put(OLD, "1");
        check("only the old name set", said(set, true, listings), "1");
        check("only the old name set, the listing failing: unknown", said(set, false, listings), null);
        check("both reads failing: unknown", DebugProps.said(NAME, OLD, n -> null, () -> null), null);
        check("the new read failing, the old one empty: unknown",
                DebugProps.said(NAME, OLD, n -> n.equals(NAME) ? null : "", () -> null), null);
        check("the new read empty, the old one failing: unknown",
                DebugProps.said(NAME, OLD, n -> n.equals(NAME) ? "" : null, () -> java.util.Collections.emptySet()), null);
        check("the new read set, the old one failing: the new one's",
                DebugProps.said(NAME, OLD, n -> n.equals(NAME) ? "1" : null, () -> null), "1");
        set.put(NAME, "");
        check("the new one set empty stands over the old one's", said(set, true, listings), "");
        set.put(NAME, "0");
        check("the new one set", said(set, true, listings), "0");
        set.remove(OLD);
        set.put(NAME, "");
        listings[0] = 0;
        check("the new one empty, the old one not set", said(set, true, listings), "");
        check("no listing read where the old name says nothing", listings[0], 0);
        check("no old name", DebugProps.said(NAME, null, n -> "", () -> null), "");

        Set<String> names = DebugProps.parse(new BufferedReader(new StringReader(
                "[debug.invar.probe]: [u:object_r:debug_prop:s0]\n[debug.old.probe]: [u:object_r:debug_prop:s0]\n"
                        + "[ro.x]: [u:object_r:default_prop:s0]\nnot a property\n[]: [x]\n")));
        check("listing: set", names.contains(NAME), true);
        check("listing: the old one set", names.contains(OLD), true);
        check("listing: other lines left out", names.size(), 3);

        // MainActivity.testHooks's decision: unknown switches open nothing
        check("emulator, as_phone not set: open", DebugProps.hooksOpen(true, false, () -> "", () -> null), true);
        check("emulator, as_phone 0: open", DebugProps.hooksOpen(true, false, () -> "0", () -> null), true);
        check("emulator taken as a phone, release build: shut", DebugProps.hooksOpen(true, false, () -> "1", () -> "1"), false);
        check("emulator, as_phone unknown, release build: shut", DebugProps.hooksOpen(true, false, () -> null, () -> "1"), false);
        check("emulator, as_phone unknown, debug build, hooks 1: open", DebugProps.hooksOpen(true, true, () -> null, () -> "1"), true);
        check("phone, debug build, hooks 1: open", DebugProps.hooksOpen(false, true, () -> null, () -> "1"), true);
        check("phone, debug build, hooks unknown: shut", DebugProps.hooksOpen(false, true, () -> null, () -> null), false);
        check("phone, release build, hooks 1: shut", DebugProps.hooksOpen(false, false, () -> null, () -> "1"), false);
        // through the switches: the old name's as_phone 1, the listing failing: taken as a phone
        Map<String, String> emu = new HashMap<>();
        emu.put("debug.old.as_phone", "1");
        check("emulator, old as_phone 1, listing failing: shut", DebugProps.hooksOpen(true, false,
                () -> DebugProps.said("debug.invar.as_phone", "debug.old.as_phone", n -> emu.getOrDefault(n, ""), () -> null),
                () -> DebugProps.said("debug.invar.hooks", "debug.old.hooks", n -> emu.getOrDefault(n, ""), () -> null)),
                false);
        check("emulator, old as_phone 1, listed without the new one: shut", DebugProps.hooksOpen(true, false,
                () -> DebugProps.said("debug.invar.as_phone", "debug.old.as_phone", n -> emu.getOrDefault(n, ""), emu::keySet),
                () -> ""), false);

        if (failures > 0) {
            System.out.println(failures + " failure(s)");
            System.exit(1);
        }
        System.out.println("DebugPropsTest: all passed");
    }
}
