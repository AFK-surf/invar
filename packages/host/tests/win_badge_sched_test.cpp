// Portable unit tests for packages/host/native/win_badge_sched.h,
// packages/host/native/win_notify_activator.h, and packages/host/native/win_notify_queue.h.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "win_badge_sched.h"
#include "win_notify_activator.h"
#include "win_notify_queue.h"

static int failed = 0;
#define CHECK(c)                                                        \
  do {                                                                  \
    if (!(c)) {                                                         \
      std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);       \
      failed = 1;                                                       \
    }                                                                   \
  } while (0)

struct FakeBadgeOps {
  using IconHandle = int;
  int next_icon = 1;
  int fail_remaining = 0;
  int set_calls = 0;
  int reset_calls = 0;
  int last_n = -1;
  bool last_had_icon = false;
  std::vector<int> destroyed;
  std::function<void()> on_set_overlay;

  bool is_window(uintptr_t hwnd) { return hwnd != 0; }
  IconHandle render_icon(int n, int px) {
    (void)n;
    (void)px;
    return next_icon++;
  }
  void destroy_icon(IconHandle icon) { destroyed.push_back(icon); }
  bool set_overlay(uintptr_t hwnd, IconHandle icon, const wchar_t *desc) {
    (void)hwnd;
    (void)desc;
    set_calls++;
    if (on_set_overlay) {
      auto cb = on_set_overlay;
      on_set_overlay = nullptr;
      cb();
    }
    if (fail_remaining > 0) {
      fail_remaining--;
      return false;
    }
    last_had_icon = (icon != 0);
    last_n = desc ? 1 : 0;
    return true;
  }
  void reset_taskbar() { reset_calls++; }
};

static void test_transient_failure_retry_and_clear(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x1001;

  // 1. Set badge n=5, fail once transiently -> backoff 50ms -> retry succeeds.
  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 1;
  uint32_t wait1 = sched.drain(ops, 1000);
  CHECK(wait1 == 50);
  CHECK(ops.set_calls == 1);
  CHECK(ops.reset_calls == 1);

  // Before deadline (1020ms): no call yet, remaining 30ms.
  uint32_t wait2 = sched.drain(ops, 1020);
  CHECK(wait2 == 30);
  CHECK(ops.set_calls == 1);

  // At deadline (1050ms): retries and succeeds, no further wait.
  uint32_t wait3 = sched.drain(ops, 1050);
  CHECK(wait3 == UINT32_MAX);
  CHECK(ops.set_calls == 2);
  CHECK(ops.last_had_icon == true);

  // 2. Clear badge n=0, fail once transiently -> backoff 50ms -> retry clears overlay.
  CHECK(sched.on_set_badge(h, 0, 0));
  ops.fail_remaining = 1;
  uint32_t cwait1 = sched.drain(ops, 2000);
  CHECK(cwait1 == 50);
  CHECK(ops.set_calls == 3);
  CHECK(ops.reset_calls == 2);

  uint32_t cwait2 = sched.drain(ops, 2050);
  CHECK(cwait2 == UINT32_MAX);
  CHECK(ops.set_calls == 4);
  CHECK(ops.last_had_icon == false);
  CHECK(ops.last_n == 0);
}

static void test_persistent_failure_bounded_stop(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x2002;

  CHECK(sched.on_taskbar_ready(h, 3, 16));
  ops.fail_remaining = 100;  // Always fail.

  const uint32_t expected_waits[5] = {50, 100, 200, 400, 800};
  uint64_t now = 10000;
  for (int i = 0; i < 5; i++) {
    uint32_t w = sched.drain(ops, now);
    CHECK(w == expected_waits[i]);
    now += w;
  }
  // 6th attempt (initial + 5 retries) fails and stops retrying (returns UINT32_MAX).
  uint32_t final_w = sched.drain(ops, now);
  CHECK(final_w == UINT32_MAX);
  CHECK(ops.set_calls == 6);
  CHECK(ops.reset_calls == 6);

  // Subsequent drain does nothing (no infinite loop).
  CHECK(sched.drain(ops, now + 10000) == UINT32_MAX);
  CHECK(ops.set_calls == 6);
}

