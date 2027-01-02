// node packages/host/tests/ohos_bridge_test.mjs (Node 24+)
// Run the shell logic with deterministic system and native callbacks.
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

async function loadBridge() {
  const file = new URL('../../../ohos/entry/src/main/ets/entryability/Bridge.ets', import.meta.url);
  const source = readFileSync(file, 'utf8').replace(/^import .*;$/gm, '');
  const dir = mkdtempSync(join(tmpdir(), 'ohos-bridge-'));
  try {
    const path = join(dir, 'bridge.mts');
    writeFileSync(path, 'const { invar, fs, photos, picker, canIUse, environment, fileUri, hilog } = globalThis.shell;\n' +
      source + '\nexport { selection, pick, destination };\n');
    return await import(pathToFileURL(path).href);
  } finally {
    rmSync(dir, { recursive: true });
  }
}

let media = true, done = true, issued, options, callback, releases = 0;
const messages = [], closed = [], calls = [];
globalThis.shell = {
  canIUse: cap => media || !cap.endsWith('PhotoAccessHelper.Core'),
  environment: { getUserDownloadDir: () => 'downloads' },
  fileUri: { getUriFromPath: path => path },
  hilog: { warn: assert.fail },
  invar: {
    bridge(cache, downloads, files, send) {
      assert.deepEqual([cache, downloads, files], ['cache', 'downloads', 'files']);
      callback = send;
    },
    picked: () => done ? 1 : -1,
    pickDone: () => done,
    post(channel, json) { assert.equal(channel, 'system'); messages.push(JSON.parse(json)); }
  },
  fs: {
    OpenMode: { READ_ONLY: 0 },
    open: uri => ({ fd: uri, name: uri }),
    stat: fd => ({ isFile: () => fd !== 'dir', size: 0 }),
    close: file => closed.push(file.fd)
  },
  picker: {
    DocumentSelectOptions: class {},
    DocumentSaveOptions: class {},
    DocumentViewPicker: class {
      select(opts) { options = opts; return ['dir', 'empty', 'last']; }
      save(opts) { return opts.newFileNames; }
    }
  },
  photos: {
    PhotoType: { VIDEO: 'video', IMAGE: 'image' },
    getPhotoAccessHelper: () => ({
      showAssetsCreationDialog: (_, configs) => [configs[0].photoType],
      release() { releases++; }
    })
  }
};
const { Bridge, pick, selection, destination } = await loadBridge();
delete globalThis.shell;
await selection({}, 2 | 128 | 64);
assert.equal(options.maxSelectNumber, 1);
assert(options.fileSuffixFilters[0].includes('.jpg,.jpeg,.png'));
await pick({}, 1, 2, '');
assert.equal(options.fileSuffixFilters, undefined);
assert.deepEqual(closed.splice(0), ['dir', 'empty', 'last']);
assert.deepEqual(messages.splice(0), [{ pick_skipped: { pick: 1, names: ['dir'] } }]);
done = false;
await pick({}, 2, 2, '');
assert.deepEqual(closed, ['dir', 'empty']);
assert.deepEqual(messages, []);
for (const ext of ['mp4', 'MOV', 'm4v', 'webm']) {
  assert.deepEqual(await destination({}, 3, 'clip.' + ext, '', 'path'), ['video']);
}
assert.deepEqual(await destination({}, 3, 'clip.mov', 'image/png', 'path'), ['image']);
assert.equal(releases, 5);
media = false;
assert.deepEqual(await destination({}, 3, 'photo.jpg', '', 'path'), ['photo.jpg']);

const bridge = new Bridge();
bridge.install({
  cacheDir: 'cache', filesDir: 'files',
  startAbility(want) {
    calls.push(want.type);
    if (calls.length === 1) return new Promise((_, reject) => { issued = reject; });
    return Promise.resolve();
  }
});
callback('share', 0, 0, '', 'text/plain', '', 'first');
callback('share', 0, 0, '', 'text/html', '', 'second');
await new Promise(resolve => setImmediate(resolve));
assert.deepEqual(calls, ['text/plain']);
issued(new Error('no target'));
await bridge.shares;
assert.deepEqual(calls, ['text/plain', 'text/html']);
assert.match(messages[0].share_failed.reason, /no target/);
console.log('PASS file checks, cancellation, filters, photo type and fallback, install, serialized share after rejection');
