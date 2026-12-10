# DevTools protocol probe (Windows, exp/win-cdp-probe)

Build `src/main.pion` with `pion.toml` (`INVAR_REV` = the exp/win-cdp-probe head), run `run.ps1 -Exe <the exe>`
(about 105 s; a window opens with three web views). Send back what it prints from `===== q1` on.

`run.ps1` first lists the steps it will tell (the app run with `CDPPROBE_DUMP=1`, nothing opened), and ends with
`CDPPROBE_SELFCHECK valid=1|0 steps tags missing=[…] empty_method unknown_op deferred`: `valid=1` where every step's tag
has a line, no line is a call with no method and no order went unknown. A run with `valid=0` answers nothing for the
tags it misses. `deferred` counts orders told before a view's web view was made: done once it was (`deferred-no-web`
lines, then theirs). The host's reading of every step is checked apart from WebView2 by
`packages/host/tests/cdp_probe_ops_test.c` (`cc … && ./t steps.txt`: every step read as the order its key names).

Every line is `CDPPROBE <tag> ...`. A call's line: `vid kind method hr ok ms len targets pages others cb_ui [seen_* cookies] [session=1]`
(`hr` the call's HRESULT, `ok` 1 where it succeeded, `ms` call to completion, `len` the result's length in bytes,
`targets` how many targetIds the result names, `pages` of type page, `others` the rest, `cb_ui` 1 where the completion
came on the window's thread). `timeout` instead: no completion in 10 s. `call_hr=` instead: the call itself refused.
An event's line: `CDPPROBE event <tag> vid name n ms` (up to 5 per subscription). Kinds: 2 page, 3 site, 5 browser.

## q1 — with AreDevToolsEnabled = FALSE (as the host has it)
- `q1-off-eval`, `q1-off-version` per kind: `ok=1` = calls work with DevTools off; `ok=0` / `call_hr` = they do not.
- `q1-off-load ... listen=... receiver_hr add_hr`: subscribing worked (both 0x00000000); `CDPPROBE event q1-off-load`
  lines after `q1-off-reload` = events really arrive (none = subscribed but deaf).
- `q1-off-binding` / `q1-off-addbinding` / `q1-off-callbinding`, then `event q1-off-binding ... name=Runtime.bindingCalled`
  = a page's call of a binding reaches the host (the "user took over" signal); no event = it does not.
- `q1-on-*` the same with DevTools on (`devtools ... on=1 hr`), for comparison.

## q2 — what the browser's (kind 5) channel reaches (the site's, kind 3, beside it)
- `q2-info` per kind: `bpid` (browser process id), `udf` (a hash of the user data folder), `profile`, `inprivate`.
  Same `bpid` and `udf` across kinds = one browser process and folder; `profile` tells them apart.
- `q2-targets-browser`: `targets`/`pages` = how many targets its `Target.getTargets` names (1 = its own alone; more =
  it sees the other views).
- `q2-attach-browser-*`: `other_target=1` = another target than its own was listed; `-attach ... ok session=1` = it
  could attach (flatten); `-session ... ok=1` = a call on that session worked (`no-session` = none to call on).
  Then a host's method list alone does not keep it in: the session call must be closed too.
- `q2-cookies-browser ... seen_probe_page seen_probe_site seen_probe_browser cookies`: the page's and the site's cookies
  seen from the browser (1) or not (0); `seen_probe_browser=1` shows the call reads its own at all.
  `q2-storage-browser` the same through `Storage.getCookies` with no context named (it reads the browser's default
  context, not the browser view's own InPrivate one, so 0 there is expected); `q2-storage-browser-ctx` the same naming
  the view's own `browserContextId` (`context_known=1`): its own cookie seen there (`seen_probe_browser=1`) settles
  that the two differ by context only.
- `q2-create-browser-create` `ok` = it could make a target (then `-close`).

## q3 — off the screen, three ways (the browser view)
- `<tag> state=a|b|c|show|where` lines (`where` changes nothing, says where it is): a = the view alone off (the window shown), b = the window minimized, c = the window hidden
  (`visible`, `iconic`, `foreground`, `covered` (another window at its middle: what Chromium may count as occluded),
  `view_visible` as the host has it, `ctrl_visible` as WebView2's controller says, `suspended`).
- per state X: `event q3X-load` after `q3X-nav` = the page loaded off the screen (none = not); `q3X-shot len` = the
  screenshot's size (len near 0 or `timeout` = no picture); `q3X-shot2` the same with `fromSurface:false`.
- `CDPPROBE suspended vid=` = the host suspended the hidden view (TrySuspend); `q3c-insuspend-eval`/`-shot` = calls
  made after that (ok, ms or timeout); a `resumed` line before them = a call woke it (none = it did not).
  `q3c-where` just before them says what the window and view were then (a screenshot that times out with the view
  neither hidden nor suspended: look at `covered` and `foreground`).

## q4 — threads and time
- `q4-lat-hidden latency n p50_ms max_ms` (window hidden, no frames asked) against `q4-lat-on` (shown): calls'
  completions still come with no frame, and how long they take.
- `q4-off offthread_raw hr marshal hr marshaled hr`: a call from another thread on the bare pointer (expected
  0x8001010e RPC_E_WRONG_THREAD) and on a marshaled one; `q4-off raw|marshaled completed ... cb_ui` where a
  completion came and on which thread.

## Round 3 (this head): the cookie boundary, and every way of a picture off the screen
- `q2-load ... load_retry tries=3`, then a `q2-load vid=3 load ok= status= web_error= left=` line per load of the
  browser's own page (loaded again while one fails, at most 3 more times): the cookie lines after it count only where
  one says `ok=1`.
- `q2-doccookie` (each view): `document.cookie` as its own page has it (`seen_probe_*=1`: that view's cookie is there
  at all). Then `q2-cookies-*` (`Network.getAllCookies`), `q2-storage-browser` (`Storage.getCookies`, no context named)
  and `q2-storage-*-ctx` (the view's own `browserContextId` named). A refused call's line ends `err=<what it said>`
  (spaces as `_`, at most 200 bytes), as every failed call's now does.
- q3, the browser view, 14 s for each way, one after another: `on` (on the screen: the control), `a` (the view alone
  hidden), `b` (minimized), `c` (hidden), `cover` (shown, a topmost window of the probe's over it, not focused),
  `winoff` (shown, moved past the screens' right edge), `viewout` (the view kept visible, its content moved 30000 px out
  of the window). For each way X:
  - `q3X state=` / `q3X-where` (2.5 s in) / `q3X-where2` (13.4 s in): where the window and view are, whether the view is
    suspended (`where2` after the pictures: woken or not), `covered`, `foreground` (did the window come to the front).
  - `event q3X-load` after `q3X-nav`: the page loaded there.
  - all at once, 10 s each at most: `q3X-shot` (`Page.captureScreenshot`), `q3X-shot2` (`fromSurface:false`),
    `q3X-beyond` (`captureBeyondViewport:true`), `q3X-preview` (`ICoreWebView2::CapturePreview`, PNG, `len` its bytes);
    then `q3X-front` (`Page.bringToFront`) and `q3X-front-shot`, `q3X-focus` (`Emulation.setFocusEmulationEnabled`) and
    `q3X-focus-shot`. Each: `ok`, `len` (bytes of the answer; a picture is some KB), `ms`, or `timeout`.
  - `suspended` / `resumed` lines between them (in the full stdout, in order): what woke it.
- Every failed call's line ends `err=<what it said>`; a `Runtime.evaluate` or `Page.createIsolatedWorld` that worked
  ends `res=<its answer>` (at most 160 bytes, spaces as `_`).

## Round 3, also: the names the downstream asked for, checked
- `q5-xctx-browser` (the site as the other view) and `q5-xctx-site` (the browser as the other):
  - `-src-tree`, then `src_frame_known=1`: the other view's own channel gave its frame. `-src-world`, then
    `src_context=N`: it made a world there, context N.
  - `-eval-own ... res=`: that context used from its own view (the control: its own address).
  - `-eval-ctx ... res=|err=`: the same context number used from this view's channel. Its own address there, or this
    view's, or a refusal. Context numbers are per view if this one never answers with the other's address.
  - `-world-frame ... res=|err=`: a world asked for in the other view's frame from this view's channel. A refusal is
    what keeps a frame id inside its own view.
- `q5-inject-main` / `-world` / `-reload`, then `q5-inject-seen res=...main=number,iso=undefined`: a script added with
  no world runs where the page's own scripts see it (`main=number`); one with `worldName` does not (`iso=undefined`).
- q6, the browser view hidden (`q6-hide`, then suspended):
  - `q6-focus`, `q6-key-down`/`-up`, `q6-text`, `q6-mouse-*`: `ok`, `ms`, or `timeout`.
  - `q6-where` / `q6-where2` and the `suspended`/`resumed` lines between: whether input woke it.
  - `q6-keys-hidden` (each view): `res=...keys=...`: the keys each page saw. Only the browser's should have `q`. Then
    the same shown (`q6-key-*-shown`, `q6-keys-shown`, `w`).
  - Keys reaching the app's own window are not seen here (the app does not log its keys).
