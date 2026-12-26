# Merging to `main`

The rules of AGENTS.md 1.7 for merging a pull request, kept here to keep AGENTS.md under 16 KB.

- **Parallel pull requests are allowed; each merge to `main` is cleared by the maintainer.** Before you merge a pull request:
  1. Leave a comment on it whose first line is exactly `Ready for main: <full 40-character SHA of the current head>`, and
     which says from the next line on what it changes and which evidence below it brings (a new head needs a new comment),
     and add the label `ci:macos`. **Both `macos-arm64` and `macos-smoke` must pass on the head being cleared.**
     A non-draft pull request runs both on every push that touches macOS inputs (`scripts/ci-macos-relevant.py`); pull requests still in draft when the gate checks defer both until labelled `ci:macos`.
     The label runs both on the current head and every push after. If either job was skipped on an in-repo pull request, the
     `macOS on Ready` workflow re-runs `macos-gate` and its dependents right away when the CI run has ended, or waits up to
     150s for an in-progress run to end before re-running. If the run is still going after 150s, or on a pull request from a
     fork (which gets a read-only token), the maintainer re-runs `macos-gate` on the run's page.
     `macos-native` still runs only for Apple native or Web shader inputs, regardless of the label.
     On a pull request `macos-native`, `linux-native`, `linux-static-js-java` and the four Windows jobs (unless labelled
     `ci:windows`) are skipped when an earlier run of the same pull request passed them within 2 hours and none of their
     inputs, `main`'s included, changed since (`scripts/ci-pr-reuse.py`; the gate's log names that run). A re-run always runs them.
     A green `ci-wait.sh` with either required job skipped is insufficient.
  2. Wait for the maintainer's comment that starts `Maintainer: ok to merge` and names the head commit, and for the status `maintainer-ok` the maintainer sets on that head: `main` requires that status, and without it the pull request does not merge. A different head is not cleared: a head that changes is cleared anew.
  3. Read the pull request's comments once more before you merge. After a change to `PION_SHA`, core packages, or host inputs merges, wait for its `main` cache to warm before pushing a pull request that depends on it.
  4. Its checks must have run on a head that contains the `main` it merges into: a branch that has fallen behind is rebased and run once more first. (Where `main` moved only in files the change neither touches nor builds on, the maintainer may clear it as it is and says so.)
- **A job cut off by the 3 minute limit is not re-run to green.** Say on the pull request what was cut and why.
- **Evidence, by what a change touches** (all of it on the final head):
  - `packages/view`, `flex`, `signals`, `ui`: instruction counts (callgrind `Ir`, or instructions retired) of every `packages/bench` benchmark before and after, those that do not change listed too. Wall-clock times from a shared machine do not count.
  - A renderer (`apple_render.m`, `gles_render.h`, `win_render.cpp`, `web/host_webgpu.js`, `web/host.js`): the change run, not only compiled, on each backend it touches (Metal, GLES3 on llvmpipe, D3D11 on WARP, WebGPU (the Web's primary), WebGL2 (its fallback)), partial frames compared pixel for pixel with a cold full frame; say which backends were run.
  - A check `ui::Tester` makes by default, or what an existing one judges: the number of cases it newly fails in the suites of the apps built on Invar, before it merges.
  - Anything a person can see: same-size, same-data before and after offscreen renders (1.6).
  - Every change: an independent review by a different model than the author's, its scope not narrowed, its conclusion on the final head.
