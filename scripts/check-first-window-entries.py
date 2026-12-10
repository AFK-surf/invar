#!/usr/bin/env python3
"""Every Windows host entry (mb_host_*) that touches the app's first window, found by its calls, against the table of
what it does before that window is made (packages/host/DESKTOP.md, "The first window"). One of four kinds, none silent:

  as-is    an answer true of a window not made yet, or what it does needs nothing of the window
  held     kept, and done once the window is made (posted to the app: post_hwnd, pre_proc; or kept as said)
  make     the window made there and then, out of sight (win_app.c win_need; refused, said, where it cannot be)
  refuse   refused, with a result that says so

An entry that reaches the first window and is not in the table, or one in the table that no longer does, fails the
check: a new entry is classed before it lands. A `make` entry must reach win_need. --table prints the table (Markdown).
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "packages", "host", "native")

KINDS = {"as-is", "held", "make", "refuse"}
TABLE = {
    # what is posted to the app: held on the run's message-only window, handed on in order as the window is made
    "mb_host_wake_now": ("held", "wake posted (post_hwnd), handed on as the loop begins"),
    "mb_host_a11y_tree": ("held", "its answer posted to the app"),
    "mb_host_browser_drop_partition": ("held", "its end posted to the app"),
    "mb_host_browser_get_cookies": ("held", "its answer posted to the app"),
    "mb_host_browser_set_cookies": ("held", "its end posted to the app"),
    "mb_host_browser_set_cookies_async": ("held", "its end posted to the app"),
    "mb_host_browser_login_open": ("held", "its end posted to the app"),
    "mb_host_font_scale": ("held", "a change posted to the app"),
    "mb_host_image_load": ("held", "its end posted to the app"),
    "mb_host_image_load_bytes": ("held", "its end posted to the app"),
    "mb_host_image_load_raw_bytes": ("held", "its end posted to the app"),
    "mb_host_pdf_page_load": ("held", "its end posted to the app"),
    "mb_host_local_font_info": ("held", "its answer posted to the app"),
    "mb_host_mic_start": ("held", "its words posted to the app"),
    "mb_host_passwords_run": ("held", "its end posted to the app"),
    "mb_host_pick_start": ("held", "the pick posted to the app"),
    "mb_host_pick_state": ("held", "the pick posted to the app"),
    "mb_host_stream_audio": ("held", "its words posted to the app"),
    "mb_host_stream_av1": ("held", "its words posted to the app"),
    "mb_host_stream_flush": ("held", "its words posted to the app"),
    "mb_host_stream_frame": ("held", "its words posted to the app"),
    "mb_host_stream_frame_shown": ("held", "its words posted to the app"),
    "mb_host_stream_h264": ("held", "its words posted to the app"),
    "mb_host_stream_hevc": ("held", "its words posted to the app"),
    "mb_host_stream_jpeg": ("held", "its words posted to the app"),
    "mb_host_update_fetch": ("held", "its end posted to the app"),
    "mb_host_update_apply": ("held", "the quit it asks posted to the app"),
    "mb_host_update_mark_ready": ("held", "kept; the wake posted to the app"),
    "mb_host_view_close": ("held", "a kept partition's end posted to the app"),
    "mb_host_view_site_end": ("held", "its end posted to the app"),
    "mb_host_view_tell": ("held", "kept for a view made after the first frame; hover posted"),
    "mb_host_view_open": ("held", "its id now, its web view made after the first frame"),
    "mb_host_view_place": ("held", "kept for a view made after the first frame"),
    "mb_host_exit": ("as-is", "ends the process; a secret put on the clipboard taken off first"),
    # what the window is to be: kept, done as it is made or shown
    "mb_host_window_center": ("held", "centred as it is placed"),
    "mb_host_window_hide": ("held", "not shown as the run begins"),
    "mb_host_window_show": ("held", "shown as the run begins (held back: at window_show)"),
    "mb_host_window_set_visible": ("held", "the first's: window_show / window_hide; another's: none yet to show"),
    "mb_host_set_window_backdrop": ("held", "put as its renderer is made"),
    "mb_host_set_hide_to_tray": ("held", "the policy kept"),
    "mb_host_menu_setup": ("held", "the tray's menu kept, its icon put as the run starts"),
    "mb_host_set_full_screen": ("held", "made full screen as it is shown"),
    "mb_host_window_act": ("held", "minimized, zoomed or closed as it is shown"),
    "mb_host_system_tip": ("held", "its tip put as it is shown"),
    "mb_host_set_cursor": ("held", "the cursor kept, put as the pointer comes over it"),
    "mb_host_set_ime": ("held", "the input method kept, given as it is placed"),
    "mb_host_ime_action": ("held", "the input method kept, given as it is placed"),
    "mb_host_windows": ("held", "op 2 front: shown in front; op 5 title: its title; op 1: made (window_open_here); op 8: not shown"),
    # an answer true of a window not made yet
    "mb_host_full_screen": ("as-is", "full screen as said (set_full_screen)"),
    "mb_host_window_zoomed": ("as-is", "zoomed as said (window_act), else not"),
    "mb_host_window_corner": ("as-is", "its corner as it will be shown"),
    "mb_host_window_corner_at": ("as-is", "its corner as it will be shown"),
    "mb_host_ime_let_go": ("as-is", "no composition to let go"),
    "mb_host_window_drag": ("as-is", "follows a press in the window: none before it"),
    "mb_host_pointer_lock": ("as-is", "locks the window in front only: as for one not in front"),
    "mb_host_passkeys_get": ("as-is", "anchored to the window in front where the app's is not there"),
    "mb_host_clip_read": ("as-is", "the clipboard read with no owner, as it may be"),
    "mb_host_drive": ("as-is", "the runner's; its resize (8) makes the window (win_need)"),
    "mb_host_run": ("as-is", "makes and shows it"),
    "mb_host_display_capture_at_cursor": ("as-is", "the monitor under the cursor"),
    "mb_host_screen_work_area_at_cursor": ("as-is", "the monitor under the cursor"),
    "mb_host_screen_full_bounds_at_cursor": ("as-is", "the monitor under the cursor"),
    # made there and then (win_need), refused with a line said where it cannot be
    "mb_host_clipboard_set": ("make", "the clipboard's owner"),
    "mb_host_clipboard_set_result": ("make", "the clipboard's owner"),
    "mb_host_clipboard_set_html": ("make", "the clipboard's owner"),
    "mb_host_clipboard_set_html_result": ("make", "the clipboard's owner"),
    "mb_host_clipboard_secret": ("make", "the clipboard's owner, its timer"),
    "mb_host_clipboard_secret_result": ("make", "the clipboard's owner, its timer"),
    "mb_host_clipboard_secret_off": ("as-is", "a secret put since: none before the window"),
    "mb_host_clipboard_image": ("make", "the clipboard's owner"),
    "mb_host_clipboard_image_result": ("make", "the clipboard's owner"),
    "mb_host_clip_set": ("make", "the clipboard's owner"),
    "mb_host_display_capture": ("make", "the monitor it is on"),
    "mb_host_screen_work_area": ("make", "the monitor it is on"),
    "mb_host_screen_full_bounds": ("make", "the monitor it is on"),
    "mb_host_window_set_frame": ("make", "the first's frame"),
}

FIRST = re.compile(r"(?<![\w>.])(hwnd|pre_hwnd)(?!\w)|win_slots\[0\]\.h\b|\bmb_app_hwnd(_now)?\(\)|\bws->h\b|\bpost_hwnd\(\)")
HEAD = re.compile(r'^(?:extern "C" )?(?:static |inline |__attribute__\(\([^)]*\)\) )*[A-Za-z_][\w \*]*?\b([A-Za-z_]\w*)\s*'
                  r'\(([^;{}()]*(?:\([^()]*\)[^;{}()]*)*)\)\s*(?:const\s*)?\{', re.M)


def functions():
    funcs = {}
    for f in sorted(glob.glob(os.path.join(NATIVE, "win_*.*"))):
        if not f.endswith((".c", ".h", ".cpp")) or f.endswith("win_render.cpp"):
            continue  # (win_render.cpp's windows are the targets it is given)
        s = open(f, encoding="utf-8", errors="replace").read()
        for m in HEAD.finditer(s):
            name = m.group(1)
            if name in ("if", "for", "while", "switch", "return", "sizeof") or name in funcs:
                continue
            i, depth = m.end(), 1
            while i < len(s) and depth:
                depth += {"{": 1, "}": -1}.get(s[i], 0)
                i += 1
            body = s[m.end():i]
            # (a window given to it, or one of its own by that name: not the first)
            if re.search(r"\bhwnd\b", m.group(2)) or re.search(r"\bHWND\s+hwnd\b", body):
                body = re.sub(r"(?<![\w>.])hwnd(?!\w)", "", body)
            funcs[name] = (os.path.relpath(f, ROOT), s.count("\n", 0, m.start()) + 1, body)
    return funcs


def reach(funcs, seeds):
    callers = {}
    for n, (_, _, body) in funcs.items():
        for c in set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", body)):
            if c in funcs and c != n:
                callers.setdefault(c, set()).add(n)
    seen, todo = set(seeds), list(seeds)
    while todo:
        for c in callers.get(todo.pop(), ()):
            if c not in seen:
                seen.add(c)
                todo.append(c)
    return seen


def main():
    funcs = functions()
    # (the first window's own makers and posters are where an entry reaches it, not entries)
    direct = [n for n, (_, _, b) in funcs.items() if FIRST.search(b)]
    touching = reach(funcs, direct)
    needing = reach(funcs, ["win_need"])
    entries = sorted(n for n in funcs if n.startswith("mb_host_") and n in touching)
    faults = []
    for n in entries:
        if n not in TABLE:
            faults.append(f"{funcs[n][0]}:{funcs[n][1]}: {n} touches the first window and is not classed "
                          "(scripts/check-first-window-entries.py TABLE: as-is, held, make or refuse)")
    for n, (kind, _) in TABLE.items():
        if kind not in KINDS:
            faults.append(f"{n}: kind {kind!r} is none of {sorted(KINDS)}")
        if n not in funcs:
            faults.append(f"{n}: classed but no longer a Windows host entry")
        elif n not in touching:
            faults.append(f"{n}: classed but no longer touches the first window")
        elif kind == "make" and n not in needing:
            faults.append(f"{n}: classed make but never reaches win_need")
    if "--table" in sys.argv:
        print("| Entry | Kind before the window is made | What it does |")
        print("|---|---|---|")
        for n in entries:
            k, why = TABLE.get(n, ("?", "?"))
            print(f"| `{n}` | {k} | {why} |")
    for f in faults:
        print("first-window: " + f, file=sys.stderr)
    if faults:
        return 1
    counts = {k: sum(1 for n in entries if TABLE[n][0] == k) for k in sorted(KINDS)}
    print(f"OK: {len(entries)} Windows host entries touch the first window, each classed: {counts}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
