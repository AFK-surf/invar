package dev.invar;

import android.app.PendingIntent;
import android.app.job.JobInfo;
import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.app.job.JobService;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.Set;

/**
 * The app keeping itself current (@hostapi.update_fetch, update_apply): a newer
 * build the core found (`app.update`) downloaded by itself into the app's files (`fetch`), picking up where a cut
 * connection left off (the bytes so far kept in `<name>.part`, the rest asked for as a range, a few times over with a
 * growing pause while each try gets further), checked against its sha256 and kept: ready. On a metered network it waits
 * for one that is not (a job), unless the person asked for it. A build ready is put in place while the person is away
 * from the app: once it has been out of sight for AWAY_MS (a job; not while a sign-in waits in the browser), handed to
 * the system's installer, which installs it over this one without asking (UPDATE_PACKAGES_WITHOUT_USER_ACTION), so
 * the app opened next is the newer build. Asked to put it in place now (`apply`), it is at once: the app ends (no app
 * may open itself again from behind), and the newer build says so in a notification that opens it. Installing apps
 * needs the person's leave (安装未知应用): asked now without it, the system's page for it opens and, once given, the
 * build goes in; found missing while away, the app is told (phase allow) and the build waits. How it goes the app
 * reads (`state`, on the app's thread: the phase, how far, what went wrong, the build), told each time it changes
 * (`changed`). What it asked for and the build ready are kept in the app's files: a job of a later run takes them up.
 *
 * Where the core names a delta from this build (`delta`, scripts/delta.ts's format), it is tried first, on the same
 * worker and network rule: downloaded the same resumable way (`<name>.delta.part`, how far against its own size),
 * checked, made into the package against the installed APK (Delta.apply) and checked against the package's own sha256;
 * then on as if the package had been downloaded. Anything wrong with it is logged and the whole package downloaded as
 * before: the person never sees a delta fail. It is kept with what was asked for, so a later run takes the same way.
 */
final class Updates {
    static final int INSTALL_CONFIRM_REQUEST = 0x4000;
    private static final InstallConfirmGate CONFIRM = new InstallConfirmGate();
    /** How long the app is out of sight before a build ready is put in place. */
    static final long AWAY_MS = 10 * 60_000L;
    static final int FETCH_JOB = 7201, AWAY_JOB = 7202;
    /**
     * How it goes (idle | waiting (for a network that is not metered) | downloading | retrying | ready | allow |
     * installing | failed) and the self-update work, on the serial worker invar-update-io: all self-update entry points
     * read and change only what is in memory (UpdatesQueue), never a file or the system's services. (Chat-attachment
     * installs via {@link #installPackage} are separate user-initiated calls.)
     */
    static final UpdatesQueue Q = new UpdatesQueue(new AndroidOps(), true);
    /** The application's context, from MainActivity.onCreate (warmUp). */
    private static volatile Context appCtx;

    /**
     * How it goes changed (Native.OUTSIDE_UPDATE): `state` 0 while the host works at it, 1 once it does no more (ready,
     * waiting, the person's leave wanted), -1 failed.
     */
    static void changed(int state) {
        Native.tell(Native.OUTSIDE_UPDATE, 1, state);
    }

    /**
     * The app made (MainActivity.onCreate, long before the core's `app.update`): this build's version code, whether
     * it may install apps, whether the network is metered and what an earlier run left read ahead on the worker.
     */
    static void warmUp(Context c) {
        if (c == null) return;
        Context app = c.getApplicationContext();
        appCtx = app;
        Q.warmUp(app);
    }

    /** Whether the default network is metered, pushed by NetworkWatch as it changes. */
    static void onMeteredChanged(boolean metered) {
        Q.onMeteredChanged(metered);
    }

    /** Pre-populated from MainActivity.onCreate's PackageInfo before MBView starts. */
    static void cacheVersionCode(int v) {
        Q.cacheVersionCode(v);
    }

    /** This build's version code (@hostapi.app_version, on the app's thread): strictly from memory, never Binder. */
    static int versionCode() {
        return Q.cachedVersionCode();
    }

    /** This build's version code, read once on a worker or background job/broadcast thread without an activity. */
    static int versionCode(Context c) {
        int v = Q.cachedVersionCode();
        if (v > 0 || c == null) return v;
        try {
            v = (int) c.getPackageManager().getPackageInfo(c.getPackageName(), 0).getLongVersionCode();
        } catch (PackageManager.NameNotFoundException e) {
            return 0;
        }
        Q.cacheVersionCode(v);
        return v;
    }