static void test_duplicate_set_badge_preserves_backoff(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x3003;

  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 100;

  // Initial attempt at t=0 fails -> 50ms backoff.
  CHECK(sched.drain(ops, 0) == 50);
  CHECK(ops.set_calls == 1);

  // Repeated identical on_set_badge(h, 5, 16) every 10ms over 100ms must not bypass backoff:
  // only t=50 fires a retry (total 2 calls in [0, 100]).
  for (uint64_t t = 10; t <= 100; t += 10) {
    CHECK(!sched.on_set_badge(h, 5, 16));
    sched.drain(ops, t);
  }
  CHECK(ops.set_calls == 2);

  // Exhaust remaining retries (t=150, 350, 750, 1550 -> 4 more calls, total 6).
  uint64_t now = 150;
  for (;;) {
    uint32_t w = sched.drain(ops, now);
    if (w == UINT32_MAX) break;
    now += w;
  }
  CHECK(ops.set_calls == 6);

  // After kMaxRetries exhausted, repeated identical on_set_badge(h, 5, 16) triggers 0 extra attempts.
  for (int i = 0; i < 5; i++) {
    CHECK(!sched.on_set_badge(h, 5, 16));
    CHECK(sched.drain(ops, now + 10000 + (uint64_t)i * 10) == UINT32_MAX);
  }
  CHECK(ops.set_calls == 6);

  // Changing badge count to 6 resets retries and succeeds once Shell recovers.
  ops.fail_remaining = 0;
  CHECK(sched.on_set_badge(h, 6, 16));
  CHECK(sched.drain(ops, now + 20000) == UINT32_MAX);
  CHECK(ops.set_calls == 7);
  CHECK(ops.last_had_icon == true);

  // Taskbar rebuild also resets retries cleanly.
  ops.fail_remaining = 1;
  CHECK(sched.on_taskbar_ready(h, 6, 16));
  CHECK(sched.drain(ops, now + 30000) == 50);
  CHECK(sched.drain(ops, now + 30050) == UINT32_MAX);
  CHECK(ops.set_calls == 9);
}

static void test_in_flight_duplicate_and_distinct_set_badge(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x4004;

  // 1. Inject 10 identical on_set_badge(h, 5, 16) calls while set_overlay is in-flight and about to fail:
  //    must NOT re-enqueue or bypass backoff (only 1 set_overlay call, returns 50ms backoff).
  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 1;
  ops.on_set_overlay = [&]() {
    for (int i = 0; i < 10; i++) {
      CHECK(!sched.on_set_badge(h, 5, 16));
    }
  };
  CHECK(sched.drain(ops, 0) == 50);
  CHECK(ops.set_calls == 1);

  // Retry at t=50 succeeds.
  CHECK(sched.drain(ops, 50) == UINT32_MAX);
  CHECK(ops.set_calls == 2);

  // 2. Inject a DISTINCT on_set_badge(h, 6, 16) while set_overlay(h, 7, 16) is in-flight:
  //    must enqueue and immediately follow up with the new badge value.
  CHECK(sched.on_set_badge(h, 7, 16));
  ops.fail_remaining = 0;
  ops.on_set_overlay = [&]() { CHECK(sched.on_set_badge(h, 6, 16)); };
  CHECK(sched.drain(ops, 100) == UINT32_MAX);
  CHECK(ops.set_calls == 4);
  CHECK(ops.last_had_icon == true);
}

static bool is_lower_hex(wchar_t c) {
  return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
}

