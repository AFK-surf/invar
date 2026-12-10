# Site stream probe, fourth round (Windows, exp/win-site-stream2)

Build `src/main.pion` with `pion.toml` (`INVAR_REV` = the exp/win-site-stream2 head) and run `run.ps1 -Exe <exe>`. A
run takes about a minute (150 s at most) and opens one window with two site views: A (left, at `/`) runs the steps, B
(right, at `/b`) fetches beside it the whole time. Send back everything from `===== SS2` on. (`page.js` is the pages'
script; `src/main.pion` carries it as `PAGE`.)

The host's lines are `SS2 <what> <host ms> ...`. The pages' lines come out as `SS2PAGE <host ms> ...`, which puts A's
and B's on one clock. Every step has a deadline of its own: past it the step says `err=timeout` and the run goes on.

## The verdicts (JUDGE)
- `sse_incremental=1`: an event stream's 10 events (100 ms apart, then its end) reached the page as they were sent.
  `0` with `events=10` means they all came at its end.
- `channels json=a/100 jsonbig=b/20 shared=c/100 sharedbig=d/20`: how many web messages (4 KiB each, 10 ms apart, then
  1 MiB back to back) and shared buffers (64 KiB, 10 ms apart, then 1 MiB back to back) arrived. The host's
  `SS2 channel kind=...` line gives each kind's round trip (host post, page echo, host) as p50/p95/max, and how long the
  sends took (`send_span_ms`).
- `loop_incremental=1`: a loopback HTTP server's chunked answer (40 × 4 KiB, 50 ms apart), fetched by A's page, came as
  it was sent. `err=` names a refusal (mixed content, the private-network rules).
- `whole_blocks_same_view` / `whole_blocks_loop`: while one answer of A's is held the way main holds every answer (its
  deferral kept until its end, which never comes: `SS2 whole-held`), does a small answer of A's own site (`1` = it timed
  out after 3 s), and a fetch from the loopback server (the real network stack), still come.
- `stream_blocks_loop` / `stream_blocks_same_view`: the same while one of A's answers is being streamed and never ends,
  read on WebView2's own thread, which waits in its read (last, because it may hold WebView2's reader for good).
- `SS2 CROSS JUDGE whole_blocks_other_view` / `stream_blocks_other_view` (computed by run.ps1): B's fetches inside each of
  A's stuck windows (`A-stuck-*-start` … `-end`, by the host's clock). `1` means none of B's came back fast (≤ 300 ms) in
  that window and some were slow or failed: the stuck answer held up another view's answers too. B says every 4th fetch
  and every slow or failed one.

## The host's lines
- `SS2 whole-held req` / `SS2 whole-end req bytes`: an answer held whole (main's way) and its end.
- `SS2 respond`, `SS2 read ... tid ui waited_ms`, `SS2 end`, `SS2 stream-let-go early=1`, `SS2 gone`,
  `SS2 stream-released`: a streamed answer, as in round three. `stream-let-go early=1` after A lets its stuck stream go
  means WebView2 told the host the page let it go.
- `SS2 loop-req` / `loop-tx` / `loop-end` / `loop-cancel`: the loopback server.

## Self-check (last line)
`SS2_SELFCHECK valid=1|0 alive_a alive_b page_done missing=[...] fail=[...]`. `valid=1` means both pages came up, every
verdict was said, and A reached its end. A run with `valid=0` answers only what it says.
