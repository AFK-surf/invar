package dev.invar;

import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.os.vibrator.VibratorEnvelopeEffectInfo;
import android.provider.Settings;
import android.view.View;

import static android.view.HapticFeedbackConstants.*;

public class HapticsTest {
    // Public Android primitive IDs, recorded from the host compiled against android.jar.
    private static final int CLICK = 1, THUD = 2, TICK = 7, LOW_TICK = 8;

    private static void check(boolean condition) {
        if (!condition) throw new AssertionError();
    }

    private static void fallback(View view, int kind, int sdk, int expected) {
        Haptics.perform(view, kind, sdk);
        check(view.fallback == expected);
        check(view.context.vibrator == null || view.context.vibrator.effect == null);
    }

    private static VibrationEffect success(VibratorEnvelopeEffectInfo info) {
        View view = new View();
        Vibrator motor = view.context.vibrator;
        motor.envelopes = true;
        motor.info = info;
        Haptics.perform(view, 3, 36);
        check(view.fallback == -1 && motor.effect.count == 2);
        return motor.effect;
    }

    private static void envelopeLimits() {
        // Success has five explicit points and the service adds the initial point.
        VibrationEffect clamped = success(new VibratorEnvelopeEffectInfo(20, 30, 6));
        check(clamped.durations.equals(java.util.Arrays.asList(20L, 20L, 30L, 20L, 20L)));
        check(success(new VibratorEnvelopeEffectInfo(20, 30, 5)).firstId == TICK);
        check(success(new VibratorEnvelopeEffectInfo(1, 100, 0)).durations.equals(
                java.util.Arrays.asList(10L, 14L, 55L, 10L, 20L)));
        check(success(new VibratorEnvelopeEffectInfo(0, 30, 6)).firstId == TICK);
        check(success(new VibratorEnvelopeEffectInfo(20, 19, 6)).firstId == TICK);
        check(success(null).firstId == TICK);
        try {
            new VibrationEffect.BasicEnvelopeBuilder().build();
            throw new AssertionError("empty envelope accepted");
        } catch (IllegalStateException expected) {
            // The real builder requires at least one control point.
        }
    }

    private static void vibratorService() {
        View view = new View();
        view.context.manager = new VibratorManager();
        Vibrator preferred = new Vibrator();
        view.context.manager.vibrator = preferred;
        Haptics.perform(view, 2, 30);
        check(view.context.vibrator.effect.firstId == TICK && preferred.effect == null);
        Haptics.perform(view, 1, 31);
        check(preferred.effect.firstId == CLICK);

        View empty = new View();
        empty.context.manager = new VibratorManager();
        Haptics.perform(empty, 2, 31);
        check(empty.context.vibrator.effect.firstId == TICK);

        Settings.System.enabled = 0;
        fallback(new View(), 7, 30, -1);
        fallback(new View(), 7, 32, -1);
        View modern = new View();
        Haptics.perform(modern, 7, 33);
        check(modern.context.vibrator.touch && modern.context.vibrator.effect != null);
        Settings.System.enabled = 1;
    }

    public static void main(String[] args) {
        int[] constants = { VIRTUAL_KEY, CONTEXT_CLICK, TEXT_HANDLE_MOVE, CONFIRM,
                REJECT, KEYBOARD_TAP, CLOCK_TICK, LONG_PRESS };
        int[] counts = { 1, 1, 1, 2, 3, 1, 1, 1 };
        int[] ids = { CLICK, CLICK, TICK, TICK, CLICK, CLICK, LOW_TICK, THUD };
        float[] peaks = { .58f, .82f, .18f, .75f, .90f, .32f, .40f, 1f };
        for (int kind = 0; kind < 8; kind++) {
            for (int sdk : new int[]{30, 31, 32, 33, 35, 36}) {
                View view = new View();
                Vibrator motor = view.context.vibrator;
                motor.envelopes = true;
                Haptics.perform(view, kind, sdk);
                VibrationEffect effect = motor.effect;
                check(view.fallback == -1 && effect != null && motor.touch == (sdk >= 33));
                check(effect.count == counts[kind] && effect.peak == peaks[kind]);
                check(motor.probes == (sdk >= 36 ? 1 : 0));
                if (sdk == 36) {
                    check(effect.firstId == 0 && effect.sharpness > 0);
                    if (kind == 1) check(effect.sharpness == 1);
                    if (kind == 6) check(effect.sharpness < .2f);
                } else {
                    int expected = sdk == 30 && kind == 6 ? TICK : sdk == 30 && kind == 7 ? CLICK : ids[kind];
                    check(effect.firstId == expected);
                }
            }
            View denied = new View();
            denied.context.permission = -1;
            fallback(denied, kind, 36, constants[kind]);
            fallback(new View(), kind, 29, kind == 3 ? VIRTUAL_KEY : kind == 4 ? LONG_PRESS : constants[kind]);
        }

        View limited = new View();
        limited.context.vibrator.unsupported = THUD;
        Haptics.perform(limited, 7, 36);
        check(limited.context.vibrator.effect.firstId == CLICK);
        View noLowTick = new View();
        noLowTick.context.vibrator.unsupported = LOW_TICK;
        Haptics.perform(noLowTick, 6, 31);
        check(noLowTick.context.vibrator.effect.firstId == TICK);
        View missingClick = new View();
        missingClick.context.vibrator.unsupported = CLICK;
        fallback(missingClick, 3, 36, CONFIRM);

        View broken = new View();
        broken.context.vibrator.envelopes = true;
        VibrationEffect.failBuild = true;
        Haptics.perform(broken, 6, 36);
        VibrationEffect.failBuild = false;
        check(broken.context.vibrator.effect.firstId == LOW_TICK);

        for (RuntimeException failure : new RuntimeException[]{new SecurityException(), new IllegalStateException()}) {
            View view = new View();
            view.context.vibrator.failure = failure;
            fallback(view, 7, 36, LONG_PRESS);
        }
        View missing = new View();
        missing.context.vibrator = null;
        fallback(missing, 0, 36, VIRTUAL_KEY);
        View absent = new View();
        absent.context.vibrator.present = false;
        fallback(absent, 7, 30, LONG_PRESS);
        fallback(new View(), -1, 36, -1);
        fallback(new View(), 8, 36, -1);
        View disabled = new View();
        disabled.enabled = false;
        fallback(disabled, 0, 36, -1);
        envelopeLimits();
        vibratorService();
        System.out.println("HapticsTest: ok");
    }
}
