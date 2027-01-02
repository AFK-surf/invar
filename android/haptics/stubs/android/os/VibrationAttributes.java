package android.os;

public class VibrationAttributes {
    public static VibrationAttributes createForUsage(int usage) {
        if (usage != 18) throw new AssertionError("expected touch");
        return new VibrationAttributes();
    }
}
