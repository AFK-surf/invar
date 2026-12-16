package dev.invar;

import java.io.BufferedReader;
import java.io.IOException;
import java.util.HashSet;
import java.util.Set;
import java.util.function.Function;
import java.util.function.Supplier;

/**
 * A debug property switch (debug.invar.name), else its old name's (Env.oldProp), as the environment's are read
 * (Env.get): a property set, even to the empty string, stands over its old name's. Properties are never removed;
 * {@code adb shell setprop debug.invar.name ""} is how a shell takes one back, and it must not bring back the old
 * name's value. {@code getprop name} prints the same empty line for a property set empty and one never set, so where
 * the new one reads empty and the old one says something, whether the new one is set at all is read from
 * {@code getprop -Z}'s listing of every set property with its SELinux context in place of its value
 * ({@code [name]: [u:object_r:...]}, set empty ones included; Android 11's getprop, the minSdk's): no value in it, so no
 * line of it can be a part of one. Only the old name's value is ever taken on the listing's word that the new one is
 * not set, and only from a listing read whole; where a read or the listing fails the switch is unknown (null), and
 * what it guards stays shut ({@link #hooksOpen}). Plain Java, for the unit test.
 */
final class DebugProps {
    private DebugProps() {}

    /**
     * Property {@code name}: {@code get} reads one property's value as getprop prints it ("" where it is not set),
     * {@code oldName} its old name (or null), {@code listing} the names getprop lists as set, or null where it could not
     * be read whole. Null where it is unknown: a read failing, or the listing where it is needed.
     */
    static String said(String name, String oldName, Function<String, String> get, Supplier<Set<String>> listing) {
        String v = get.apply(name);
        if (v != null && !v.isEmpty()) return v;
        if (oldName == null) return v;
        String old = get.apply(oldName);
        if (old == null) return null;
        if (old.isEmpty()) return v;
        Set<String> set = listing.get();
        if (set == null) return null;
        return set.contains(name) ? v : old;
    }

    /**
     * Whether an intent's test hooks are taken (MainActivity.testHooks): on an emulator unless it is told to be taken as a
     * phone ({@code asPhone} "1"); on a phone, or an emulator taken as one, by a debug build the shell has opened them in
     * ({@code hooks} "1"). A switch not known (null) opens nothing: an emulator whose {@code asPhone} is unknown is taken
     * as a phone. Each switch read only where it decides.
     */
    static boolean hooksOpen(boolean emulator, boolean debuggable, Supplier<String> asPhone, Supplier<String> hooks) {
        if (emulator) {
            String p = asPhone.get();
            if (p != null && !"1".equals(p)) return true;
        }
        return debuggable && "1".equals(hooks.get());
    }

    /** The names in {@code getprop -Z}'s listing ({@code [name]: [context]} a line); a line of another shape is left out. */
    static Set<String> parse(BufferedReader in) throws IOException {
        Set<String> out = new HashSet<>();
        for (String line; (line = in.readLine()) != null; ) {
            int mid = line.indexOf("]: [");
            if (!line.startsWith("[") || mid < 2) continue;
            out.add(line.substring(1, mid));
        }
        return out;
    }
}
