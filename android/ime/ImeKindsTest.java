package dev.invar;

import android.text.InputType;
import android.view.inputmethod.EditorInfo;

/**
 * The keyboard asked for each hostapi ime_action (ImeKinds, MBView.onCreateInputConnection's EditorInfo). Compiled
 * against android.jar, run on a JVM: its constants are compiled in (scripts/check-android-host.sh step 4).
 */
public final class ImeKindsTest {
    private static int failures;

    private static void expect(String name, int actual, int expected) {
        if (actual != expected) {
            System.err.println("FAIL " + name + ": got 0x" + Integer.toHexString(actual) + ", expected 0x"
                    + Integer.toHexString(expected));
            failures++;
        }
    }

    public static void main(String[] args) {
        final int shown = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
        final int none = EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_NO_ENTER_ACTION | shown;
        final int multi = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE;
        // (kind, input type, options): every kind the app says, its Enter as the keyboard's action or the field's own
        int[][] want = {
            {0, multi, none},
            {1, InputType.TYPE_CLASS_TEXT, EditorInfo.IME_ACTION_SEARCH | shown},
            {2, InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI, EditorInfo.IME_ACTION_GO | shown},
            {3, InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_DONE | shown},
            {4, InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD,
                none | EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING},
            {5, InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS, none},
            {6, InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS, none},
            {7, InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL, EditorInfo.IME_ACTION_DONE | shown},
            // (a document's whose paste takes HTML: the keyboard as none's)
            {8, multi, none},
            // (a kind it does not know: none's)
            {9, multi, none},
            {-1, multi, none},
        };
        for (int[] w : want) {
            expect("kind " + w[0] + " input type", ImeKinds.inputType(w[0]), w[1]);
            expect("kind " + w[0] + " options", ImeKinds.imeOptions(w[0]), w[2]);
        }
        // A number with a fraction's is a number's with the decimal separator, nothing else: the same class and Done.
        expect("decimal is the number's class", ImeKinds.inputType(7) & InputType.TYPE_MASK_CLASS, InputType.TYPE_CLASS_NUMBER);
        expect("decimal flag only on 7", ImeKinds.inputType(3) & InputType.TYPE_NUMBER_FLAG_DECIMAL, 0);
        expect("decimal not signed", ImeKinds.inputType(7) & InputType.TYPE_NUMBER_FLAG_SIGNED, 0);
        expect("decimal's Enter the number's Done", ImeKinds.imeOptions(7) & EditorInfo.IME_MASK_ACTION,
                ImeKinds.imeOptions(3) & EditorInfo.IME_MASK_ACTION);
        if (failures > 0) {
            System.err.println("ImeKindsTest: " + failures + " failure(s)");
            System.exit(1);
        }
        System.out.println("ImeKindsTest: ok");
    }
}
