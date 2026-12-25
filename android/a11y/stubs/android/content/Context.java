package android.content;

public abstract class Context {
    public static final String ACCESSIBILITY_SERVICE = "accessibility";

    public abstract Object getSystemService(String name);

    public String getPackageName() {
        return "dev.invar.test";
    }

    public Context getApplicationContext() {
        return this;
    }
}