    static String state() {
        UpdatesQueue.Snapshot s = Q.state(app());
        try {
            // (`away`: a build ready is put in place by itself while the app is out of sight)
            return new org.json.JSONObject().put("phase", s.phase).put("percent", s.percent).put("error", s.error).put("file", s.file)
                    .put("away", true).toString();
        } catch (org.json.JSONException e) {
            return "";
        }
    }

    private static Context app() {
        Context c = appCtx;
        if (c != null) return c;
        Context a = Host.activity;
        return a == null ? null : a.getApplicationContext();
    }

    /** Where the builds are kept: the app's files' updates/ (what is asked for in `asked`, a build whole once ready). */
    static File dir(Context c) {
        File d = new File(c.getFilesDir(), "updates");
        d.mkdirs();
        return d;
    }

    /** The build whole and checked in `dir` (its name, the newest), newer than this one; null none. */
    private static File readyIn(Context c) {
        File[] all = dir(c).listFiles();
        if (all == null) return null;
        long mine = versionCode(c);
        if (mine <= 0) return null;
        String installing = Q.installingFile();
        File best = null;
        long bestCode = mine;
        for (File f : all) {
            if (!f.getName().endsWith(".apk")) continue;
            PackageInfo p = c.getPackageManager().getPackageArchiveInfo(f.getPath(), 0);
            long code = p == null ? 0 : p.getLongVersionCode();
            if (code > bestCode) {
                if (best != null && !best.getName().equals(installing)) best.delete();
                best = f;
                bestCode = code;
            } else if (!f.getName().equals(installing)) {
                // this build's, or older: put in place already, or never to be
                f.delete();
            }
        }
        return best;
    }

    /**
     * What an earlier run left (on the worker, once): a build ready, what it had asked for and how far its part got;
     * the cache's updates/ of builds before these were kept in the app's files, let go.
     */
    private static UpdatesQueue.Restored restore(Context c) {
        deleteAll(new File(c.getCacheDir(), "updates"));
        File ready = readyIn(c);
        UpdatesQueue.Fetch asked = asked(c);
        long part = asked == null ? 0 : partBytes(c, asked.name, asked.deltaSize > 0);
        return new UpdatesQueue.Restored(ready == null ? null : ready.getName(), asked, part);
    }

    private static long partBytes(Context c, String name, boolean delta) {
        return new File(dir(c), name + (delta ? ".delta.part" : ".part")).length();
    }

    private static void deleteAll(File d) {
        File[] all = d.listFiles();
        if (all != null) for (File f : all) f.delete();
        d.delete();
    }

    /**
     * What was asked for last: url, sha256, size, name, delta ("" none: as an earlier build, which kept four lines,
     * left it); null none (or the build it names put in place since).
     */
    private static UpdatesQueue.Fetch asked(Context c) {
        try {
            String[] a = new String(Files.readAllBytes(new File(dir(c), "asked").toPath()), StandardCharsets.UTF_8).split("\n", -1);
            if (a.length != 4 && a.length != 5) return null;
            String d = a.length == 5 ? a[4] : "";
            return new UpdatesQueue.Fetch(a[0], a[1], Long.parseLong(a[2]), a[3], d, deltaSize(d), false);
        } catch (IOException | NumberFormatException e) {
            return null;
        }
    }

