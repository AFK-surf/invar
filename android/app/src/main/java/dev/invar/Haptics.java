package dev.invar;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;
import android.os.VibrationEffect.Composition;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.provider.Settings;
import android.view.HapticFeedbackConstants;
import android.view.View;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;

final class Haptics {
    private Haptics() {}

    // Each pulse rises from rest and returns to rest. The pause precedes the pulse.
    private static final class Pulse {
        final int primitive, rise, fall, pause;
        final float intensity, sharpness;

        Pulse(int primitive, float intensity, float sharpness, int rise, int fall, int pause) {
            this.primitive = primitive;
            this.intensity = intensity;
            this.sharpness = sharpness;
            this.rise = rise;
            this.fall = fall;
            this.pause = pause;
        }
    }

    private static final Pulse[][] PATTERNS = {
        { new Pulse(Composition.PRIMITIVE_CLICK, .58f, .55f, 12, 20, 0) }, // Medium
        { new Pulse(Composition.PRIMITIVE_CLICK, .82f, 1f, 10, 12, 0) },  // Rigid
        { new Pulse(Composition.PRIMITIVE_TICK, .18f, .75f, 10, 10, 0) }, // Selection
        { new Pulse(Composition.PRIMITIVE_TICK, .42f, .60f, 10, 14, 0),   // Success
          new Pulse(Composition.PRIMITIVE_CLICK, .75f, .85f, 10, 20, 55) },
        { new Pulse(Composition.PRIMITIVE_CLICK, .90f, .65f, 10, 20, 0),  // Error
          new Pulse(Composition.PRIMITIVE_CLICK, .70f, .50f, 10, 20, 40),
          new Pulse(Composition.PRIMITIVE_CLICK, .55f, .35f, 10, 25, 40) },
        { new Pulse(Composition.PRIMITIVE_CLICK, .32f, .65f, 10, 14, 0) }, // Light
        { new Pulse(Composition.PRIMITIVE_TICK, .40f, .12f, 24, 32, 0) },  // Soft
        { new Pulse(Composition.PRIMITIVE_CLICK, 1f, .38f, 16, 38, 0) },    // Heavy
    };

    @SuppressWarnings("deprecation") // From API 33 the service applies the touch feedback setting.
    static void perform(View view, int kind, int sdk) {
        if (kind < 0 || kind >= PATTERNS.length || !view.isHapticFeedbackEnabled()) return;
        if (sdk >= 30) {
            try {
                Context context = view.getContext();
                if (sdk < 33 && Settings.System.getInt(context.getContentResolver(),
                        Settings.System.HAPTIC_FEEDBACK_ENABLED, 1) == 0) return;
                if (context.checkSelfPermission(Manifest.permission.VIBRATE) == PackageManager.PERMISSION_GRANTED) {
                    Vibrator vibrator = defaultVibrator(context, sdk);
                    if (vibrator != null && vibrator.hasVibrator() && vibrate(vibrator, kind, sdk)) return;
                }
            } catch (RuntimeException unavailable) {
                // Includes SecurityException from hosts with their own manifest or a denied vibration.
            }
        }
        view.performHapticFeedback(fallback(kind, sdk));
    }

    private static Vibrator defaultVibrator(Context context, int sdk) {
        if (sdk >= 31) {
            VibratorManager manager = context.getSystemService(VibratorManager.class);
            if (manager != null) {
                Vibrator vibrator = manager.getDefaultVibrator();
                if (vibrator != null) return vibrator;
            }
        }
        return context.getSystemService(Vibrator.class);
    }

