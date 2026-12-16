package dev.invar;

import android.app.Activity;
import android.app.job.JobScheduler;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

/**
 * Updates' entry points as MainActivity and the core reach them:
 * - mode "least": neither permission declared; verifies warmUp + fetch(now=false) waits with zero pending jobs.
 * - mode "declared": both permissions declared; verifies warmUp alone (network-independent).
 */
public class UpdatesE2E extends Activity {
    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        String runId = getIntent().getStringExtra("run_id");
        if (runId == null || runId.isEmpty()) runId = "default";
        String mode = getIntent().getStringExtra("mode");
        if (mode == null || mode.isEmpty()) mode = "least";
        final String tag = "run=" + runId;
        final boolean isLeast = "least".equals(mode);

        Handler h = new Handler(Looper.getMainLooper());
        Log.i("E2E", tag + " mode=" + mode + " warmUp");
        Updates.warmUp(this);
        if (!isLeast) {
            h.postDelayed(() -> {
                Log.i("E2E", tag + " state " + Updates.state());
                Log.i("E2E", tag + " done");
            }, 1500);
            return;
        }
        h.postDelayed(() -> {
            Log.i("E2E", tag + " fetch (not now)");
            Updates.fetch("https://192.0.2.1/x.apk", "00", 10, "x.apk", false, "");
            h.postDelayed(() -> {
                JobScheduler js = getSystemService(JobScheduler.class);
                int jobs = js != null ? js.getAllPendingJobs().size() : -1;
                Log.i("E2E", tag + " jobs=" + jobs);
                Log.i("E2E", tag + " state " + Updates.state());
                Log.i("E2E", tag + " done");
            }, 1500);
        }, 1500);
    }
}
