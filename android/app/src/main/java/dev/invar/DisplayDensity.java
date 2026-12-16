package dev.invar;

/** The pixels-per-dp value to keep when Android reports a new display density. */
final class DisplayDensity {
    private DisplayDensity() {}

    static float updated(float current, float next) {
        return next > 0f && Float.isFinite(next) ? next : current;
    }
}