static void test_toast_clsid_deterministic_uuid_v5(void) {
  mb::ToastGuid g1 = mb::clsid_for_aumid(L"com.example.demo.app");
  mb::ToastGuid g2 = mb::clsid_for_aumid(L"com.example.demo.app");
  mb::ToastGuid g3 = mb::clsid_for_aumid(L"com.example.other.app");
  mb::ToastGuid g_utf8 = mb::clsid_for_aumid_utf8("com.example.demo.app");

  CHECK(g1 == g2);
  CHECK(g1 == g_utf8);
  CHECK(g1 != g3);

  // RFC 4122 UUID v5 version (5) and variant (10xx).
  CHECK(((g1.data3 >> 12) & 0xFu) == 5u);
  CHECK((g1.data4[0] & 0xC0u) == 0x80u);
  CHECK(((g3.data3 >> 12) & 0xFu) == 5u);
  CHECK((g3.data4[0] & 0xC0u) == 0x80u);

  std::wstring s1 = mb::format_toast_guid(g1);
  CHECK(s1.size() == 38);
  CHECK(s1[0] == L'{');
  CHECK(s1[9] == L'-');
  CHECK(s1[14] == L'-');
  CHECK(s1[15] == L'5');
  CHECK(s1[19] == L'-');
  CHECK(s1[20] == L'8' || s1[20] == L'9' || s1[20] == L'a' || s1[20] == L'b');
  CHECK(s1[24] == L'-');
  CHECK(s1[37] == L'}');
  for (size_t i = 1; i < 37; ++i) {
    if (i == 9 || i == 14 || i == 19 || i == 24) continue;
    CHECK(is_lower_hex(s1[i]));
  }

  // Unicode AUMID matches UTF-8 counterpart deterministically.
  mb::ToastGuid gu1 = mb::clsid_for_aumid(L"com.example.\u4e2d\u6587");
  mb::ToastGuid gu2 = mb::clsid_for_aumid_utf8("com.example.\xE4\xB8\xAD\xE6\x96\x87");
  CHECK(gu1 == gu2);
}

static void test_toast_launch_encode_decode_and_xml(void) {
  const uint64_t pid_tok = 0x123456789abcdef0ull;
  const uint64_t seq = 42ull;
  const std::wstring tag = L"room/42;a=b&<\"'>\u4e2d\u6587";

  // Construct a Unicode emoji string portably across 2-byte and 4-byte wchar_t.
  std::wstring opens_uni = L"app://chat/42?title=\u4f60\u597d&x=<1>&q=\"hi\"'&%20;";
  mb::detail::append_wide_cp(opens_uni, 0x1F680u);  // rocket emoji

  std::wstring encoded = mb::encode_toast_launch(pid_tok, seq, tag, opens_uni);
  CHECK(encoded.size() <= mb::kMaxToastLaunchChars);
  // Encoded launch must be pure safe ASCII (zero XML specials or control chars).
  for (size_t i = 0; i < encoded.size(); ++i) {
    wchar_t c = encoded[i];
    CHECK(c >= 0x21 && c <= 0x7E);
    CHECK(c != L'&' && c != L'<' && c != L'>' && c != L'"' && c != L'\'');
  }

  std::wstring out_tag, out_opens;
  uint64_t out_pid = 0, out_seq = 0;
  CHECK(mb::parse_toast_launch(encoded, out_tag, out_opens, out_pid, out_seq));
  CHECK(out_pid == pid_tok);
  CHECK(out_seq == seq);
  CHECK(out_tag == tag);
  CHECK(out_opens == opens_uni);

  // Empty opens and empty tag round-trip cleanly.
  std::wstring enc_empty = mb::encode_toast_launch(pid_tok, 7, L"", L"");
  CHECK(mb::parse_toast_launch(enc_empty, out_tag, out_opens, out_pid, out_seq));
  CHECK(out_pid == pid_tok);
  CHECK(out_seq == 7);
  CHECK(out_tag.empty());
  CHECK(out_opens.empty());

  // Normal opens + oversized tag: opens is preserved 100% intact, total <= 2048.
  std::wstring huge_tag(3000, L'T');
  std::wstring enc_huge_tag = mb::encode_toast_launch(pid_tok, 8, huge_tag, L"open://keep-me");
  CHECK(enc_huge_tag.size() <= mb::kMaxToastLaunchChars);
  CHECK(mb::parse_toast_launch(enc_huge_tag, out_tag, out_opens, out_pid, out_seq));
  CHECK(out_opens == L"open://keep-me");
  CHECK(out_tag.size() < huge_tag.size());
  CHECK(!out_tag.empty());

  // Oversized Unicode opens (> 2048 encoded): truncated cleanly on scalar boundary, still decodable and <= 2048.
  std::wstring huge_opens;
  for (int i = 0; i < 600; ++i) {
    huge_opens.push_back(L'\u4e2d');
    mb::detail::append_wide_cp(huge_opens, 0x1F680u);
  }
  std::wstring enc_huge_opens = mb::encode_toast_launch(pid_tok, 9, L"t", huge_opens);
  CHECK(enc_huge_opens.size() <= mb::kMaxToastLaunchChars);
  CHECK(mb::parse_toast_launch(enc_huge_opens, out_tag, out_opens, out_pid, out_seq));
  CHECK(out_pid == pid_tok);
  CHECK(out_seq == 9);
  CHECK(!out_opens.empty());
  CHECK(out_opens.size() < huge_opens.size());
  // Every decoded prefix character must match the original (no mojibake or split percent-escape).
  CHECK(huge_opens.compare(0, out_opens.size(), out_opens) == 0);

  // Empty and bare/legacy invokedArgs fallback.
  CHECK(mb::parse_toast_launch(L"", out_tag, out_opens, out_pid, out_seq));
  CHECK(out_tag.empty() && out_opens.empty() && out_pid == 0 && out_seq == 0);

  CHECK(mb::parse_toast_launch(L"legacy://room/99", out_tag, out_opens, out_pid, out_seq));
  CHECK(out_tag.empty());
  CHECK(out_opens == L"legacy://room/99");
  CHECK(out_pid == 0 && out_seq == 0);

  const auto normal = mb::build_toast_xml(L"A", L"B", encoded, false);
  CHECK(normal == mb::build_toast_xml(L"A", L"B", encoded));
  CHECK(normal.find(L"<audio") == std::wstring::npos);
  CHECK(mb::build_toast_xml(L"A", L"B", encoded, true) ==
        normal.substr(0, normal.size() - 8) + L"<audio silent=\"true\"/></toast>");

  // XML builder escapes title, body, and launch attribute safely.
  std::wstring xml = mb::build_toast_xml(L"A&B <1>", L"\"Hi\" 'there'\x01\n", encoded);
  CHECK(xml.find(L"<toast launch=\"" + encoded + L"\">") == 0);
  CHECK(xml.find(L"<text>A&amp;B &lt;1&gt;</text>") != std::wstring::npos);
  CHECK(xml.find(L"<text>&quot;Hi&quot; &apos;there&apos;\n</text>") != std::wstring::npos);
  CHECK(xml.find(L'\x01') == std::wstring::npos);
}