    private static void keepAsked(Context c, UpdatesQueue.Fetch f) {
        try {
            Files.write(new File(dir(c), "asked").toPath(),
                    (f.url + "\n" + f.sha256 + "\n" + f.size + "\n" + f.name + "\n" + f.delta).getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Host.log("update: what is asked for not kept: " + e);
        }
    }

    /**
     * Whether the network is metered: taken as metered where it cannot be told (no ConnectivityManager, or no
     * ACCESS_NETWORK_STATE in the app's manifest, where the system's answer is a SecurityException), so nothing is
     * downloaded on it unless the person asked.
     */
    private static boolean metered(Context c) {
        if (!mayReadNetwork(c)) return true;
        ConnectivityManager cm = c.getSystemService(ConnectivityManager.class);
        return cm == null || cm.isActiveNetworkMetered();
    }

    /** Whether the app may ask the system about its network (ACCESS_NETWORK_STATE in its manifest). */
    private static boolean mayReadNetwork(Context c) {
        return c.checkSelfPermission(android.Manifest.permission.ACCESS_NETWORK_STATE) == PackageManager.PERMISSION_GRANTED;
    }

    /** Whether its manifest asks for the leave to install apps (REQUEST_INSTALL_PACKAGES), read once. */
    private static volatile Boolean asksToInstall;

    private static boolean asksToInstall(Context c) {
        Boolean asks = asksToInstall;
        if (asks != null) return asks;
        asks = false;
        try {
            String[] wanted = c.getPackageManager().getPackageInfo(c.getPackageName(), PackageManager.GET_PERMISSIONS)
                    .requestedPermissions;
            if (wanted != null) {
                for (String w : wanted) {
                    if (android.Manifest.permission.REQUEST_INSTALL_PACKAGES.equals(w)) {
                        asks = true;
                        break;
                    }
                }
            }
        } catch (PackageManager.NameNotFoundException e) {
            // (its own package: never)
        }
        asksToInstall = asks;
        return asks;
    }

    /**
     * Whether the app may install apps: the person's leave (unknown app sources), never where its manifest does not
     * ask for it (the system's own check is a SecurityException then, and its page for the leave has nothing to give).
     */
    private static boolean mayInstall(Context c) {
        return asksToInstall(c) && c.getPackageManager().canRequestPackageInstalls();
    }

    /**
     * The build at `url` made ready (@hostapi.update_fetch, on the app's thread): downloaded now where the network is
     * not metered or the person asked (`now`), else once one that is not comes (a job). One ready, or coming, of that
     * name: nothing more; another asked for while one comes, taken up as it ends.
     */
    static void fetch(String url, String sha256, double size, String name, boolean now, String delta) {
        Context c = app();
        if (c == null) return;
        // (JSON on a line of its own: the core's has no line breaks, and one that had would only be a delta not used)
        String d = delta == null ? "" : delta.replace('\n', ' ');
        Q.fetch(c, new UpdatesQueue.Fetch(url, sha256, (long) size, new File(name).getName(), d, deltaSize(d), now));
    }

    /** What was asked for downloaded (FETCH_JOB, on a network that is not metered), waiting till it is whole. */
    static void fetchAsked(Context c) throws InterruptedException {
        Q.fetchAsked(c);
    }

    /** The app's window on the screen (MainActivity.onStart): a build ready stays out while it is. */
    static void started() {
        Q.started(app());
    }

    /** The app's window off the screen (MainActivity.onStop): a build ready put in place once it stays so a while. */
    static void stopped() {
        Q.stopped(app());
    }

    private static void away(Context c) {
        JobScheduler js = c.getSystemService(JobScheduler.class);
        if (js != null) js.schedule(new JobInfo.Builder(AWAY_JOB, new ComponentName(c, Job.class))
                .setMinimumLatency(AWAY_MS).setPersisted(false).build());
    }

    /**
     * Out of sight a while (AWAY_JOB): the build ready put in place, unless the app came back meanwhile or a sign-in
     * waits in the browser (then a while later again); without the leave to install apps, the app is told (allow).
     */
    static void awayLong(Context c) throws InterruptedException {
        Q.awayLong(c);
    }

    /**
     * The build ready put in place now (@hostapi.update_apply): the app ends; the newer build says `said` in a
     * notification. Without the leave to install apps, the system's page for it opens first (resumed takes it up).
     */
    static void apply(String said) {
        Q.apply(app(), said);
    }

    /**
     * The app back in front (MainActivity.onResume) with the leave to install apps given: the build ready again, put
     * in place now where the person had asked for it now; not given, it waits (the system's page not opened again).
     */
    static void resumed() {
        Q.resumed(app());
        Host.main.post(Updates::flushPendingConfirmOnUi);
    }

    private static MainActivity foregroundActivity() {
        MainActivity a = Host.activity;
        return a != null && Host.resumed && !a.isFinishing() && !a.isDestroyed() ? a : null;
    }

    static boolean installConfirmAnswered(int request) {
        // The installer's broadcast carries the outcome.
        return request == INSTALL_CONFIRM_REQUEST;
    }

    private static void offerConfirmOnUi(int sessionId, boolean self, String name, Intent confirm) {
        MainActivity a = foregroundActivity();
        InstallConfirmGate.Offer res = CONFIRM.offer(sessionId, self, name, confirm, a != null);
        if (res.superseded != null && res.superseded.self) {
            Q.installStatus(res.superseded.sessionId, UpdatesQueue.INSTALL_ABORTED, "superseded");
        }
        if (res.launch != null) launchConfirmNow(res.launch, a);
    }

    private static void flushPendingConfirmOnUi() {
        MainActivity a = foregroundActivity();
        if (a == null) return;
        InstallConfirmGate.Pending p = CONFIRM.takePending(true);
        if (p != null) launchConfirmNow(p, a);
    }

    @SuppressWarnings("deprecation")
    private static void launchConfirmNow(InstallConfirmGate.Pending p, MainActivity a) {
        try {
            Intent launch = new Intent((Intent) p.confirmIntent);
            launch.setFlags(InstallConfirmGate.stripNewTaskFlag(launch.getFlags(), Intent.FLAG_ACTIVITY_NEW_TASK));
            a.startActivityForResult(launch, INSTALL_CONFIRM_REQUEST);
        } catch (RuntimeException e) {
            String err = e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
            if (p.self) {
                Host.log("update: cannot open install confirmation: " + err);
                Q.installStatus(p.sessionId, UpdatesQueue.INSTALL_FAILURE, err);
            } else {
                installFailed(p.name, err);
            }
        }
    }

    private static void openUnknownSourcesPage(Context fallback) {
        if (fallback == null) return;
        Context appCtx = fallback.getApplicationContext();
        Context startCtx = appCtx != null ? appCtx : fallback;
        Host.main.post(() -> {
            Intent intent = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                    Uri.parse("package:" + startCtx.getPackageName()));
            MainActivity a = foregroundActivity();
            try {
                if (a != null) a.startActivity(intent);
                else startCtx.startActivity(new Intent(intent).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            } catch (RuntimeException e) {
                Host.log("install: cannot open unknown sources settings: " + e);
            }
        });
    }

    /** The build ready handed to the installer's session `id` (made by `session`), as this app's own newer one. */
    private static int session(Context c, String name) throws IOException {
        return createSession(c, new File(dir(c), name), true);
    }

    /** What the worker and the downloads do: every file, network and system call of the updates, never on the app's threads. */
    private static final class AndroidOps implements UpdatesQueue.Ops {
        @Override
        public int versionCode(Object ctx) {
            return Updates.versionCode((Context) ctx);
        }

        @Override
        public boolean asksToInstall(Object ctx) {
            return Updates.asksToInstall((Context) ctx);
        }

        @Override
        public boolean canInstall(Object ctx) {
            return mayInstall((Context) ctx);
        }

        @Override
        public boolean metered(Object ctx) {
            return Updates.metered((Context) ctx);
        }

        @Override
        public UpdatesQueue.Restored restore(Object ctx) {
            return Updates.restore((Context) ctx);
        }

        @Override
        public long partBytes(Object ctx, String name, boolean delta) {
            return Updates.partBytes((Context) ctx, name, delta);
        }

        @Override
        public void keepAsked(Object ctx, UpdatesQueue.Fetch f) {
            Updates.keepAsked((Context) ctx, f);
        }

        @Override
        public UpdatesQueue.Fetch readAsked(Object ctx) {
            return asked((Context) ctx);
        }

        @Override
        public void download(Object ctx, UpdatesQueue.Fetch f) throws Exception {
            Updates.download((Context) ctx, f.url, f.sha256, f.size, f.name, f.delta);
        }

        @Override
        public void scheduleFetchJob(Object ctx) {
            Context c = (Context) ctx;
            // (a network it cannot tell is not metered, ever: no job waits for one; what was asked for waits for the
            // person, or a later run's ask: JobScheduler refuses a network's rule to an app without ACCESS_NETWORK_STATE)
            if (!mayReadNetwork(c)) {
                log("update: no job waits for a network that is not metered: the app may not read its network");
                return;
            }
            JobScheduler js = c.getSystemService(JobScheduler.class);
            if (js != null) js.schedule(new JobInfo.Builder(FETCH_JOB, new ComponentName(c, Job.class))
                    .setRequiredNetworkType(JobInfo.NETWORK_TYPE_UNMETERED).setPersisted(false).build());
        }

        @Override
        public void scheduleAway(Object ctx) {
            away((Context) ctx);
        }

        @Override
        public void cancelAway(Object ctx) {
            JobScheduler js = ((Context) ctx).getSystemService(JobScheduler.class);
            if (js != null) js.cancel(AWAY_JOB);
        }

        @Override
        public void openUnknownSources(Object ctx) {
            Context c = (Context) ctx;
            if (!asksToInstall(c)) return;
            openUnknownSourcesPage(c);
        }

        @Override
        public String readyFile(Object ctx) {
            File f = readyIn((Context) ctx);
            return f == null ? null : f.getName();
        }

        @Override
        public void keepSaid(Object ctx, String said) {
            File note = new File(dir((Context) ctx), "said");
            if (said != null) {
                try {
                    Files.write(note.toPath(), said.getBytes(StandardCharsets.UTF_8));
                } catch (IOException ignored) {
                }
            } else {
                note.delete();
            }
        }

        @Override
        public int installCreate(Object ctx, String name) throws IOException {
            return session((Context) ctx, name);
        }

        @Override
        public void installCommit(Object ctx, int session, String name) throws IOException {
            Context c = (Context) ctx;
            commitSession(c, session, new File(dir(c), name), true, name);
        }

        @Override
        public boolean loginListening() {
            return LoginService.listening();
        }

        @Override
        public String replacedClean(Object ctx, Set<String> keep) {
            File d = dir((Context) ctx);
            String said = null;
            try {
                said = new String(Files.readAllBytes(new File(d, "said").toPath()), StandardCharsets.UTF_8);
            } catch (IOException ignored) {
            }
            File[] all = d.listFiles();
            if (all != null) for (File f : all) if (!kept(f.getName(), keep)) f.delete();
            return said;
        }

        /** Whether `file` is one of `keep`'s builds, or its part (and what is asked for, while any is kept). */
        private static boolean kept(String file, Set<String> keep) {
            if (keep.isEmpty()) return false;
            if (file.equals("asked")) return true;
            for (String k : keep) if (file.equals(k) || file.startsWith(k + ".")) return true;
            return false;
        }

        @Override
        public void replacedNotice(Object ctx, String said, Runnable onDone) {
            Context c = (Context) ctx;
            String label = c.getApplicationInfo().loadLabel(c.getPackageManager()).toString();
            Notices.showAsync(c, label, "update", said, "", "", onDone);
        }

        @Override
        public void changed(int state) {
            Updates.changed(state);
        }

        @Override
        public void spawn(Runnable r, String name) {
            new Thread(r, name).start();
        }

        @Override
        public void log(String s) {
            Host.log(s);
        }
    }

    /** The jobs: what is asked for downloaded on a network that is not metered; the build ready put in while away. */
    public static final class Job extends JobService {
        @Override
        public boolean onStartJob(JobParameters p) {
            Context c = getApplicationContext();
            new Thread(() -> {
                try {
                    if (p.getJobId() == FETCH_JOB) fetchAsked(c);
                    else awayLong(c);
                } catch (Exception e) {
                    Host.log("update job: " + e);
                }
                jobFinished(p, false);
            }, "invar-update-job").start();
            return true;
        }

        @Override
        public boolean onStopJob(JobParameters p) {
            return false;
        }
    }

    /**
     * The app put in place by the system (MY_PACKAGE_REPLACED, in the newer build): what was kept for it let go (on
     * the worker, never a build it downloads or installs meanwhile); put in place at the person's word, its
     * notification, which opens it. The broadcast is finished exactly once, as that is shown or nothing is to be.
     */
    public static final class Replaced extends BroadcastReceiver {
        @Override
        public void onReceive(Context c, Intent intent) {
            final PendingResult pending = goAsync();
            boolean handedOff = false;
            try {
                Q.replaced(c.getApplicationContext(), pending::finish);
                handedOff = true;
            } finally {
                if (!handedOff) pending.finish();
            }
        }
    }

    /** The build downloaded whole into `dir` (made from the delta where one is given and works) and checked against its sha256. */
    static File download(Context c, String url, String sha256, long size, String name, String delta) throws IOException, InterruptedException {
        File dir = dir(c);
        File apk = new File(dir, name);
        File part = new File(dir, name + ".part");
        File deltaPart = new File(dir, name + ".delta.part");
        File[] old = dir.listFiles();
        // (another build's, whole or in part, let go; what is asked for kept, this one's delta coming, and the build
        // the installer has meanwhile)
        String installing = Q.installingFile();
        if (old != null) for (File f : old) if (!f.equals(part) && !f.equals(apk) && !f.equals(deltaPart) && !f.getName().equals("asked")
                && !f.getName().equals(installing)) f.delete();
        if (apk.exists()) {
            if (sha256(apk).equalsIgnoreCase(sha256)) {
                deltaPart.delete();
                return apk;
            }
            apk.delete();
        }
        if (delta != null && !delta.isEmpty()) {
            try {
                return fromDelta(c, url, sha256, size, name, delta);
            } catch (InterruptedException e) {
                throw e;
            } catch (Exception e) {
                Host.log("update: the delta for " + name + " not used, the whole package instead: "
                        + (e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage()));
                deltaPart.delete();
                new File(dir, name + ".made").delete();
                Q.progress(UpdatesQueue.DOWNLOADING, size > 0 ? (int) (Math.min(part.length(), size) * 100 / size) : -1);
            }
        }
        String got = UpdateFetch.verified(Q, Host::log, url, part, size, sha256);
        if (!part.renameTo(apk)) throw new IOException("incomplete");
        Host.log("update: " + name + " downloaded (" + apk.length() + " bytes), sha256 " + got + " as the feed says");
        return apk;
    }

    /** The delta's size from its JSON; 0 none (or not readable: the whole package's way). */
    private static long deltaSize(String delta) {
        if (delta == null || delta.isEmpty()) return 0;
        try {
            return new org.json.JSONObject(delta).optLong("size", 0);
        } catch (org.json.JSONException e) {
            return 0;
        }
    }

    /**
     * The build made from the delta (`delta`: {url, sha256, size, makes_sha256, makes_size}) against the installed APK:
     * downloaded into `<name>.delta.part`, checked, applied into `<name>.made`, that checked against the package's
     * sha256 and put in its place. Throws for anything wrong; the caller lets it go and downloads the package.
     */
    private static File fromDelta(Context c, String url, String sha256, long size, String name, String delta) throws Exception {
        org.json.JSONObject d = new org.json.JSONObject(delta);
        // (on Android the package the delta makes is the APK itself: the feed must say the same of both)
        if (!d.optString("makes_sha256").equalsIgnoreCase(sha256) || (size > 0 && d.optLong("makes_size", -1) != size)) {
            throw new IOException("it makes another package than the one asked for");
        }
        long dsize = d.getLong("size");
        String dsha = d.getString("sha256");
        if (dsize <= 0 || dsha.isEmpty()) throw new IOException("its size or sha256 is missing");
        // (where the feed names it beside the package, relative to it)
        String durl = new URL(new URL(url), d.getString("url")).toString();
        File dir = dir(c);
        File part = new File(dir, name + ".delta.part");
        File made = new File(dir, name + ".made");
        File apk = new File(dir, name);
        whole(durl, part, dsize);
        if (part.length() != dsize || !sha256(part).equalsIgnoreCase(dsha)) {
            part.delete();
            throw new IOException("the delta downloaded is not the one the feed says");
        }
        long t0 = System.currentTimeMillis();
        Delta.apply(new File(c.getApplicationInfo().sourceDir), part, made, dir);
        String got = sha256(made);
        if (!got.equalsIgnoreCase(sha256)) throw new IOException("the package it made is not the feed's (sha256 " + got + ")");
        if (!made.renameTo(apk)) throw new IOException("the package it made could not be kept");
        part.delete();
        Host.log("update: " + name + " made from a delta of " + dsize + " bytes (in " + (System.currentTimeMillis() - t0)
                + " ms), sha256 " + got + " as the feed says");
        return apk;
    }

    /** `url` downloaded into `part` till it is `size` bytes (UpdateFetch.whole). */
    private static void whole(String url, File part, long size) throws IOException, InterruptedException {
        UpdateFetch.whole(Q, url, part, size, false);
    }

    static String sha256(File f) throws IOException {
        return UpdateFetch.sha256(f);
    }

    /**
     * A package the app has (an APK of a chat: @hostapi.install_package) handed to the
     * system's installer, which asks the person to confirm, its bytes written and committed on a thread of their own.
     * When the app may not install apps yet, the system's page for that leave opens instead.
     * What comes of it, when it is not installed, comes to the app on its system channel ({"install": {"name", "allow"}}
     * or {"install": {"name", "error"}}: src/hostapi/system.mbt), so a run's tape has it.
     */
    static void installPackage(String name, byte[] bytes) {
        int id = installPackageBegin(name);
        if (id == 0) return;
        if (bytes == null || !installPackageAppend(id, bytes)) {
            installPackageEnd(id);
            installSaid(name, "error", "stage_failed");
            return;
        }
        installPackageFinish(id);
    }

    private static final class PendingInstall {
        final Context app;
        final String name;
        final File dir;
        final KeepStage stage;

        PendingInstall(Context app, String name, File dir) {
            this.app = app;
            this.name = name;
            this.dir = dir;
            String safe = new File(name.replace('\\', '/')).getName();
            if (safe.isEmpty() || safe.equals(".") || safe.equals("..")) safe = "package.apk";
            stage = new KeepStage(new File(dir, safe), file -> {
                pruneInstalls(dir.getParentFile());
                return new FileOutputStream(file);
            });
        }

        void discard() {
            try {
                ShareStore.deleteRecursively(dir);
            } finally {
                activeInstallDirs.remove(dir);
            }
        }

        void failed() {
            discard();
            installSaid(name, "error", "stage_failed");
        }

        void ready() {
            try {
                commit(app, stage.part, false, name);
                Host.log("install: " + name + " handed to the system's installer");
            } catch (Exception e) {
                installFailed(name, e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage());
            } finally {
                // commitSession copies all bytes and commits before it returns.
                discard();
            }
        }
    }

    private static final java.util.Map<Integer, PendingInstall> installs = new java.util.HashMap<>();
    // Keep directories reserved through commit and cancellation, even after handle removal.
    private static final java.util.Set<File> activeInstallDirs =
            java.util.Collections.synchronizedSet(new java.util.HashSet<>());

    // Called only by the staging worker. Reserve a stale path before deleting it so a new
    // handle cannot reuse that directory between the age check and removal.
    private static void pruneInstalls(File root) {
        File[] entries = root.listFiles();
        if (entries == null) return;
        long cutoff = System.currentTimeMillis() - 24L * 60 * 60 * 1000;
        for (File entry : entries) {
            if (entry.lastModified() >= cutoff || !activeInstallDirs.add(entry)) continue;
            try {
                ShareStore.deleteRecursively(entry);
            } finally {
                activeInstallDirs.remove(entry);
            }
        }
    }

    private static int nextInstall;

    static int installPackageBegin(String name) {
        File dir = null;
        try {
            MainActivity c = Host.activity;
            if (c == null) {
                installSaid(name, "error", "not_in_front");
                return 0;
            }
            if (c.keepCache == null) {
                installSaid(name, "error", "stage_failed");
                return 0;
            }
            // (an app that never asks for the leave cannot be given it: said so, no page opened for it)
            if (!asksToInstall(c)) {
                installSaid(name, "error", "not_declared");
                return 0;
            }
            if (!c.getPackageManager().canRequestPackageInstalls()) {
                openUnknownSourcesPage(c);
                installSaid(name, "allow", Boolean.TRUE);
                return 0;
            }
            Context app = c.getApplicationContext();
            synchronized (installs) {
                File root = new File(c.keepCache, "installs");
                int id;
                do {
                    id = ++nextInstall;
                    dir = new File(root, "s-" + id);
                } while (!activeInstallDirs.add(dir));
                installs.put(id, new PendingInstall(app, name, dir));
                return id;
            }
        } catch (RuntimeException e) {
            if (dir != null) activeInstallDirs.remove(dir);
            installSaid(name, "error", "stage_failed");
            return 0;
        }
    }

    static boolean installPackageAppend(int id, byte[] chunk) {
        synchronized (installs) {
            PendingInstall item = installs.get(id);
            return item != null && item.stage.append(chunk);
        }
    }

    static void installPackageFinish(int id) {
        PendingInstall item;
        synchronized (installs) { item = installs.remove(id); }
        if (item != null) item.stage.finish(item::ready, item::failed);
    }

    static void installPackageEnd(int id) {
        PendingInstall item;
        synchronized (installs) { item = installs.remove(id); }
        if (item == null) return;
        item.stage.cancel(item::discard);
    }

    /** A package's install failed: said to the app (src/hostapi/system.mbt `install`). */
    static void installFailed(String name, String error) {
        Host.log("install: " + name + " failed: " + error);
        installSaid(name, "error", error);
    }

    private static void installSaid(String name, String key, Object value) {
        try {
            Native.post("system", new org.json.JSONObject().put("install", new org.json.JSONObject().put("name", name).put(key, value)).toString());
        } catch (org.json.JSONException ignored) {
        }
    }

    /** `apk` committed to the installer; `self`: this app's own newer build. */
    static void commit(Context c, File apk, boolean self, String name) throws IOException {
        commitSession(c, createSession(c, apk, self), apk, self, name);
    }

    /** An installer session for `apk` (`self`: this app's own newer build, installed over it without asking where allowed). */
    static int createSession(Context c, File apk, boolean self) throws IOException {
        PackageInstaller installer = c.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        if (self) {
            params.setAppPackageName(c.getPackageName());
            if (Build.VERSION.SDK_INT >= 31) params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED);
        } else {
            try {
                @SuppressWarnings("deprecation")
                PackageInfo archive = c.getPackageManager().getPackageArchiveInfo(apk.getAbsolutePath(), 0);
                if (archive != null && archive.packageName != null && !archive.packageName.isEmpty()) {
                    params.setAppPackageName(archive.packageName);
                }
            } catch (RuntimeException ignored) {
                // The installer can still read the package name from the APK.
            }
        }
        long size = apk.length();
        if (Build.VERSION.SDK_INT >= 31) {
            byte[] dm = DexMetadata.buildFromApk(apk);
            if (dm != null) size += dm.length;
        }
        params.setSize(size);
        return installer.createSession(params);
    }

