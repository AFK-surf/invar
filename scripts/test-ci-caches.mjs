#!/usr/bin/env node
// scripts/ci-caches with stand-ins for actions/cache/restore and /save, in a directory laid out like a runner's.
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const actions = path.join(import.meta.dirname, "ci-caches");

// Unpacks what the key says relative to its workspace, as tar does with a cache's ../../_temp/... names.
const standIn = `
const fs = require("node:fs"), path = require("node:path");
const { INPUT_KEY: key, INPUT_PATH: paths, GITHUB_OUTPUT: output } = process.env;
if (process.env.INPUT_CACHES) throw new Error("the action's own input leaked");
const put = (name, text) => {
  const to = path.resolve(process.env.GITHUB_WORKSPACE, "../../_temp", name);
  fs.mkdirSync(path.dirname(to), { recursive: true });
  fs.writeFileSync(to, text);
};
const say = (name, value) => fs.appendFileSync(output, name + "<<ghadelimiter_1\\n" + value + "\\nghadelimiter_1\\n");
console.log("::add-mask::signature\\n::debug::address?sig=signature\\n::warning::of its own\\nsaid");
if (key !== "renamed") say("cache-primary-key", key);
if (!paths.startsWith(path.join(process.env.RUNNER_TEMP, "cas"))) throw new Error("the paths asked for changed: " + paths);
if (key === "full") {
  put("cas/obj/a.o", "full"); put("cas/obj/b.o", "full"); say("cache-matched-key", key); say("cache-hit", "true");
} else if (key === "stub") {
  put("cas/obj/b.o", "stub"); put("cas/obj/c.o", "stub"); say("cache-matched-key", process.env["INPUT_RESTORE-KEYS"].split("\\n")[1]); say("cache-hit", "false");
} else if (key === "hang") {
  put("cas/obj/half.o", "ha");
  require("node:child_process").spawn(process.execPath, ["-e", "setTimeout(() => {}, 60000)"], { stdio: "inherit" });
  setTimeout(() => {}, 60000);
} else if (key === "elsewhere") {
  say("cache-matched-key", key); say("cache-hit", "true");
} else if (key === "blocked") {
  put("cas/obj/a.o/b.o", "full"); say("cache-matched-key", key); say("cache-hit", "true");
} else if (key === "crash") {
  put("cas/obj/half.o", "ha"); process.exitCode = 1;
}
`;

function run(keys, { seconds = 30, installed = true } = {}) {
  const work = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), "restore-caches-test-")));
  try {
    const temp = path.join(work, "_temp");
    const workspace = path.join(work, "repo", "repo");
    const script = path.join(work, "_actions/actions/cache/0123/dist/restore-only/index.js");
    for (const dir of [temp, workspace]) fs.mkdirSync(dir, { recursive: true });
    if (installed) {
      fs.mkdirSync(path.dirname(script), { recursive: true });
      fs.writeFileSync(script, standIn);
    }
    const caches = keys.map((key, i) => ({ id: `c${i}`, path: [path.join(temp, "cas")], key, "restore-keys": ["x-", "y-"] }));
    const output = path.join(work, "output");
    const started = Date.now();
    const ran = spawnSync(process.execPath, [path.join(actions, "restore/index.js")], {
      env: { ...process.env, GITHUB_OUTPUT: output, GITHUB_WORKSPACE: workspace, RUNNER_TEMP: temp, INPUT_CACHES: JSON.stringify(caches), INPUT_SECONDS: String(seconds) },
      encoding: "utf8",
    });
    assert.equal(ran.status, 0, ran.stdout + ran.stderr);
    const obj = path.join(temp, "cas/obj");
    const files = fs.existsSync(obj) ? Object.fromEntries(fs.readdirSync(obj).sort().map((f) => [f, fs.readFileSync(path.join(obj, f), "utf8")])) : {};
    const outputs = Object.fromEntries(fs.readFileSync(output, "utf8").trim().split("\n").map((l) => [l.slice(0, l.indexOf("=")), JSON.parse(l.slice(l.indexOf("=") + 1))]));
    assert.deepEqual(fs.readdirSync(temp).filter((f) => f !== "cas"), [], "nothing left beside");
    return { ...outputs, files, log: ran.stdout, seconds: (Date.now() - started) / 1000 };
  } finally {
    fs.rmSync(work, { recursive: true, force: true });
  }
}

// Together in one place; where two hold a file, the first one's stays.
let r = run(["full", "stub"]);
assert.deepEqual(r.files, { "a.o": "full", "b.o": "full", "c.o": "stub" });
assert.deepEqual([r.matched, r.exact], [{ c0: "full", c1: "y-" }, { c0: true, c1: false }]);

// What it hides and its debug lines go to the runner as they are; the rest is only text.
r = run(["none"]);
assert.match(r.log, /^::add-mask::signature\n::debug::address\?sig=signature\n\[c0\] ::warning::of its own\n\[c0\] said$/m);

