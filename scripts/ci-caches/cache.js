// The actions/cache the job has already downloaded, run in a process of its own that can be cut off.
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

// The runner downloads a job's actions to <work>/_actions/<owner>/<repo>/<ref> before its first step.
// `part`: "restore-only" or "save-only".
exports.script = (part) => {
  const root = path.resolve(process.env.RUNNER_TEMP, "..", "_actions", "actions", "cache");
  const refs = fs.existsSync(root) ? fs.readdirSync(root) : [];
  return refs.map((ref) => path.join(root, ref, "dist", part, "index.js")).find((p) => fs.existsSync(p));
};

// Runs `script` with `inputs` as its inputs (the caller's own left out) and `env` over the environment, until
// `deadline` at most. Gives whether it was cut off, and its exit code. Each line it says is said after `[id] `, so that
// a ::warning:: of its own is only text; what it hides and its debug lines (the signed addresses of its caches among
// them) go to the runner as they are, which hides the one and leaves out the others.
exports.run = (id, script, inputs, env, cwd, deadline) => {
  const own = Object.fromEntries(Object.entries(process.env).filter(([name]) => !name.startsWith("INPUT_")));
  const given = Object.fromEntries(Object.entries(inputs).map(([name, value]) => [`INPUT_${name.toUpperCase()}`, value]));
  return new Promise((resolve) => {
    // (its own process group: the tar and zstd it starts end with it)
    const child = spawn(process.execPath, [script], { env: { ...own, ...env, ...given }, cwd, detached: true, stdio: ["ignore", "pipe", "pipe"] });
    let late = false;
    const timer = setTimeout(() => {
      late = true;
      try {
        if (child.pid > 1) process.kill(-child.pid, "SIGKILL");
      } catch {} // (it has just ended)
    }, Math.max(0, deadline - Date.now()));
    for (const stream of [child.stdout, child.stderr]) {
      require("node:readline").createInterface({ input: stream }).on("line", (line) => console.log(/^::(add-mask|debug)::/.test(line) ? line : `[${id}] ${line}`));
    }
    child.on("error", (error) => console.log(`[${id}] ${error.message}`));
    child.on("close", (code) => {
      clearTimeout(timer);
      resolve({ late, code });
    });
  });
};
