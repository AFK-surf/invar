// A site's requests answered by the app, and its state (win_web.h).
#pragma once

// ---- a site's API ----

extern "C" moonbit_string_t mb_host_view_site_next(int32_t vid) {
  View *v = find(vid);
  if (!v || v->kind < 2 || v->said.empty()) return moonbit_make_string_raw(0);
  std::wstring e = v->said.front();
  v->said.pop_front();
  return mstr(e);
}

extern "C" moonbit_bytes_t mb_host_view_site_body(int32_t vid, int32_t req) {
  View *v = find(vid);
  Req *q = NULL;
  if (v) {
    auto it = v->reqs.find(req);
    if (it != v->reqs.end()) q = it->second;
  }
  size_t n = q ? q->body.size() : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, q->body.data(), n);
  return out;
}

static Req *req_of(int32_t vid, int32_t req) {
  View *v = find(vid);
  if (!v) return NULL;
  auto it = v->reqs.find(req);
  return it == v->reqs.end() ? NULL : it->second;
}

extern "C" void mb_host_view_site_head(int32_t vid, int32_t req, int32_t status, moonbit_string_t headers) {
  Req *q = req_of(vid, req);
  if (!q || q->headed) return;
  q->headed = true;
  // a redirect or a status WebView2 does not take: as Android's, 200
  q->status = status >= 200 && status <= 599 && (status < 300 || status > 399) ? status : 200;
  q->headers.clear();
  for (auto &h : jpairs(wstr(headers))) {
    if (!q->headers.empty()) q->headers += L"\r\n";
    q->headers += h.first + L": " + h.second;
  }
}

extern "C" void mb_host_view_site_chunk(int32_t vid, int32_t req, moonbit_bytes_t data) {
  Req *q = req_of(vid, req);
  if (!q || !q->headed) return;
  int32_t n = Moonbit_array_length(data);
  q->data.insert(q->data.end(), data, data + n);
}

extern "C" void mb_host_view_site_end(int32_t vid, int32_t req, moonbit_string_t error) {
  View *v = find(vid);
  Req *q = req_of(vid, req);
  if (!v || !q) return;
  v->reqs.erase(req);
  finish(v, q, wstr(error));
  if (v->reqs.empty()) maybe_suspend(v);
}

extern "C" moonbit_string_t mb_host_view_site_state(int32_t vid) {
  View *v = find(vid);
  if (!v || (v->kind != 3 && v->kind != 5)) return moonbit_make_string_raw(0);
  std::wstring path = v->kind == 5 ? v->committed_url : v->start, title;
  BOOL back = FALSE, fwd = FALSE;
  if (v->web) {
    LPWSTR uri = NULL, t = NULL;
    if (v->kind == 3 && SUCCEEDED(v->web->get_Source(&uri)) && uri && *uri) {
      std::wstring p = path_of(uri, kSite);
      path = p.empty() ? std::wstring(uri) : p;
    }
    if (SUCCEEDED(v->web->get_DocumentTitle(&t)) && t) title = t;
    CoTaskMemFree(uri);
    CoTaskMemFree(t);
    v->web->get_CanGoBack(&back);
    v->web->get_CanGoForward(&fwd);
  }
  std::wstring e = L"{\"path\":";
  jstr(e, path.c_str());
  e += L",\"back\":";
  e += back ? L"true" : L"false";
  e += L",\"forward\":";
  e += fwd ? L"true" : L"false";
  e += L",\"loading\":";
  e += v->loading ? L"true" : L"false";
  e += L",\"title\":";
  jstr(e, title.c_str());
  if (v->kind == 5) {
    e += L",\"icon\":";
    jstr(e, v->icon.c_str());
    e += L",\"error\":";
    jstr(e, v->error.c_str());
    e += L",\"error_kind\":";
    jstr(e, browser_error_kind_name(v->error_kind));
    e += L",\"error_url\":";
    jstr(e, v->error_url.c_str());
    // (in 0..1, none that is no number, in ten-thousandths: written as JSON has it whatever the locale's decimal
    // point)
    double pr = v->loading ? v->progress : 1.0;
    pr = !(pr >= 0.0) ? 0.0 : pr > 1.0 ? 1.0 : pr;
    int q = (int)(pr * 10000 + 0.5);
    wchar_t p[40];
    swprintf(p, 40, L",\"progress\":%d.%04d", q / 10000, q % 10000);
    e += p;
  }
  e += L'}';
  return mstr(e);
}

extern "C" void mb_host_view_site_load(int32_t vid, moonbit_string_t path) {
  View *v = find(vid);
  if (v && v->kind == 5) {
    // (a browser that failed (no web view made, its browser's process gone) stays so, its error kept, till it is
    // closed: nothing would load in it)
    if (v->failed) return;
    // (an http(s) address only, as the app checked: refused here too)
    std::wstring u = wstr(path);
    if (!browser_addr_ok(u)) {
      vlog("view %d: browser refused a load", vid);
      return;
    }
    set_browser_error(v, L"", 0);
    // (none made yet, or its first page held for its document-start scripts: asked for as its first)
    if (!v->web || !v->gate.fired || v->iso_attaching) {
      v->start = u;
      // (its browser still waits for what the last one left, past its limit: said as before)
      if (kept_late(v)) kept_say_late(v);
      return;
    }
    resume_view(v);
    // A script given immediately after load belongs to the next document, even before
    // NavigationStarting arrives. The old world's last message cannot let it run.
    if (wants_isolated(v)) {
      v->iso_load_asked = true;
      iso_begin_nav(v, 0);
    }
    if (FAILED(v->web->Navigate(u.c_str())) && wants_isolated(v)) iso_restore_staying_doc(v);
    return;
  }
  // (a site that failed (its web view let go of, or none made) loads nothing)
  if (!v || v->kind != 3 || v->failed) return;
  std::wstring p = wstr(path);
  if (p.empty()) p = L"/";
  if (!v->web) {
    v->start = p;
    return;
  }
  resume_view(v);
  std::wstring url = std::wstring(kSite) + p;
  v->web->Navigate(url.c_str());
}
