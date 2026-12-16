package dev.invar;

/**
 * A run's switches: INVAR_NAME in the process's environment (as MainActivity sets it from the intent's and the
 * manifest's), debug.invar.name among the debug properties adb sets. Where one is not said under its name, it is read
 * under the name it had before (MBUI_NAME, debug.mbui.name): what starts the app may still say that one. Nothing
 * writes the old names. Native code reads the same way (packages/host/native/invar_env.h).
 * TODO(remove after 2026-12-24): the old names, once what starts the apps says the new ones.
 */
final class Env {
    static final String PREFIX = "INVAR_", OLD_PREFIX = "MBUI_";
    static final String PROP_PREFIX = "debug.invar.", OLD_PROP_PREFIX = "debug.mbui.";

    /** The page's old name for window.invarHost, one with it (packages/host/native/invar_env.h's, the same JS). */
    static final String HOST_OLD_NAME = "mbuiHost";
    static final String HOST_OLD_NAME_JS = "Object.defineProperty(window,'mbuiHost',{configurable:true,get:function(){return window.invarHost},"
            + "set:function(v){window.invarHost=v}});";
    /** After an app's preload: where it took the old name away, the new one goes too. */
    static final String PRELOAD_TAIL_JS = "\n;if(!('mbuiHost' in window))delete window.invarHost;";

    private Env() {}

    /** Switch {@code name} (INVAR_...) as the environment says it, else its old name; null where neither is said. */
    static String get(String name) {
        String v = android.system.Os.getenv(name);
        if (v == null && name.startsWith(PREFIX)) v = android.system.Os.getenv(OLD_PREFIX + name.substring(PREFIX.length()));
        return v;
    }

    /** The old name of debug property {@code name} (debug.invar...), or null where it is none of the switches'. */
    static String oldProp(String name) {
        return name.startsWith(PROP_PREFIX) ? OLD_PROP_PREFIX + name.substring(PROP_PREFIX.length()) : null;
    }
}
