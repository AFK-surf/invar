// Saves one cache with the actions/cache/save the job has already downloaded, for a few seconds at most.
//
// Saving 4 MB took 38 s of a 149 s job when the cache service answered slowly (job 159607670153); it takes 1 to 3 s
// otherwise. A step's `timeout-minutes` is a whole minute at least.
//
// Give it a key no other run saves under: the service may keep the key of a save cut off half way taken for a day
// (https://github.com/actions/cache/issues/1612).
const cache = require("../cache.js");

async function main() {
  const { INPUT_KEY: key, INPUT_PATH: paths, INPUT_SECONDS: seconds } = process.env;
  const script = cache.script("save-only");
  const deadline = Date.now() + Number(seconds) * 1000;
  const { late, code } = script ? await cache.run("save", script, { key, path: paths }, {}, process.cwd(), deadline) : {};
  const why = !script ? "actions/cache is not where the runner keeps a job's actions" : late ? `not done in ${seconds} s` : code !== 0 ? `failed (${code})` : "";
  if (!why) return;
  console.log(`::warning title=Cache not saved::${key}: ${why}`);
  process.exitCode = 1;
}

main();
