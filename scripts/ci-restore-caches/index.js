// Restores several caches at once with the actions/cache/restore the job has already downloaded, one process each.
//
// One after another, each with its own retries, three caches took 174 s of a 180 s job when the cache service answered
// slowly (job 159527587111). A step's `timeout-minutes` is a whole minute at least and leaves half-unpacked files.
// Here each cache is unpacked beside its place and moved there only when complete, so one cut off leaves nothing.
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

const { GITHUB_OUTPUT, GITHUB_WORKSPACE, RUNNER_TEMP } = process.env;

// The runner downloads a job's actions to <work>/_actions/<owner>/<repo>/<ref> before its first step.
function restoreScript() {
  const root = path.resolve(RUNNER_TEMP, "..", "_actions", "actions", "cache");
  const refs = fs.existsSync(root) ? fs.readdirSync(root) : [];
  return refs.map((ref) => path.join(root, ref, "dist", "restore-only", "index.js")).find((p) => fs.existsSync(p));
}

// GITHUB_OUTPUT as actions/core writes it: name<<delimiter, the value, delimiter.
function outputs(file) {
  const found = {};
  for (const m of fs.readFileSync(file, "utf8").matchAll(/^(.+?)<<(.+)\r?\n([\s\S]*?)\r?\n\2$/gm)) found[m[1]] = m[3];
  return found;
}

// Moves what is in `from` into `to`; a file already there stays.
function merge(from, to) {
  if (!fs.existsSync(to)) {
    fs.mkdirSync(path.dirname(to), { recursive: true });
    fs.renameSync(from, to);
  } else if (fs.statSync(from).isDirectory()) {
    for (const name of fs.readdirSync(from)) merge(path.join(from, name), path.join(to, name));
  }
}

function warn(id, why) {
  console.log(`::warning title=Cache ${id} not restored::${why}; building without it`);
}

function restore(script, cache, stage, deadline) {
  const started = Date.now();
  // An archive names its files relative to the workspace (../../_temp/...), so a workspace of the same shape in
  // `stage` unpacks them there. The paths asked for stay the real ones: they are part of the cache's identity.
  const temp = path.relative(GITHUB_WORKSPACE, RUNNER_TEMP);
  const up = temp.split(path.sep).filter((part) => part === "..").length;
  const workspace = path.join(stage, ...Array(up).fill("w"));
  const output = path.join(stage, "output");
  fs.mkdirSync(workspace, { recursive: true });
  fs.writeFileSync(output, "");
  const env = Object.fromEntries(Object.entries(process.env).filter(([name]) => !name.startsWith("INPUT_")));
  Object.assign(env, {
    GITHUB_OUTPUT: output,
    GITHUB_WORKSPACE: workspace,
    INPUT_KEY: cache.key,
    INPUT_PATH: cache.path.join("\n"),
    "INPUT_RESTORE-KEYS": (cache["restore-keys"] ?? []).join("\n"),
  });
  return new Promise((resolve) => {
    // (its own process group: the tar and zstd it starts end with it)
    const child = spawn(process.execPath, [script], { env, cwd: workspace, detached: true, stdio: ["ignore", "pipe", "pipe"] });
    let late = false;
    const timer = setTimeout(() => {
      late = true;
      try {
        if (child.pid > 1) process.kill(-child.pid, "SIGKILL");
      } catch {} // (it has just ended)
    }, Math.max(0, deadline - Date.now()));
    // (Each line is prefixed, so that a restore's own ::warning:: is only text here. What it hides and its debug lines,
    // the signed address of its cache among them, go to the runner as they are: it hides the one, leaves out the others.)
    for (const stream of [child.stdout, child.stderr]) {
      require("node:readline").createInterface({ input: stream }).on("line", (line) => console.log(/^::(add-mask|debug)::/.test(line) ? line : `[${cache.id}] ${line}`));
    }
    child.on("error", (error) => console.log(`[${cache.id}] ${error.message}`));
    child.on("close", (code) => {
      clearTimeout(timer);
      const got = !late && code === 0 ? outputs(output) : {};
      const matched = got["cache-matched-key"] ?? "";
      const unpacked = path.resolve(workspace, temp);
      // (the key looked for is said on every run: without it the outputs are not those read here)
      const wrong = late
        ? "cut off at the deadline"
        : code !== 0
          ? `failed (${code})`
          : !("cache-primary-key" in got)
            ? "ended without the outputs expected"
            : matched && !fs.existsSync(unpacked)
              ? `restored from ${matched}, but not where expected`
              : "";
      const how = wrong || (matched ? `restored from ${matched}` : "no such cache");
      console.log(`${cache.id}: ${how}, ${((Date.now() - started) / 1000).toFixed(1)} s`);
      if (wrong) warn(cache.id, how);
      resolve({ matched: wrong ? "" : matched, exact: got["cache-hit"] === "true", unpacked });
    });
  });
}

async function main() {
  const caches = JSON.parse(process.env.INPUT_CACHES);
  const deadline = Date.now() + Number(process.env.INPUT_SECONDS) * 1000;
  const matched = Object.fromEntries(caches.map(({ id }) => [id, ""]));
  const exact = Object.fromEntries(caches.map(({ id }) => [id, false]));
  const script = restoreScript();
  if (script) {
    const stages = fs.mkdtempSync(path.join(RUNNER_TEMP, "restore-caches-"));
    const results = await Promise.all(caches.map((cache) => restore(script, cache, path.join(stages, cache.id), deadline)));
    caches.forEach(({ id }, i) => {
      if (!results[i].matched) return;
      try {
        merge(results[i].unpacked, RUNNER_TEMP);
      } catch (error) {
        warn(id, error.message);
        return;
      }
      matched[id] = results[i].matched;
      exact[id] = results[i].exact;
    });
    fs.rmSync(stages, { recursive: true, force: true });
  } else {
    console.log("::warning title=No caches restored::actions/cache is not where the runner keeps a job's actions; building without them");
  }
  fs.appendFileSync(GITHUB_OUTPUT, `matched=${JSON.stringify(matched)}\nexact=${JSON.stringify(exact)}\n`);
}

main();
