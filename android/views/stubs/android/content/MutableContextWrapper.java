package android.content;

public class MutableContextWrapper extends Context {
    private Context base;

    public MutableContextWrapper(Context base) {
        this.base = base;
    }

    public void setBaseContext(Context base) {
        this.base = base;
    }

    public Context getBaseContext() {
        return base;
    }
}
