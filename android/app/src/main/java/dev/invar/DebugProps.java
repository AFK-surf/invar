package dev.invar;

import java.util.function.Supplier;

/**
 * The debug property switches (debug.invar.name) that open an intent's test hooks: where a read of one fails the switch
 * is unknown (null), and what it guards stays shut ({@link #hooksOpen}). Plain Java, for the unit test.
 */
final class DebugProps {
    private DebugProps() {}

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
}
