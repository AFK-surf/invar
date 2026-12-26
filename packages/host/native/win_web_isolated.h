// A browser's app scripts in a world of their own. Included by win_web.h. Everything here is
// per web view, including the DevTools session. Neither the page's WebMessageReceived nor a
// subframe can make the app's world ready.
#pragma once

static void forget_isolated(View *v) {
  v->iso_context = 0;
  v->iso_unique.clear();
  v->iso_there = false;
}

// Its page's process gone, or the browser's own error page on screen: no document of its own there.
static void iso_none(View *v) {
  forget_isolated(v);
  v->iso_asked = 0;
  v->iso_ask++;
  v->iso_load = View::IsoLoading;
  v->iso_sent.reset();
  v->iso_leaving_context = 0;
  v->iso_leaving_origin.clear();
}

// A navigation started: the document on screen is the one it leaves.
static void iso_starts(View *v, UINT64 nav) {
  if (!wants_isolated(v)) return;
  v->iso_nav = nav;
  v->iso_load = View::IsoStarted;
  if (v->iso_context) {
    v->iso_leaving_context = v->iso_context;
    v->iso_leaving_origin = v->iso_origin;
  }
}

// One is over: the document it loaded, or the one it came to nothing on, takes what waits.
static void iso_ends(View *v, UINT64 nav) {
  if (!wants_isolated(v) || (v->iso_nav && nav != v->iso_nav)) return;
  v->iso_load = View::IsoOver;
  if (!v->iso_unique.empty()) v->iso_there = true;
}

// `js` evaluated in the world on screen, by its unique id: the number a binding call gives us can name a different world
// after a renderer change. `then`: 1 as it ran, 0 refused, -1 its world gone before it could, -2 the page's process left
// with it (nobody says whether it ran). Never use ExecuteScript.
static void iso_evaluate(View *v, const std::wstring &js, std::function<void(View *, int)> then) {
  std::string world = v->iso_unique;
  std::wstring args = L"{\"uniqueContextId\":";
  jstr(args, uri_wide(world).c_str());
  args += L",\"expression\":";
  jstr(args, js.c_str());
  args += L"}";
  int vid = v->vid;
  HRESULT hr = v->web->CallDevToolsProtocolMethod(
      L"Runtime.evaluate", args.c_str(),
      Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [vid, world, then](HRESULT r, LPCWSTR result) -> HRESULT {
            View *v = find(vid);
            if (!v || v->closed || v->failed || !v->web) return S_OK;
            bool gone = FAILED(r) && result &&
                        (wcsstr(result, L"context with specified id") || wcsstr(result, L"uniqueContextId not found"));
            bool left = FAILED(r) && result && wcsstr(result, L"Inspected target navigated");
            if (gone && v->iso_unique == world) forget_isolated(v);
            if (FAILED(r) && !gone && !left) vlog("view %d: isolated evaluation refused (0x%08lx)", vid, (unsigned long)r);
            then(v, gone ? -1 : left ? -2 : SUCCEEDED(r));
            return S_OK;
          }).Get());
  if (FAILED(hr)) vlog("view %d: no isolated evaluation (0x%08lx)", vid, (unsigned long)hr), then(v, 0);
}

// WebView2 does not say so when nothing comes of what the app asked for (a place in the same document, a page that asks
// before it is left and is not, a load in the place of another). So the world on screen is asked something: Chromium holds
// that back while a navigation of its page is under way, and by its answer that has started (NavigationStarting), come to
// nothing or taken the world away. Two answers: the page's own leave is asked before its navigation starts.
static void iso_asks_page(View *v) {
  if (v->iso_unique.empty()) return;  // (asked as it is made: IsoCreated)
  unsigned ask = ++v->iso_ask;
  iso_evaluate(v, L"0", [ask](View *v, int ran) {
    if (!v->iso_asked || v->iso_ask != ask) return;
    v->iso_asked = ran < 0 ? 1 : ran ? v->iso_asked - 1 : 0;  // (gone: the world in its place is asked)
    if (v->iso_asked) iso_asks_page(v);
    else run_scripts(v);
  });
}

// The app just had WebView2 load, reload or take a step of its history.
static void iso_asks(View *v) {
  if (!wants_isolated(v) || !v->web) return;
  v->iso_asked = 2;
  iso_asks_page(v);
}

static void run_isolated(View *v) {
  if (!v->iso_there || v->iso_attaching || v->iso_unique.empty() || v->failed || v->iso_sent) return;
  std::vector<std::wstring> pending;
  pending.swap(v->iso_scripts);
  auto sent = v->iso_sent = std::make_shared<size_t>(pending.size());
  v->iso_back = 0;
  for (const auto &js : pending)
    iso_evaluate(v, js, [js, sent](View *v, int ran) {
      // (a navigation the page began just before took its world away: it waits for the next one's, before any asked later)
      if (ran == -1) v->iso_scripts.insert(v->iso_scripts.begin() + (ptrdiff_t)v->iso_back++, js);
      if (--*sent || v->iso_sent != sent) return;
      v->iso_sent.reset();
      run_scripts(v);
    });
}

