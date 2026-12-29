# Merging to `main`

The rules of AGENTS.md 1.7 for merging a pull request, kept here to keep AGENTS.md under 16 KB.

- **Parallel pull requests are allowed; each merge to `main` is cleared by the maintainer.** Before you merge a pull request:
  1. Leave a comment on it whose first line is exactly `Ready for main: <full 40-character SHA of the current head>`, and
     which says from the next line on what it changes and which evidence below it brings (a new head needs a new comment),
     and add the label `ci:macos`. **Both `macos-arm64` and `macos-smoke` must pass on the head being cleared.**
     Drafts defer all three macOS jobs, even if `ci:macos` remains from an earlier review. Mark the pull request ready
     for review to get macOS feedback. Once ready, each push runs both required jobs for matching macOS inputs
     (`scripts/ci-macos-relevant.py`) or whenever labelled `ci:macos`. The label leaves `macos-native` scoped to Apple
     native and Web shader inputs. Changes confined to `web/host.js`, `web/host_webgpu.js` or
     `scripts/check-web-shaders.mjs` select `macos-native` for `web-shaders-metal` until the label requests both
     required jobs as well.
     A draft skips all three jobs together. Without `ci:macos`, marking an in-repo pull request ready re-runs
     `macos-gate` only if all three skipped. With `ci:macos`, marking it ready or adding the label after Ready
     requests a re-run if either required job skipped. This repeats the gate and its dependents in the existing
     CI run, leaving Linux results intact.
     If the CI run was cancelled or any macOS job failed, was cancelled or timed out, neither event retries it.
     Check the logs, report any cutoff on the pull request and push a fix. For a fork or a run still in progress
     after 150s, the maintainer checks these same conditions once CI finishes and re-runs `macos-gate` if needed.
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
