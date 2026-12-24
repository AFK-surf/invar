package dev.invar;

/**
 * A run's switches: INVAR_NAME in the process's environment (as MainActivity sets it from the intent's and the
 * manifest's), debug.invar.name among the debug properties adb sets. Native code reads the same way
 * (packages/host/native/invar_env.h).
 */
final class Env {
    private Env() {}

    /** Switch {@code name} (INVAR_...) as the environment says it; null where it is not said. */
    static String get(String name) {
        return android.system.Os.getenv(name);
    }
}