    /** `apk` written into the installer's session `id` and committed; what the installer says comes to InstallResult. */
    static void commitSession(Context c, int id, File apk, boolean self, String name) throws IOException {
        PackageInstaller installer = c.getPackageManager().getPackageInstaller();
        try (PackageInstaller.Session session = installer.openSession(id)) {
            try (OutputStream out = session.openWrite("update.apk", 0, apk.length()); InputStream in = new FileInputStream(apk)) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) >= 0) out.write(buf, 0, n);
                session.fsync(out);
            }
            if (Build.VERSION.SDK_INT >= 31) {
                byte[] dm = DexMetadata.buildFromApk(apk);
                if (dm != null) {
                    try (OutputStream dmOut = session.openWrite("update.dm", 0, dm.length)) {
                        dmOut.write(dm);
                        session.fsync(dmOut);
                    } catch (Throwable t) {
                        Host.log("update: skipping update.dm: " + t.getMessage());
                    }
                }
            }
            Intent intent = new Intent(c, InstallResult.class).putExtra(InstallResult.SELF, self).putExtra(InstallResult.NAME, name)
                    .putExtra(InstallResult.SESSION, id);
            // the installer puts its status in the intent: it has to be mutable
            int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
            session.commit(PendingIntent.getBroadcast(c, id, intent, flags).getIntentSender());
        } catch (IOException | RuntimeException e) {
            try { installer.abandonSession(id); } catch (Exception ignored) {}
            throw e;
        }
    }

    /**
     * What the installer says of a commit: it wants the person to confirm (its page is opened), or it failed. Of the
     * app's own build, only what is said of the session it has (UpdatesQueue.installStatus): the build stays the
     * installer's while the page asking the person shows, let go once it is in, refused or failed.
     */
    public static final class InstallResult extends BroadcastReceiver {
        static final String SELF = "self", NAME = "name", SESSION = "session";

        @Override
        public void onReceive(Context context, Intent intent) {
            int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
            boolean self = intent.getBooleanExtra(SELF, true);
            String m = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                @SuppressWarnings("deprecation")
                Intent confirm = Build.VERSION.SDK_INT >= 33 ? intent.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class)
                        : intent.getParcelableExtra(Intent.EXTRA_INTENT);
                if (confirm == null) return;
                if (self && !Q.installStatus(session(intent), UpdatesQueue.INSTALL_PENDING_USER, m)) {
                    Host.log("update: the installer asks the person to confirm, away (or another session's): ready again");
                    return;
                }
                Host.log("update: the installer asks the person to confirm");
                int sid = session(intent);
                String pkgName = intent.getStringExtra(NAME);
                // Record it before a later terminal broadcast can clear it on the main thread.
                if (Host.main.getLooper().isCurrentThread()) offerConfirmOnUi(sid, self, pkgName, confirm);
                else Host.main.post(() -> offerConfirmOnUi(sid, self, pkgName, confirm));
                return;
            }
            int sid = session(intent);
            if (Host.main.getLooper().isCurrentThread()) CONFIRM.onSessionFinished(sid);
            else Host.main.post(() -> CONFIRM.onSessionFinished(sid));
            if (!self) {
                if (status != PackageInstaller.STATUS_SUCCESS && status != PackageInstaller.STATUS_FAILURE_ABORTED) {
                    installFailed(intent.getStringExtra(NAME), m == null ? "install failed" : m);
                }
            } else if (status == PackageInstaller.STATUS_SUCCESS) {
                Q.installStatus(session(intent), UpdatesQueue.INSTALL_SUCCESS, m);
            } else if (status == PackageInstaller.STATUS_FAILURE_ABORTED) {
                // the person said no to the system's page: ready again
                Q.installStatus(session(intent), UpdatesQueue.INSTALL_ABORTED, m);
            } else {
                Host.log("update: the installer failed: " + (m == null ? "install failed" : m));
                Q.installStatus(session(intent), UpdatesQueue.INSTALL_FAILURE, m);
            }
        }

        private static int session(Intent intent) {
            return intent.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, intent.getIntExtra(SESSION, UpdatesQueue.NO_SESSION));
        }
    }
}