// One that hangs is cut off with what it started, leaves no half file, and the others still count.
r = run(["hang", "stub", "none"], { seconds: 2 });
assert.deepEqual(r.files, { "b.o": "stub", "c.o": "stub" });
assert.deepEqual([r.matched, r.exact], [{ c0: "", c1: "y-", c2: "" }, { c0: false, c1: false, c2: false }]);
assert.match(r.log, /::warning title=Cache c0 not restored::cut off at the deadline/);
assert.doesNotMatch(r.log, /::warning title=Cache c2/, "a cache that is not there is no failure");
assert.ok(r.seconds < 15, `took ${r.seconds} s`);

// One that fails leaves no half file either.
r = run(["crash"]);
assert.deepEqual([r.files, r.matched], [{}, { c0: "" }]);
assert.match(r.log, /c0 not restored::failed \(1\)/);

// One said to be restored but not unpacked where expected, or whose outputs have other names, counts as not there.
r = run(["elsewhere", "renamed", "stub"]);
assert.deepEqual(r.files, { "b.o": "stub", "c.o": "stub" });
assert.deepEqual([r.matched, r.exact], [{ c0: "", c1: "", c2: "y-" }, { c0: false, c1: false, c2: false }]);
assert.match(r.log, /c0 not restored::restored from elsewhere, but not where expected/);
assert.match(r.log, /c1 not restored::ended without the outputs expected/);

// One that cannot be moved into place (a directory where a file is) is said so, and the job goes on.
r = run(["full", "blocked"]);
assert.deepEqual(r.files, { "a.o": "full", "b.o": "full" });
assert.deepEqual(r.matched, { c0: "full", c1: "" });
assert.match(r.log, /c1 not restored::E[A-Z]+/);

// Without actions/cache the job goes on, and says why it is slow.
r = run(["full"], { installed: false });
assert.deepEqual([r.files, r.matched, r.exact], [{}, { c0: "" }, { c0: false }]);
assert.match(r.log, /::warning title=No caches restored/);

// Saving: what is to be saved and the key go on as they are; one cut off or failed says so and fails its step.
const saver = `
const { INPUT_KEY: key, INPUT_PATH: paths } = process.env;
if (process.env.INPUT_SECONDS) throw new Error("the action's own input leaked");
if (key === "hang") {
  require("node:child_process").spawn(process.execPath, ["-e", "setTimeout(() => {}, 60000)"], { stdio: "inherit" });
  setTimeout(() => {}, 60000);
} else if (key === "crash") process.exitCode = 1;
else console.log("saved " + JSON.stringify([key, paths]));
`;

function save(key, { seconds = 30, installed = true } = {}) {
  const work = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), "save-cache-test-")));
  try {
    const script = path.join(work, "_actions/actions/cache/0123/dist/save-only/index.js");
    fs.mkdirSync(path.dirname(script), { recursive: true });
    if (installed) fs.writeFileSync(script, saver);
    const started = Date.now();
    const ran = spawnSync(process.execPath, [path.join(actions, "save/index.js")], {
      env: { ...process.env, RUNNER_TEMP: path.join(work, "_temp"), INPUT_KEY: key, INPUT_PATH: "a\nb", INPUT_SECONDS: String(seconds) },
      encoding: "utf8",
    });
    return { status: ran.status, log: ran.stdout + ran.stderr, seconds: (Date.now() - started) / 1000 };
  } finally {
    fs.rmSync(work, { recursive: true, force: true });
  }
}

r = save("k");
assert.deepEqual([r.status, r.log], [0, '[save] saved ["k","a\\nb"]\n']);
r = save("hang", { seconds: 2 });
assert.equal(r.status, 1);
assert.match(r.log, /::warning title=Cache not saved::hang: not done in 2 s/);
assert.ok(r.seconds < 15, `took ${r.seconds} s`);
r = save("crash");
assert.equal(r.status, 1);
assert.match(r.log, /not saved::crash: failed \(1\)/);
r = save("k", { installed: false });
assert.equal(r.status, 1);
assert.match(r.log, /not saved::k: actions\/cache is not where/);

// A job's actions are downloaded only where a step of its own names them: each job using ours names actions/cache too, and
// saves under a key of its run (a save cut off may keep its key taken for a day).
const jobs = fs.readFileSync(path.join(actions, "../../.github/workflows/ci.yml"), "utf8").split(/^  (?=[\w-]+:$)/m);
const users = jobs.filter((job) => job.includes("uses: ./scripts/ci-caches/"));
assert.ok(users.length >= 3, `${users.length} jobs use ci-caches`);
for (const job of users) {
  assert.match(job, /^        uses: actions\/cache(\/\w+)?@/m, `${job.split("\n")[0]} never names actions/cache`);
  for (const step of job.split(/^      - /m).filter((step) => step.includes("uses: ./scripts/ci-caches/save"))) {
    assert.match(step, /key: .*\$\{\{ github\.run_id \}\}-\$\{\{ github\.run_attempt \}\}$/m, step);
  }
}

console.log("ci-caches: ok");
