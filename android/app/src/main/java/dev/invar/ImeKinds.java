package dev.invar;

import android.text.InputType;
import android.view.inputmethod.EditorInfo;

/**
 * The keyboard an input method is asked for, for the kind of field the app says is about to type (hostapi
 * ime_action: 0 none, 1 a search's, 2 an address's, 3 a number's, 4 a secret's, 5 an email address's, 6 words taken
 * as typed, 7 a number with a fraction's, 8 a document's whose paste takes HTML: the keyboard as none's), as MBView.onCreateInputConnection puts it in its EditorInfo. Constants
 * alone, read from android.jar as it is compiled: android/ime/ImeKindsTest runs it on a JVM
 * (scripts/check-android-host.sh).
 */
final class ImeKinds {
    private ImeKinds() {}

    /** What every kind asks: no extracted text view, no full-screen editor (landscape). */
    static final int SHOWN = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;

    /** EditorInfo.inputType for a kind: a kind it does not know as none (multi-line text). */
    static int inputType(int action) {
        switch (action) {
            // a search field's: one line
            case 1: return InputType.TYPE_CLASS_TEXT;
            // an address's: the keyboard's for addresses
            case 2: return InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI;
            // a number's: digits
            case 3: return InputType.TYPE_CLASS_NUMBER;
            // a secret's (a token, a password): a password's keyboard
            case 4: return InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD;
            // an email address's: the keyboard's for addresses with @
            case 5: return InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
            // words taken as typed (a server's id, a code): nothing corrected or suggested
            case 6: return InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            // a number with a fraction's (an amount): digits and the locale's decimal separator
            case 7: return InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL;
            // none: many lines, the field's Enter its own
            default: return InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE;
        }
    }

    /** EditorInfo.imeOptions for a kind: its Enter the keyboard's action where it has one, else the field's own. */
    static int imeOptions(int action) {
        switch (action) {
            case 1: return EditorInfo.IME_ACTION_SEARCH | SHOWN;
            case 2: return EditorInfo.IME_ACTION_GO | SHOWN;
            case 3:
            case 7: return EditorInfo.IME_ACTION_DONE | SHOWN;
            // a secret's: nothing of it learnt
            case 4: return EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_NO_ENTER_ACTION
                    | EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING | SHOWN;
            default: return EditorInfo.IME_ACTION_NONE | EditorInfo.IME_FLAG_NO_ENTER_ACTION | SHOWN;
        }
    }
}
