# Scaffold templates

`invar new --template jsx-app` and `--template worker-app` copy `jsx_app/src/*` and `worker_app/src/*` from here, byte
for byte, into the new app; `scripts/invar` writes the app's `pion.toml` (its name, the paths to these packages and the
macOS frameworks). Changing a file under `src/` changes what every new app starts from.

Both are workspace members, so the workspace tests build and run each template's own test on every run. The CLI checks
(`scripts/test-invar-cli.sh`) assert that a generated app's `src/*` equals these files and that its `pion.toml` differs
from the member's only in the name and the paths.

`web-app` is not here: it depends on `host_web`, which builds only for wasm32, so its sources stay in `scripts/invar`.