static void test_toast_activation_dedup(void) {
  const uint64_t cur_pid = 0x100000001ull;
  const uint64_t old_pid = 0x200000002ull;
  mb::ToastActivationDedup dedup(cur_pid, 4);

  // Same (pid_token, seq) deduplicated; distinct seq passes.
  CHECK(dedup.should_dispatch(cur_pid, 1));
  CHECK(!dedup.should_dispatch(cur_pid, 1));
  CHECK(dedup.should_dispatch(cur_pid, 2));
  CHECK(!dedup.should_dispatch(cur_pid, 2));

  // Cross-restart residual Action Center notification (different pid_token) ALWAYS passes.
  CHECK(dedup.should_dispatch(old_pid, 1));
  CHECK(dedup.should_dispatch(old_pid, 1));

  // Legacy / empty invokedArgs (pid_token == 0 or seq == 0) ALWAYS passes.
  CHECK(dedup.should_dispatch(0, 0));
  CHECK(dedup.should_dispatch(0, 0));
  CHECK(dedup.should_dispatch(cur_pid, 0));
  CHECK(dedup.should_dispatch(cur_pid, 0));

  // Bounded capacity eviction (capacity 4: inserting 3,4,5 evicts 1).
  CHECK(dedup.should_dispatch(cur_pid, 3));
  CHECK(dedup.should_dispatch(cur_pid, 4));
  CHECK(dedup.should_dispatch(cur_pid, 5));
  CHECK(!dedup.should_dispatch(cur_pid, 5));
  CHECK(dedup.should_dispatch(cur_pid, 1));
}

struct FakeNoticeOps {
  using ToastHandle = int;
  using Token = int;

  bool com_activator_ready = true;
  int next_toast = 1;
  int next_token = 100;
  std::vector<bool> silent_flags;
  int show_calls = 0;
  int revoke_calls = 0;
  int remove_history_calls = 0;
  int wake_calls = 0;
  std::wstring last_removed_tag;