// Only the engine's top frame (not a name handed to us by a script) identifies this world.
static bool isolated_frame(View *v, const jv *frame, bool committed) {
  if (!frame || jget(frame, "parentId")) return false;
  const char *id = jtext(frame, "id");
  if (!*id) return false;
  if (v->iso_frame != id) forget_isolated(v);
  v->iso_frame = id;
  if (committed && v->iso_load == View::IsoStarted) {
    v->iso_load = View::IsoLoading;
    if (v->iso_context == v->iso_leaving_context) v->iso_there = false;  // (else the new document's world is there already)
  }
  char origin[512];
  v->iso_origin = uri_wide(mb_browser_origin(jtext(frame, "securityOrigin"), origin, sizeof origin));
  return true;
}

enum IsoEvent { IsoFrame, IsoCreated, IsoDestroyed, IsoCleared, IsoPost };
static void isolated_event(View *v, IsoEvent event, const jv *params) {
  if (event == IsoFrame) {
    if (isolated_frame(v, jget(params, "frame"), true)) run_scripts(v);
  } else if (event == IsoCreated) {
    const jv *ctx = jget(params, "context"), *aux = jget(ctx, "auxData");
    if (v->iso_frame.empty() || v->iso_frame != jtext(aux, "frameId") || jbool(aux, "isDefault", 1) ||
        strcmp(jtext(aux, "type"), "isolated") || strcmp(jtext(ctx, "name"), "invar-app")) return;
    // (runtimes before 147 bring the last document's worlds into the next one too, told after its own)
    if (v->iso_context) return;
    v->iso_context = (int)jnum(ctx, "id", 0);
    if (v->iso_unique != jtext(ctx, "uniqueId")) v->iso_there = v->iso_load == View::IsoOver;
    v->iso_unique = jtext(ctx, "uniqueId");
    if (v->iso_leaving_context == v->iso_context) {
      v->iso_leaving_context = 0;
      v->iso_leaving_origin.clear();
    }
    if (v->iso_asked) iso_asks_page(v);
    run_scripts(v);
  } else if (event == IsoCleared) {
    forget_isolated(v);
  } else if (event == IsoDestroyed) {
    if (v->iso_context && jnum(params, "executionContextId", 0) == v->iso_context &&
        (!jget(params, "executionContextUniqueId") || v->iso_unique == jtext(params, "executionContextUniqueId")))
      forget_isolated(v);
  } else if (event == IsoPost && v->opts.isolated_bridge && !strcmp(jtext(params, "name"), "__invarIsoPost")) {
    const jv *payload = jget(params, "payload");
    if (!payload || payload->kind != 's' || !payload->s || (payload->s[0] != 'A' && payload->s[0] != 'P')) return;
    int ctx_id = (int)jnum(params, "executionContextId", 0);
    bool active = payload->s[0] == 'A';
    bool cur = v->iso_context && !v->iso_unique.empty() && ctx_id == v->iso_context;
    bool leaving = !cur && !active && v->iso_leaving_context && ctx_id == v->iso_leaving_context;
    if (!cur && !leaving) return;
    std::wstring e = L"{\"isolated_said\":";
    jstr(e, uri_wide(payload->s + 1).c_str());
    e += L",\"origin\":";
    jstr(e, (cur ? v->iso_origin : v->iso_leaving_origin).c_str());
    e += L",\"main_frame\":true,\"input_age_ms\":" + std::to_wstring((long long)input_age(v)) + L"}";
    said_push(v, std::move(e));
    if (cur && active) {
      v->iso_there = true;
      run_scripts(v);
    }
    mb_host_request_frame();
  }
}

static bool listen_isolated(View *v, IsoEvent event, const wchar_t *name) {
  ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
  if (FAILED(v->web->GetDevToolsProtocolEventReceiver(name, &receiver)) || !receiver) return false;
  int vid = v->vid;
  EventRegistrationToken tok = {};
  HRESULT hr = receiver->add_DevToolsProtocolEventReceived(
      Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
          [vid, event](ICoreWebView2 *sender, ICoreWebView2DevToolsProtocolEventReceivedEventArgs *a) -> HRESULT {
            View *v = find(vid);
            if (!v || v->closed || v->failed || v->web.Get() != sender || !a) return S_OK;
            LPWSTR data = NULL;
            if (SUCCEEDED(a->get_ParameterObjectAsJson(&data)) && data) {
              std::string json = utf8(data);
              const char *p = json.c_str();
              jv o;
              if (jparse(&p, &o, 0)) isolated_event(v, event, &o);
              jv_free(&o);
            }
            CoTaskMemFree(data);
            return S_OK;
          }).Get(), &tok);
  if (FAILED(hr)) return false;
  v->iso_receivers.push_back(receiver);
  return true;
}

