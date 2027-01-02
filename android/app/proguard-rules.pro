# Canonical R8 keep rules for Invar's Android host (`dev.invar.*`).
#
# Pass this file to R8 (`--pg-conf`) alongside any app-specific keep rules.
# Rules are scoped to the exact runtime entry points required by Invar so R8 can
# still shrink unused host code and obfuscate unrelated app classes.
#
# RuntimeVisibleAnnotations is required so Android WebView retains
# @JavascriptInterface on NativeViews.NView.Bridge.post(String) on target API >= 17.
-keepattributes SourceFile,LineNumberTable,RuntimeVisibleAnnotations

# WebView @JavascriptInterface bridge (invarHost.post).
-keepclasseswithmembers class dev.invar.** {
    @android.webkit.JavascriptInterface <methods>;
}

# Static JNI entry points (Java_dev_invar_* symbols in android_host.c).
-keepclasseswithmembers class dev.invar.** {
    native <methods>;
}

# AndroidManifest.xml components (+ OverActivity for downstream translucent share sheets).
-keep public class dev.invar.MainActivity {
    public <init>();
    public static final java.lang.String META_ENV;
    public static final java.lang.String META_EDGE;
    public static final java.lang.String META_GROUND;
    public static long hiddenAt();
    public void onWindowFocusChanged(boolean);
    public void onConfigurationChanged(android.content.res.Configuration);
    public void onRequestPermissionsResult(int, java.lang.String[], int[]);
    public void onBackPressed();
    public void onTrimMemory(int);
}
-keep public class dev.invar.OverActivity {
    public <init>();
}
-keep public class dev.invar.Shares$Files {
    public <init>();
}
-keep public class dev.invar.Updates$InstallResult {
    public <init>();
}
-keep public class dev.invar.Updates$Job {
    public <init>();
}
-keep public class dev.invar.Updates$Replaced {
    public <init>();
}
-keep public class dev.invar.LoginService {
    public <init>();
}

# Public extension APIs (matches scripts/check-android-host.sh allowlist + callback interfaces).
-keep public class dev.invar.Host {
    public static dev.invar.MainActivity activity();
    public static boolean isResumed();
    public static android.os.Handler mainHandler();
    public static java.lang.String cachedThemePref(android.content.Context);
    public static boolean initialDark(android.content.Context, boolean);
    public static void saveThemePref(android.content.Context, java.lang.String);
    public static void log(java.lang.String);
}
-keep public class dev.invar.Keeps {
    public static byte[] read(java.lang.String, long, long);
}
-keep public class dev.invar.Loopback {
    public static int open(java.lang.String, int, dev.invar.Loopback$Taker);
    public static int port(int);
    public static void respond(int, long, int, java.util.List, byte[]);
    public static void close(int);
}
-keep public interface dev.invar.Loopback$Taker {
    public abstract void took(dev.invar.Loopback$Asked);
}
-keep public class dev.invar.Loopback$Asked {
    public final long request;
    public final java.lang.String method;
    public final java.lang.String path;
    public final java.util.List headers;
    public final byte[] body;
    public java.lang.String header(java.lang.String);
    public java.lang.String json();
}
-keep public class dev.invar.Native {
    public static void postBytes(java.lang.String, byte[]);
    public static void post(java.lang.String, java.lang.String);
    public static void runOnLogic(java.lang.Runnable);
}
-keep public class dev.invar.Natives {
    public static void put(java.lang.String, dev.invar.Natives$Handler);
    public static void remove(java.lang.String);
}
-keep public interface dev.invar.Natives$Handler {
    public abstract void call(java.lang.String, dev.invar.Natives$Reply);
}
-keep public interface dev.invar.Natives$Reply {
    public abstract void ok(java.lang.String);
    public abstract void fail(java.lang.String);
}
-keep public class dev.invar.Notices {
    public static final java.lang.String OPENS;
    public static void show(android.content.Context, java.lang.String, java.lang.String, java.lang.String, java.lang.String, java.lang.String);
    public static void cancel(java.lang.String);
    public static void token(java.lang.String);
}
-keep public class dev.invar.Picks {
    public static byte[] read(int, long, long);
    public static java.lang.String hash(int);
    public static void release(int);
}
-keep public class dev.invar.NativeViews {
    public static void setDirect(dev.invar.NativeViews$Direct);
    public static dev.invar.NativeViews$Direct direct();
}
-keep public interface dev.invar.NativeViews$Direct {
    public abstract java.lang.Runnable read(java.lang.String, long, int, dev.invar.NativeViews$Answers);
}
-keep public interface dev.invar.NativeViews$Answers {
    public abstract void answer(byte[], double, boolean);
}

