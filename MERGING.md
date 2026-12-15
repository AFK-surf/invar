# Merging to `main`

The rules of AGENTS.md 1.7 for merging a pull request, kept here to keep AGENTS.md under 16 KB.

- **Merges to `main` go one at a time, each cleared by the maintainer.** Before you merge a pull request:
  1. Leave a comment on it that starts `Ready for main:` and says what it changes and which evidence below it brings,
     and add the label `ci:macos`. A pull request runs `macos-arm64` on every push only when it touches what only
     macOS judges (`scripts/ci-macos-relevant.py`); the label runs it on the head and on every push after. Put on before
     a push, that push's run reads it; put on while the head's CI run is going or after it ended, the `macOS on Ready`
     workflow re-runs the run's `macos-gate`, and with it `macos-arm64`, in that same run once it has ended.
     The dependent `macos-native` job still runs only for Apple native or Web shader inputs, regardless of the label.
     Until then `ci-wait.sh` can say all passed with `macos-arm64` skipped: it must pass on the head
     being cleared, and a head where it was skipped is not cleared. A pull request from a fork gets a read-only token: labelled
     while its run goes, the run's end re-runs macOS all the same; labelled after, the maintainer re-runs `macos-gate`
     on the run's page.
  2. Wait for the maintainer's comment that starts `Maintainer: ok to merge` and names the head commit, and for the status `maintainer-ok` the maintainer sets on that head: `main` requires that status, and without it the pull request does not merge. A different head is not cleared: a head that changes is cleared anew.
  3. Merge only when the merge before it has finished its three `main` runs. Read the pull request's comments once more before you do.
  4. Its checks must have run on a head that contains the `main` it merges into: a branch that has fallen behind is rebased and run once more first. (Where `main` moved only in files the change neither touches nor builds on, the maintainer may clear it as it is and says so.)
- **A job cut off by the 3 minute limit is not re-run to green.** Say on the pull request what was cut and why.
- **Evidence, by what a change touches** (all of it on the final head):
  - `packages/view`, `flex`, `signals`, `ui`: instruction counts (callgrind `Ir`, or instructions retired) of every `packages/bench` benchmark before and after, those that do not change listed too. Wall-clock times from a shared machine do not count.
  - A renderer (`apple_render.m`, `gles_render.h`, `win_render.cpp`, `web/host.js`): the change run, not only compiled, on each backend it touches (Metal, GLES3 on llvmpipe, D3D11 on WARP, WebGL2), partial frames compared pixel for pixel with a cold full frame; say which backends were run.
  - A check `ui::Tester` makes by default, or what an existing one judges: the number of cases it newly fails in the suites of the apps built on Invar, before it merges.
  - Anything a person can see: same-size, same-data before and after offscreen renders (1.6).
  - Every change: an independent review by a different model than the author's, its scope not narrowed, its conclusion on the final head.