static void isolated_installed(View *v, bool ok) {
  if (!v->iso_attaching) {
    gate_act(v, mb_bridge_gate_done(&v->gate, ok));
    return;
  }
  v->iso_attaching = false;
  if (!ok) {
    said_push(v, L"{\"popup_failed\":\"could not install the popup's isolated scripts\"}");
    drop_web(v, "could not install the popup's isolated scripts", E_FAIL);
  } else if (!v->start.empty()) {
    HRESULT hr = v->web->Navigate(v->start.c_str());
    if (FAILED(hr)) fail(v, "its page could not be asked for", hr);
    else iso_asks(v);
  } else {
    run_scripts(v);
  }
}

// WebView2 submits CDP calls in order but may complete them out of order. The first
// installation holds the navigation gate. A popup also needs the new target's session:
// its initial empty window can survive the navigation without another context creation.
enum IsoStep { IsoPage, IsoTree, IsoRuntime, IsoBinding, IsoScript };
static void isolated_step(View *v, IsoStep step) {
  const wchar_t *method = NULL;
  std::wstring args = L"{}";
  switch (step) {
    case IsoPage: method = L"Page.enable"; break;
    case IsoTree: method = L"Page.getFrameTree"; break;
    case IsoRuntime: method = L"Runtime.enable"; break;
    case IsoBinding:
      method = L"Runtime.addBinding";
      args = L"{\"name\":\"__invarIsoPost\",\"executionContextName\":\"invar-app\"}";
      break;
    case IsoScript: {
      method = L"Page.addScriptToEvaluateOnNewDocument";
      // CDP creates the named world for every frame. Only the top frame gets app code.
      // Both registrations can reach the same popup global. Install its bridge and
      // preload only once there, even if the preload itself later deletes invarHost.
      std::wstring source = v->is_popup
          ? L"if(window===top&&!Object.hasOwn(window,Symbol.for('invar-app'))){\n"
          : L"if(window===top){\n";
      if (v->opts.isolated_bridge)
        source += L"((send,S,A)=>{let ok=1;A('pagehide',()=>{ok=0},true);A('pageshow',()=>{ok=1},true);"
                  L"window.invarHost={post(t){send((ok?'A':'P')+S(t))}}})(__invarIsoPost,String,window.addEventListener.bind(window));\n";
      if (v->is_popup)
        source += L"Object.defineProperty(window,Symbol.for('invar-app'),{value:true});\n";
      source += uri_wide(v->iso_preload) + L"\n}";
      // runImmediately creates the named world for the adopted window too. Register
      // the same source for its future documents. Never evaluate it in the page.
      args = L"{\"worldName\":\"invar-app\",";
      if (v->iso_attaching) args += L"\"runImmediately\":true,";
      args += L"\"source\":";
      jstr(args, source.c_str());
      args += L"}";
      break;
    }
  }
  int vid = v->vid;
  auto ran = std::make_shared<bool>(false);
  HRESULT hr = v->web->CallDevToolsProtocolMethod(
      method, args.c_str(), Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [vid, step, ran](HRESULT r, LPCWSTR result) -> HRESULT {
            *ran = true;
            View *v = find(vid);
            if (!v || v->closed || v->failed || !v->web) return S_OK;
            bool ok = SUCCEEDED(r) && result && *result;
            if (ok) {
              std::string json = utf8(result);
              const char *p = json.c_str();
              jv o;
              ok = jparse(&p, &o, 0) && o.kind == 'o' && !jget(&o, "error");
              if (ok && step == IsoTree) {
                ok = isolated_frame(v, jget(jget(&o, "frameTree"), "frame"), false);
              } else if (ok && step == IsoScript) {
                ok = *jtext(&o, "identifier") != 0;
              }
              jv_free(&o);
            }
            if (!ok) vlog("view %d: isolated script installation step %d failed (0x%08lx)", vid, (int)step, (unsigned long)r);
            if (!ok || step == IsoScript) isolated_installed(v, ok);
            else isolated_step(v, step == IsoRuntime && !v->opts.isolated_bridge ? IsoScript : (IsoStep)(step + 1));
            return S_OK;
          }).Get());
  if (FAILED(hr) && !*ran) {
    View *cur = find(vid);
    if (cur && !cur->closed && !cur->failed) isolated_installed(cur, false);
  }
}

static void install_isolated(View *v) {
  mb_bridge_gate_add(&v->gate);
  if (!isolated_supported() ||
      !listen_isolated(v, IsoFrame, L"Page.frameNavigated") ||
      !listen_isolated(v, IsoCreated, L"Runtime.executionContextCreated") ||
      !listen_isolated(v, IsoDestroyed, L"Runtime.executionContextDestroyed") ||
      !listen_isolated(v, IsoCleared, L"Runtime.executionContextsCleared") ||
      (v->opts.isolated_bridge && !listen_isolated(v, IsoPost, L"Runtime.bindingCalled"))) {
    gate_act(v, mb_bridge_gate_done(&v->gate, 0));
    return;
  }
  isolated_step(v, IsoPage);
}
