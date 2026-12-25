#!/usr/bin/env python3
"""Every Windows host entry (mb_host_*) that touches the app's first window, found by its calls, against the table of
what it does before mb_host_run makes that window (packages/host/DESKTOP.md, "Before the first window"). One of three
kinds, none silent:

  as-is    an answer true of a window not made yet, or what it does needs nothing of the window
  held     kept, and done once the window is made (posted to the app: win_app.c post_app; or kept as said)
  refuse   refused, with a result that says so and a line on stderr (win_app.c first_refused)

An entry that reaches the first window and is not in the table, or one in the table that no longer does, fails the
check: a new entry is classed before it lands. A `refuse` entry must reach first_refused. --table prints the table
(Markdown); --self-test checks the scan itself sees a window slot asked by id or taken by its address, a head over several
lines, the handle asked of the host, a body with a brace in a string, and keeps a static function of one file, or of the
files compiled as one with it, apart from another file's of the same name.

Not seen: an entry that reaches the window only through a function pointer it is handed or a thread it starts (the
call graph is read from the source by name). Such an entry is classed by hand.
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "packages", "host", "native")

KINDS = {"as-is", "held", "refuse"}
TABLE = {
    # what is posted to the app: held in order (post_app, at most MB_HELD_MOST), posted to the window as it is made
    "mb_host_wake_now": ("held", "held (post_app), posted to the window as it is made"),
    "mb_host_wake_after": ("held", "its time kept, the run's loop waking then"),
    "mb_host_wake_window_after": ("held", "the first's: the run's wake kept (wake_after), its loop waking then"),
    "mb_host_view_control": ("held", "a deferred view's zoom kept; back / forward / reload / stop nothing to do"),
    "mb_host_a11y_tree": ("held", "its answer posted to the app"),
    "mb_host_browser_delete_cookies": ("held", "its end posted to the app"),
    "mb_host_browser_drop_partition": ("held", "its end posted to the app"),
    "mb_host_browser_get_cookies": ("held", "its answer posted to the app"),
    "mb_host_browser_get_cookies_for_url": ("held", "its answer posted to the app"),
    "mb_host_browser_set_cookies": ("held", "its end posted to the app"),
    "mb_host_browser_set_cookies_async": ("held", "its end posted to the app"),
    "mb_host_font_scale": ("held", "a change posted to the app"),
    "mb_host_image_load": ("held", "its end posted to the app"),
    "mb_host_image_load_bytes": ("held", "its end posted to the app"),
    "mb_host_image_load_raw_bytes": ("held", "its end posted to the app; a small MBRAWPRE image on a live device ready at once"),
    "mb_host_keep_finish": ("held", "its wake posted to the app"),
    "mb_host_pdf_page_load": ("held", "its end posted to the app"),
    "mb_host_marks_start": ("held", "its end posted to the app"),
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
    "mb_host_view_tell": ("held", "kept for a view made after the first frame; hover posted"),
    "mb_host_view_open": ("held", "its id now, its web view made after the first frame"),
    "mb_host_view_site_load": ("held", "its address kept as the first of a view made after the first frame"),
    "mb_host_view_place": ("held", "kept for a view made after the first frame"),
    "mb_host_window_key": ("as-is", "a web page's key, none made yet: asked as the window its page is in"),
    "mb_host_window_key_record": ("as-is", "a web page's accepted key, none made yet: recorded in the window its page is in"),
    "mb_host_window_key_up": ("as-is", "a web page's key release, none made yet: released from the window its page is in"),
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
    "mb_host_windows": ("held", "op 2 front: shown in front; op 5: its title; op 8: not shown; op 1 (window_open_here) refused"),
    "mb_host_window_set_frame": ("held", "the first's frame, put before it is shown, in the order said"),
    "mb_host_window_set_level": ("held", "the first's level, put before it is shown, in the order said"),
    "mb_host_window_set_ignores_mouse": ("held", "the first's click-through, put before it is shown, in the order said"),
    "mb_host_window_set_exclude_from_capture": ("held", "the first's exclusion from capture, put before it is shown, in the order said"),
    "mb_host_window_set_hit_rects": ("held", "the first's hit rects, put before it is shown, in the order said"),
    "mb_host_set_badge": ("held", "the count kept, put as its taskbar button is made"),
    "mb_host_set_dark": ("held", "kept, its title bar drawn so as it is made"),
    # an answer true of a window not made yet
    "mb_host_full_screen": ("as-is", "full screen as said (set_full_screen)"),
    "mb_host_window_zoomed": ("as-is", "zoomed as said (window_act), else not"),
    "mb_host_window_inset": ("as-is", "its inset as set up, none where full screen is said"),
    "mb_host_window_backdrop_supported": ("as-is", "the system's answer, no window needed"),
    "mb_host_non_mod_keys_held": ("as-is", "none held: no window to hold them"),
    "mb_host_pointer_kinds": ("as-is", "the system's metrics, no window needed"),
    "mb_host_hover_kinds": ("as-is", "the system's metrics, no window needed"),
    "mb_host_back_enabled_for": ("as-is", "the window's own setting: none yet"),
    "mb_host_present": ("as-is", "a frame's: none before the window"),
    "mb_host_request_frame": ("as-is", "a frame owed, as the run asks one anyway"),
    "mb_host_request_frame_win": ("as-is", "a frame owed, as the run asks one anyway"),
    "mb_host_set_win_text_tuning": ("as-is", "the text's setting, no window needed"),
    "mb_host_layer_import": ("as-is", "embed-only; embed_import_ready() is false before embedded host init, returning 0 without touching a window"),
    "mb_host_set_outside": ("as-is", "stores outside_cb; embed_sync_timer(0) returns early when !embed_mode || !embed_msg_hwnd"),
    "mb_host_glyph_put": ("as-is", "a glyph refused asks a frame (request_frame), as the run asks one anyway"),
    "mb_host_glyph": ("as-is", "a glyph measure failure asks a frame (put_refused -> request_frame), as the run asks one anyway"),
    "mb_host_view_read_answer": ("as-is", "a site's answer: none asked before its web view is made"),
    "mb_host_window_corner": ("as-is", "its corner as it will be shown"),
    "mb_host_window_corner_at": ("as-is", "its corner as it will be shown"),
    "mb_host_display_corner_at": ("as-is", "its corner as it will be shown"),
    "mb_host_ime_field_session": ("as-is", "no composition to let go"),
    "mb_host_ime_let_go": ("as-is", "no composition to let go"),
    "mb_host_window_drag": ("as-is", "follows a press in the window: none before it"),
    "mb_host_start_file_drag": ("as-is", "follows a press in the window: none before it"),
    "mb_host_pointer_lock": ("as-is", "locks the window in front only: as for one not in front"),
    "mb_host_passkeys_get": ("as-is", "anchored to the window in front where the app's is not there"),
    "mb_host_clip_read": ("as-is", "the clipboard read with no owner, as it may be"),
    "mb_host_drive": ("as-is", "the runner's; its resize (8) refused"),
    "mb_host_run": ("as-is", "makes and shows it"),
    "mb_host_display_capture_at_cursor": ("refuse", "drawn by the first window's renderer"),
    "mb_host_screen_work_area_at_cursor": ("as-is", "the monitor under the cursor"),
    "mb_host_screen_full_bounds_at_cursor": ("as-is", "the monitor under the cursor"),
    # refused, said on stderr, the entry's own failure returned (first_refused)
    "mb_host_clipboard_set": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_set_result": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_set_html": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_set_html_result": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_secret": ("refuse", "the clipboard's owner, its timer"),
    "mb_host_clipboard_secret_result": ("refuse", "the clipboard's owner, its timer"),
    "mb_host_clipboard_secret_off": ("as-is", "a secret put since: none before the window"),
    "mb_host_clipboard_image": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_image_result": ("refuse", "the clipboard's owner"),
    "mb_host_clipboard_files_publish": ("refuse", "the clipboard's owner"),
    "mb_host_clip_set": ("refuse", "the clipboard's owner"),
    "mb_host_display_capture_stream_supported": ("refuse", "its renderer (first_refused before the first window)"),
    "mb_host_display_capture_stream_start": ("refuse", "the source window and its renderer"),
    "mb_host_display_capture": ("refuse", "the monitor it is on"),
    "mb_host_screen_work_area": ("refuse", "the monitor it is on"),
    "mb_host_screen_full_bounds": ("refuse", "the monitor it is on"),
    "mb_host_set_window_backdrop_rect": ("refuse", "its clipped backdrop rect (a non-empty one; a clear still true)"),
}

# (what reaches the first window: its handle, any window slot's handle (an entry given `wid` reaches the first with 0),
# the handle asked of the host, the slot in place's)
FIRST = re.compile(r"(?<![\w>.])hwnd(?!\w)|\bwin_slots\[[^\]]*\]\.h\b|&\s*win_slots\s*\[|\bmb_app_hwnd(_now|_of)?\s*\("
                   r"|\bws->h\b")
# (a slot taken by its address, `WinSlot *s = &win_slots[wid]; s->h`: reaches the window as the slot's handle does)
# (a function's head, its return type, name and parameters over as many lines as it takes)
HEAD = re.compile(r'^(?:extern\s+"[^"\n]*"\s+)?(?:(?:static|inline|__attribute__\(\([^)]*\)\))\s+)*[A-Za-z_][\w\s\*]*?'
                  r'\b([A-Za-z_]\w*)\s*\(([^;{}()]*(?:\([^()]*\)[^;{}()]*)*)\)\s*(?:const\s*)?\{', re.M)
KEYWORDS = ("if", "for", "while", "switch", "return", "sizeof", "else", "do")


def blank_literals(s):
    """The source with its comments, strings and characters blanked (their length and lines kept): a brace or a name
    in them is not code."""
    out, i, n = [], 0, len(s)
    while i < n:
        c = s[i]
        if s.startswith("//", i):
            j = s.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in s[i:j]))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and s[j] != c and s[j] != "\n":
                j += 2 if s[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + (c if j - i >= 2 else ""))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def functions(paths=None):
    """Every function defined in the Windows host's files, by (file, name): a static one of one file never taken for
    another's of the same name."""
    funcs = {}
    if paths is None:
        paths = [f for f in sorted(glob.glob(os.path.join(NATIVE, "win_*.*")))
                 if f.endswith((".c", ".h", ".cpp")) and not f.endswith("win_render.cpp")]
        # (win_render.cpp's windows are the targets it is given)
    for f in paths:
        s = blank_literals(open(f, encoding="utf-8", errors="replace").read())
        rel = os.path.relpath(f, ROOT)
        for m in HEAD.finditer(s):
            name = m.group(1)
            if name in KEYWORDS:
                continue
            i, depth = m.end(), 1
            while i < len(s) and depth:
                depth += {"{": 1, "}": -1}.get(s[i], 0)
                i += 1
            body = s[m.end():i]
            # (a window given to it, or one of its own by that name: not the first)
            if re.search(r"\bhwnd\b", m.group(2)) or re.search(r"\bHWND\s+hwnd\b", body):
                body = re.sub(r"(?<![\w>.])hwnd(?!\w)", "", body)
            key = (rel, name)
            if key not in funcs:
                funcs[key] = (rel, s.count("\n", 0, m.start()) + 1, body)
    return funcs