    @SuppressWarnings("deprecation") // AudioAttributes on API 30-32.
    private static boolean vibrate(Vibrator vibrator, int kind, int sdk) {
        Pulse[] pulses = PATTERNS[kind];
        VibrationEffect effect = sdk >= 36 ? envelope(vibrator, pulses) : null;
        if (effect == null) {
            int[] ids = new int[pulses.length];
            for (int i = 0; i < ids.length; i++) ids[i] = pulses[i].primitive;
            if (sdk >= 31 && (kind == 6 || kind == 7)) {
                ids[0] = kind == 6 ? Composition.PRIMITIVE_LOW_TICK : Composition.PRIMITIVE_THUD;
            }
            if (!vibrator.areAllPrimitivesSupported(ids)) {
                // A scaled tick or click still distinguishes Soft and Heavy on simpler motors.
                if (ids[0] == pulses[0].primitive) return false;
                ids[0] = pulses[0].primitive;
                if (!vibrator.areAllPrimitivesSupported(ids)) return false;
            }
            Composition composition = VibrationEffect.startComposition();
            for (int i = 0; i < ids.length; i++) {
                composition.addPrimitive(ids[i], pulses[i].intensity, pulses[i].pause);
            }
            effect = composition.compose();
        }
        if (sdk >= 33) {
            vibrator.vibrate(effect, VibrationAttributes.createForUsage(VibrationAttributes.USAGE_TOUCH));
        } else {
            vibrator.vibrate(effect, new AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION).build());
        }
        return true;
    }

    // Resolve public API 36 methods once, on first use. Only the handles are device-independent.
    private static final class EnvelopeApi {
        static final EnvelopeApi INSTANCE = load();

        final Method supported, info, minDuration, maxDuration, maxSize, point, build;
        final Constructor<?> builder;

        private EnvelopeApi() throws ReflectiveOperationException {
            supported = Vibrator.class.getMethod("areEnvelopeEffectsSupported");
            info = Vibrator.class.getMethod("getEnvelopeEffectInfo");
            Class<?> limits = info.getReturnType();
            minDuration = limits.getMethod("getMinControlPointDurationMillis");
            maxDuration = limits.getMethod("getMaxControlPointDurationMillis");
            maxSize = limits.getMethod("getMaxSize");
            Class<?> type = Class.forName("android.os.VibrationEffect$BasicEnvelopeBuilder");
            builder = type.getConstructor();
            point = type.getMethod("addControlPoint", float.class, float.class, long.class);
            build = type.getMethod("build");
        }

        private static EnvelopeApi load() {
            try {
                return new EnvelopeApi();
            } catch (ReflectiveOperationException | RuntimeException unavailable) {
                return null;
            }
        }
    }

    private static VibrationEffect envelope(Vibrator vibrator, Pulse[] pulses) {
        EnvelopeApi api = EnvelopeApi.INSTANCE;
        try {
            if (api == null || !(boolean) api.supported.invoke(vibrator)) return null;
            Object info = api.info.invoke(vibrator);
            if (info == null) return null;
            long min = (long) api.minDuration.invoke(info);
            long max = (long) api.maxDuration.invoke(info);
            int size = (int) api.maxSize.invoke(info);
            if (min <= 0 || max < min) return null;
            int points = 1; // The service inserts the initial point at t = 0.
            for (Pulse p : pulses) points += p.pause > 0 ? 3 : 2;
            if (size > 0 && points > size) return null;

            Object builder = api.builder.newInstance();
            for (Pulse p : pulses) {
                if (p.pause > 0) api.point.invoke(builder, 0f, p.sharpness, Math.max(min, Math.min(max, p.pause)));
                api.point.invoke(builder, p.intensity, p.sharpness, Math.max(min, Math.min(max, p.rise)));
                api.point.invoke(builder, 0f, p.sharpness, Math.max(min, Math.min(max, p.fall)));
            }
            return (VibrationEffect) api.build.invoke(builder);
        } catch (ReflectiveOperationException | RuntimeException unavailable) {
            return null;
        }
    }

    private static int fallback(int kind, int sdk) {
        switch (kind) {
            case 0: return HapticFeedbackConstants.VIRTUAL_KEY;
            case 1: return HapticFeedbackConstants.CONTEXT_CLICK;
            case 2: return HapticFeedbackConstants.TEXT_HANDLE_MOVE;
            case 3: return sdk >= 30 ? HapticFeedbackConstants.CONFIRM : HapticFeedbackConstants.VIRTUAL_KEY;
            case 4: return sdk >= 30 ? HapticFeedbackConstants.REJECT : HapticFeedbackConstants.LONG_PRESS;
            case 5: return HapticFeedbackConstants.KEYBOARD_TAP;
            case 6: return HapticFeedbackConstants.CLOCK_TICK;
            default: return HapticFeedbackConstants.LONG_PRESS; // Heavy
        }
    }
}
