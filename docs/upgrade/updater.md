# The updater comes from the official packages

`packages/updater_sys` and `packages/updater_cli` hand on `AFK-surf/pion-native`'s `updater_sys` and `updater_cli`, both
at `updater_cli-v0.1.2`, and `packages/updater` rests on `updater-v0.3.10`. An app that builds its helper from
`packages/updater_cli` and calls the host's `update_*` alone changes its manifest and nothing else:

```toml
[native]
allow_deps = ["halt", "host", "hostapi", "updater_sys"]   # where the helper is built
```

What else may be noticed:

- **A slow start is not a sick one.** The hosts gave a new build 20 s to call `hostapi::update_mark_ready()`. Now one that
  ends before it did is rolled back at once and quarantined the second time; one that runs and never says it is taken back
  after 300 s; nothing else ends it. `--health-timeout-ms` is still taken and does nothing.
- **Windows: `<root>\current\<App>.exe`.** An app that runs from there is updated by renaming whole folders (`current`, `lkg`,
  `staged` in `<root>`), so its path stays the same, once `<root>\.updater-fixed-layout` is there. Its installer lays out
  `<root>\current` and writes that file, empty: it says that `lkg` and `staged` beside it are the updater's to delete. Any
  other folder, one called `current` without that file too, is updated file by file as before, and an install in
  `releases\<build>` still opens.
- **A feed past its `expires_at` is taken.** Its signature and its revoked builds are checked as before;
  `verify_release_feed`'s `now_unix` and `require_expiry` are still taken and do nothing.
- **No keys, no update.** `check_for_update` with no `pinned_pubkeys` took any feed; now it is an error.
- **`updater_sys`:** `file_write_open` gives an `Option[FileWriter]`, and `lock_release` and `LockResult::Acquired` hold a
  `FileLock`, both an `Int64` before.
- **`updater::UpdateController`** is a desktop app's update as one signal (`state`, `check`, `download`, `restart`), with
  `serve_updates` on a `ui::Worker` thread. `packages/updater` depends on `ui` and `signals` for it.