# C -> Java JNI lookups (packages/host/native/android_host.c + android_device.h).
-keep class dev.invar.Autofills {
    static int able();
    static int ask(java.lang.String);
    static void end();
    static java.lang.String take();
}
-keep class dev.invar.BrowserLogin {
    static java.lang.String back(int);
    static void closeTab();
    static void end(int);
    static int open(int, java.lang.String);
    static boolean openTab(java.lang.String);
    static int port(int);
    static int start(java.lang.String, java.lang.String);
}
-keep class dev.invar.CameraLuma$Frame {
    byte[] data;
    int height;
    int width;
}
-keep class dev.invar.Device {
    static void clipEnd(int);
    static java.lang.String clipHtml(int);
    static int clipPicture(int);
    static byte[] clipPng(int);
    static int clipRead();
    static void clipSet(java.lang.String, byte[], java.lang.String);
    static int clipState(int);
    static java.lang.String clipText(int);
    static boolean copyShown();
    static void haptic(int);
    static void imeAction(int);
    static double imeInset();
    static void keepAwake(boolean);
    static void keyCatch(int);
}
-keep class dev.invar.Gallery {
    static int access();
    static int answers();
    static void ask();
    static int read();
    static void readEnd(int);
    static java.lang.String readRows(int);
    static int readState(int);
}
-keep class dev.invar.Host {
    static void a11yTree(java.lang.String);
    static void backEnabled(boolean);
    static int benchMode();
    static java.lang.String charsetDecode(byte[], java.lang.String);
    static boolean charsetKnown(java.lang.String);
    static void clipboardSecretOff();
    static boolean clipboardSecretResult(java.lang.String, double);
    static boolean clipboardSetHtmlResult(java.lang.String, java.lang.String);
    static boolean clipboardSetResult(java.lang.String);
    static java.lang.String dataRoot();
    static double displayHz();
    static int drive(int, java.lang.String);
    static void exit(int);
    static float fontScale();
    static boolean framesPaced(double);
    static void imeFieldSession(int);
    static void imeLetGo();
    static int increaseContrast();
    static int keyboard();
    static int localeCompare(byte[], byte[], byte[]);
    static void log(java.lang.String);
    static int nativePointing();
    static boolean openUrl(java.lang.String);
    static void overDone(boolean);
    static void posted();
    static java.lang.String preferredLanguages();
    static int reduceMotion();
    static void requestFrame();
    static void setDark(boolean);
    static void setIme(boolean, double, double, double, double, java.lang.String, int, int);
    static void setSideways(boolean);
    static void setSystemBarsHidden(boolean);
    static boolean setTurnable(boolean);
    static boolean startDrive(long);
    static boolean systemDark();
    static void textMenu(boolean, double, double, double, double, int);
    static void textMenuOwn(java.lang.String);
    static java.lang.String versionName();
    static void wakeAfter(double);
    static boolean webViewAvailable();
    static boolean windowSetExcludeFromCapture(int, boolean);
    static double wordAt(java.lang.String, int);
}
-keep class dev.invar.Images {
    static void free(int);
    static void hold();
    static void load(int, java.lang.String, byte[], int);
    static void loadNow(int, byte[], int);
    static void pump();
    static void reload();
}
-keep class dev.invar.Keeps {
    static int append(int, byte[]);
    static int begin(java.lang.String, java.lang.String, int);
    static void end(int);
    static void finish(int);
    static int state(int);
    static java.lang.String where(int);
}
-keep class dev.invar.LoginService {
    static void words(java.lang.String, java.lang.String, java.lang.String);
}
-keep class dev.invar.MBText {
    static void ahead(int[], int);
    static int atlasGeneration();
    static void atlasPages(boolean, int, boolean);
    static void atlasPut(int, int, int, int, byte[]);
    static boolean faceAdd(int, java.lang.String, int);
    static boolean faceAddBytes(int, byte[], int);
    static void faceClear(int);
    static void faceSetFallback(int, int);
    static void faceSetFeatures(int, int, java.lang.String);
    static void faceSetLigatures(int, boolean);
    static boolean flush(boolean);
    static double fontCapHeight(double, int, int);
    static void fontMetrics(double, int, int, double[]);
    static void fontMetricsBase(double, int, int, double[]);
    static void glyph(int, double[]);
    static int glyphInkBBox(java.lang.String, double, int, int, double[]);
    static int glyphInkBBoxDetached(java.lang.String, double, int, int, double[], int);
    static boolean glyphPicture(int, byte[]);
    static void glyphPut(int, int, int);
    static void refBegin(double, double, double, int);
    static boolean refEnd(java.lang.String);
    static boolean refFrame(java.lang.String);
    static void refText(java.lang.String, double, int, int, double, double, int, double[]);
    static void setScale(float);
    static int shape(java.lang.String, double, int, int, double[]);
    static int shapeDetached(java.lang.String, double, int, int, double[], int);
    static int textKey(java.lang.String, double, int, int);
}
-keep class dev.invar.MBView {
    static int glSyncJob(long, int);
}
-keep class dev.invar.Marks {
    static byte[] png(int);
    static int start(byte[], java.lang.String);
    static int state(int);
}
-keep class dev.invar.Mic {
    static boolean start(int, int);
    static void stop();
}
-keep class dev.invar.Native {
    static void tell(int, int, int);
}
-keep class dev.invar.NativeViews {
    static void browserPrewarm(java.lang.String, boolean);
    static void close(int);
    static void control(int, int, double);
    static void dropPartition(java.lang.String);
    static int info(int, double[]);
    static void lost();
    static dev.invar.CameraLuma$Frame luma(int);
    static int open(int, java.lang.String);
    static void place(int, float, float, float, float, float, float, float, float, float, float, float, float, boolean);
    static void readAnswer(int, int, byte[], double, boolean);
    static int readNext(int, double[]);
    static boolean save(java.lang.String, byte[]);
    static byte[] siteBody(int, int);
    static void siteChunk(int, int, byte[]);
    static void siteEnd(int, int, java.lang.String);
    static void siteHead(int, int, int, java.lang.String);
    static void siteLoad(int, java.lang.String);
    static void siteName(java.lang.String);
    static java.lang.String siteNext(int);
    static java.lang.String siteState(int);
    static byte[] still(int);
    static void tell(int, int, java.lang.String);
    static java.lang.String text(int, int);
}
-keep class dev.invar.Natives {
    static int call(java.lang.String, java.lang.String);
    static void end(int);
    static java.lang.String result(int);
    static int state(int);
}
-keep class dev.invar.Notices {
    static void cancel(java.lang.String);
    static void show(java.lang.String, java.lang.String, java.lang.String, java.lang.String, java.lang.String, boolean);
    static int state(int);
    static java.lang.String text(int);
}
-keep class dev.invar.Passkeys {
    static int able();
    static void end(int);
    static int get(java.lang.String);
    static java.lang.String out(int);
}
-keep class dev.invar.Pdfs {
    static void close(int);
    static int open(byte[]);
    static void pageLoad(int, int, int, int);
    static void pageSize(int, int, double[]);
    static int pages(int);
}
-keep class dev.invar.Picks {
    static byte[] bytes(int, int);
    static int count(int);
    static void end(int);
    static java.lang.String info(int, int);
    static java.lang.String name(int, int);
    static int photo(java.lang.String);
    static byte[] read(int, long, long);
    static void release(int);
    static int start(int);
    static int state(int);
}
-keep class dev.invar.Shares {
    static boolean share(java.lang.String, java.lang.String, java.lang.String, byte[]);
    static boolean shareAppend(int, byte[]);
    static int shareBegin(java.lang.String, java.lang.String);
    static void shareEnd(int);
    static boolean shareFinish(int);
    static byte[] sharedFile(int);
    static java.lang.String sharedIn();
}
-keep class dev.invar.StreamLayer {
    static boolean here();
    static boolean hevcHere();
    static void pointer(int, byte[], float, float, float, float);
    static void pointerAt(int, double, double, boolean);
}
-keep class dev.invar.Streams {
    static void audio(int, byte[]);
    static void close(int);
    static void codec(int, java.lang.String, byte[]);
    static void direct(int, long, boolean, double, byte[]);
    static void frame(int, byte[], boolean, double);
    static void h264(int, byte[], int, int);
    static boolean h264Here();
    static void hevc(int, byte[], int, int);
    static void jpeg(int, byte[], double);
    static void lost();
    static java.lang.String next(int);
    static int open();
    static void show(int, double);
}
-keep class dev.invar.Tilt {
    static boolean start(int);
    static void stop();
}
-keep class dev.invar.Updates {
    static void apply(java.lang.String);
    static void fetch(java.lang.String, java.lang.String, double, java.lang.String, boolean, java.lang.String);
    static void installPackage(java.lang.String, byte[]);
    static boolean installPackageAppend(int, byte[]);
    static int installPackageBegin(java.lang.String);
    static void installPackageEnd(int);
    static void installPackageFinish(int);
    static java.lang.String state();
    static int versionCode();
}
-keep class dev.invar.WebAuth {
    static boolean open(java.lang.String, long);
    static java.lang.String scheme();
    static java.lang.String takePending();
}