def units(rels):
    """For each file, the files compiled as one with it: a source and what it includes, a header with every source that
    includes it (and what those include)."""
    names = {os.path.basename(r): r for r in rels}
    includes = {}
    for r in rels:
        s = open(os.path.join(ROOT, r), encoding="utf-8", errors="replace").read()
        includes[r] = {names[n] for n in re.findall(r'^\s*#\s*include\s+"(?:[^"\n]*/)?([^"/\n]+)"', s, re.M) if n in names}
    out = {r: {r} for r in rels}
    for r in rels:
        if r.endswith(".h"):
            continue
        unit, todo = {r}, [r]
        while todo:
            for i in includes[todo.pop()] - unit:
                unit.add(i)
                todo.append(i)
        for i in unit:
            out[i] |= unit
    return out


def resolve(funcs):
    """Each function's callees: a name called resolved to its own file's function of that name where there is one, else
    to those of the files compiled as one with it, else to every function of that name."""
    unit = units({rel for rel, _ in funcs})
    by_name = {}
    for key in funcs:
        by_name.setdefault(key[1], []).append(key)
    calls = {}
    for key, (rel, _, body) in funcs.items():
        out = set()
        for c in set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", body)):
            keys = by_name.get(c, [])
            same = [k for k in keys if k[0] == rel]
            near = [k for k in keys if k[0] in unit[rel]]
            for k in (same or near or keys):
                if k != key:
                    out.add(k)
        calls[key] = out
    return calls