  bool ensure_ready() { return true; }
  int32_t query_setting() { return 1; }
  bool show_toast(const std::wstring &tag, const std::wstring &title, const std::wstring &body,
                  const std::wstring &opens, bool silent, ToastHandle &out_toast, Token &out_token, bool &out_subscribed) {
    (void)tag;
    (void)title;
    (void)body;
    (void)opens;
    silent_flags.push_back(silent);
    show_calls++;
    out_toast = next_toast++;
    if (com_activator_ready) {
      out_token = 0;
      out_subscribed = false;
    } else {
      out_token = next_token++;
      out_subscribed = true;
    }
    return true;
  }
  void revoke_activated(ToastHandle &toast, Token token) {
    (void)toast;
    (void)token;
    revoke_calls++;
  }
  void remove_history(const std::wstring &tag) {
    remove_history_calls++;
    last_removed_tag = tag;
  }
  void wake() { wake_calls++; }
};

static void test_notice_queue_com_activator_and_fallback(void) {
  // 1. With COM CustomActivator ready: repeated same-tag shows NEVER revoke prior activation handlers;
  //    cancel still clears Action Center history.
  {
    mb::WinNoticeQueue<FakeNoticeOps> q(5);
    FakeNoticeOps ops;
    ops.com_activator_ready = true;

    q.enqueue_show(L"conv-1", L"Msg 1", L"Hello", L"open/1");
    q.enqueue_show(L"conv-1", L"Msg 2", L"World", L"open/2", true);
    q.drain(ops);
    CHECK(ops.silent_flags == std::vector<bool>({false, true}));
    CHECK(ops.show_calls == 2);
    CHECK(ops.revoke_calls == 0);
    CHECK(q.active_count_for_test() == 1);

    q.enqueue_cancel(L"conv-1");
    q.drain(ops);
    CHECK(ops.revoke_calls == 0);
    CHECK(ops.remove_history_calls == 1);
    CHECK(ops.last_removed_tag == L"conv-1");
    CHECK(q.active_count_for_test() == 0);
  }

  // 2. Fallback mode (com_activator_ready == false): repeated same-tag show revokes prior add_Activated token.
  {
    mb::WinNoticeQueue<FakeNoticeOps> q(5);
    FakeNoticeOps ops;
    ops.com_activator_ready = false;

    q.enqueue_show(L"conv-1", L"Msg 1", L"Hello", L"open/1");
    q.enqueue_show(L"conv-1", L"Msg 2", L"World", L"open/2");
    q.drain(ops);
    CHECK(ops.show_calls == 2);
    CHECK(ops.revoke_calls == 1);
    CHECK(q.active_count_for_test() == 1);

    q.enqueue_cancel(L"conv-1");
    q.drain(ops);
    CHECK(ops.revoke_calls == 2);
    CHECK(ops.remove_history_calls == 1);
  }
}

static void test_local_server_command_quoting(void) {
  CHECK(mb::build_local_server_command(L"").empty());
  CHECK(mb::build_local_server_command(L"\"\"").empty());
  CHECK(mb::build_local_server_command(L"C:\\Program Files\\Demo App\\demo.exe") ==
        L"\"C:\\Program Files\\Demo App\\demo.exe\" --mb-toast-activated");
  CHECK(mb::build_local_server_command(L"\"C:\\Demo\\demo.exe\"") ==
        L"\"C:\\Demo\\demo.exe\" --mb-toast-activated");
  CHECK(mb::build_local_server_command(L"C:\\Trailing\\Slash\\") ==
        L"\"C:\\Trailing\\Slash\\\\\" --mb-toast-activated");
  CHECK(mb::build_local_server_command(L"C:\\A\"B\\demo.exe", L"-Embedding") ==
        L"\"C:\\A\\\"B\\demo.exe\" -Embedding");
  CHECK(mb::build_local_server_command(L"C:\\Demo\\demo.exe", L"") == L"\"C:\\Demo\\demo.exe\"");
}

int main(void) {
  test_transient_failure_retry_and_clear();
  test_persistent_failure_bounded_stop();
  test_duplicate_set_badge_preserves_backoff();
  test_in_flight_duplicate_and_distinct_set_badge();
  test_toast_clsid_deterministic_uuid_v5();
  test_toast_launch_encode_decode_and_xml();
  test_toast_activation_dedup();
  test_notice_queue_com_activator_and_fallback();
  test_local_server_command_quoting();
  if (failed) return 1;
  std::printf("win_badge_sched: ok\n");
  return 0;
}