def reach(calls, seeds):
    callers = {}
    for k, cs in calls.items():
        for c in cs:
            callers.setdefault(c, set()).add(k)
    seen, todo = set(seeds), list(seeds)
    while todo:
        for c in callers.get(todo.pop(), ()):
            if c not in seen:
                seen.add(c)
                todo.append(c)
    return seen


def scan(paths=None):
    funcs = functions(paths)
    calls = resolve(funcs)
    direct = [k for k, (_, _, b) in funcs.items() if FIRST.search(b)]
    touching = reach(calls, direct)
    refusing = reach(calls, [k for k in funcs if k[1] == "first_refused"])
    entries = {}
    for k in funcs:
        if k[1].startswith("mb_host_") and k in touching:
            entries[k[1]] = (funcs[k][0], funcs[k][1], k in refusing)
    return entries


def self_test():
    """The ways an entry could reach the first window unseen, each seen (a function pointer's or a thread's call is
    not: said in the header)."""
    import tempfile
    cases = {
        "slot by its address": "void mb_host_alias(int wid) {\n  WinSlot *s = &win_slots[wid];\n  (void)s->h;\n}\n",
        "a brace in a string": "void mb_host_braced(void) {\n  log_line(\"}\");\n  if (hwnd) return;\n}\n",
        "slot by id": "void mb_host_by_id(int wid) {\n  if (!win_slots[wid].h) return;\n}\n",
        "head over lines": "static int\nmb_host_wrapped(int a,\n    int b) {\n  return hwnd != 0;\n}\n",
        "asked of the host": "void mb_host_asked(void) {\n  void *h = mb_app_hwnd_of(0);\n  (void)h;\n}\n",
        "a static of its own": "static int helper(void) { return 0; }\nvoid mb_host_own(void) { helper(); }\n",
    }
    other = "static int helper(void) { return hwnd != 0; }\nstatic int shared(void) { return hwnd != 0; }\n"
    # (a source with two headers: one calls the other's function, no other source's of that name, and what it reaches)
    split = {"win_c.c": '#include "win_c1.h"\n#include "win_c2.h"\nstatic void main_c(void) { }\n',
             "win_c1.h": "static int shared(void) { return 0; }\nstatic int shows(void) { return hwnd != 0; }\n",
             "win_c2.h": "void mb_host_apart(void) { shared(); }\nvoid mb_host_across(void) { shows(); }\n"}
    with tempfile.TemporaryDirectory() as d:
        a = os.path.join(d, "win_a.c")
        b = os.path.join(d, "win_b.c")
        with open(a, "w") as f:
            f.write("".join(cases.values()))
        with open(b, "w") as f:
            f.write(other)
        for n, text in split.items():
            with open(os.path.join(d, n), "w") as f:
                f.write(text)
        found = scan([a, b] + [os.path.join(d, n) for n in split])
    want = ("mb_host_by_id", "mb_host_wrapped", "mb_host_asked", "mb_host_alias", "mb_host_braced",
            "mb_host_across")
    ok = all(n in found for n in want) and "mb_host_own" not in found and "mb_host_apart" not in found
    print("self-test: " + ("ok" if ok else "FAILED: " + ", ".join(sorted(found))), file=sys.stderr)
    return 0 if ok else 1


def main():
    if "--self-test" in sys.argv:
        return self_test()
    found = scan()
    entries = sorted(found)
    faults = []
    for n in entries:
        if n not in TABLE:
            faults.append(f"{found[n][0]}:{found[n][1]}: {n} touches the first window and is not classed "
                          "(scripts/check-first-window-entries.py TABLE: as-is, held or refuse)")
    for n, (kind, _) in TABLE.items():
        if kind not in KINDS:
            faults.append(f"{n}: kind {kind!r} is none of {sorted(KINDS)}")
        if n not in found:
            faults.append(f"{n}: classed but no longer a Windows host entry touching the first window")
        elif kind == "refuse" and not found[n][2]:
            faults.append(f"{n}: classed refuse but never reaches first_refused")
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
