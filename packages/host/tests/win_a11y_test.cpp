// Provider-level unit tests for Windows UI Automation (`win_a11y.cpp`):
// verifies Role::Meter Value + read-only RangeValue SetValue error contracts,
// Slider RangeValue SetValue increment/decrement/bounds/disabled errors,
// and Combobox UIA_ControllerForPropertyId resolution.
#define MB_WIN_A11Y_TEST 1

#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>

struct TestPropEvent {
  void *prov;
  long prop;
  bool was_b;
  bool now_b;
};
struct TestDeferredCall {
  void (*fn)(void *);
  void *arg;
};
static int g_test_listening = 0;
static int g_use_real_raw_provider = 0;
static int g_use_real_now_ms = 0;
static uint64_t g_test_now_ms = 0;
static int g_test_wakes = 0;
static int g_test_frame_reqs[32];
static int g_defer_flush = 0;
static int g_struct_events = 0;
static int g_uia_events = 0;
static std::vector<TestPropEvent> g_prop_events;
static std::vector<TestDeferredCall> g_deferred_calls;

#define MB_A11Y_CLIENTS_LISTENING() (g_test_listening)
#define MB_A11Y_NOW_MS() (g_use_real_now_ms ? (uint64_t)GetTickCount64() : g_test_now_ms)
#define MB_A11Y_RETURN_RAW_PROVIDER(hwnd, wp, lp, root)                                                    \
  (g_use_real_raw_provider ? UiaReturnRawElementProvider((hwnd), (wp), (lp), (root)) : (LRESULT)1)
#define MB_A11Y_RAISE_PROP(prov, prop, was, now)                                                           \
  do {                                                                                                     \
    g_prop_events.push_back(TestPropEvent{                                                                 \
        (void *)(prov), (long)(prop), (was).vt == VT_BOOL && (was).boolVal == VARIANT_TRUE,                \
        (now).vt == VT_BOOL && (now).boolVal == VARIANT_TRUE});                                            \
  } while (0)
#define MB_A11Y_RAISE_STRUCT(prov, kind, rid, len)                                                         \
  do {                                                                                                     \
    (void)(prov), (void)(kind), (void)(rid), (void)(len);                                                  \
    g_struct_events++;                                                                                     \
  } while (0)
#define MB_A11Y_RAISE_EVENT(prov, ev) ((void)(prov), (void)(ev), (void)(++g_uia_events))

typedef const uint16_t *moonbit_string_t;
static size_t g_test_str_len = 0;
static inline size_t Moonbit_array_length(moonbit_string_t) { return g_test_str_len; }

static std::vector<std::string> g_posted;
static int g_test_wid = 0;
static int g_test_top_insets[32];
static double g_test_scales[32] = {1.0, 1.0, 1.0};
extern "C" {
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *, size_t) {
  g_posted.push_back(std::string(channel) + ":" + std::string(json, len));
}
int mb_app_top_inset_px(int wid) { return wid >= 0 && wid < 32 ? g_test_top_insets[wid] : 0; }
int mb_app_wid(void) { return g_test_wid; }
double mb_app_scale(void) {
  return (g_test_wid >= 0 && g_test_wid < 32 && g_test_scales[g_test_wid] > 0) ? g_test_scales[g_test_wid] : 1.0;
}
double mb_app_scale_for(int wid) {
  return (wid >= 0 && wid < 32 && g_test_scales[wid] > 0) ? g_test_scales[wid] : 1.0;
}
void mb_app_call(void (*fn)(void *), void *arg) {
  if (!fn) return;
  if (g_defer_flush) {
    g_deferred_calls.push_back(TestDeferredCall{fn, arg});
  } else {
    fn(arg);
  }
}
static void flush_deferred(void) {
  while (!g_deferred_calls.empty()) {
    std::vector<TestDeferredCall> batch = std::move(g_deferred_calls);
    g_deferred_calls.clear();
    for (const TestDeferredCall &c : batch) c.fn(c.arg);
  }
}
void mb_app_wake(void) { g_test_wakes++; }
void mb_host_request_frame_win(int wid) {
  if (wid >= 0 && wid < 32) g_test_frame_reqs[wid]++;
}
}

#include "win_a11y.cpp"
#include "win_window_act.h"

static void send_tree(const std::wstring &wire) {
  g_test_str_len = wire.size();
  mb_host_a11y_tree(reinterpret_cast<moonbit_string_t>(wire.data()));
}

static int fail(const char *msg, long detail = 0) {
  fprintf(stderr, "FAIL: %s (detail=0x%08lx)\n", msg, (unsigned long)detail);
  return 1;
}

static IRawElementProviderSimple *simple_of(int id, int wid = -1) {
  IRawElementProviderFragment *frag = fragment_of(id, wid);
  if (!frag) return NULL;
  IRawElementProviderSimple *simple = NULL;
  frag->QueryInterface(IID_PPV_ARGS(&simple));
  frag->Release();
  return simple;
}

static int expect_offscreen(int wid, int id, bool expected, const char *label) {
  IRawElementProviderSimple *s = simple_of(id, wid);
  if (!s) return fail(label);
  VARIANT v;
  VariantInit(&v);
  HRESULT hr = s->GetPropertyValue(UIA_IsOffscreenPropertyId, &v);
  s->Release();
  if (FAILED(hr) || v.vt != VT_BOOL) {
    VariantClear(&v);
    return fail(label, hr);
  }
  bool got = (v.boolVal == VARIANT_TRUE);
  VariantClear(&v);
  if (got != expected) return fail(label, got ? 1 : 0);
  return 0;
}

int main() {
  const std::wstring sep(1, L'\x1f');
  std::wstring wire =
      L"T" + sep + L"1" + sep + L"10\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"400" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"10,11,12,13,14\n" +
      // 10: Combobox controlling 11 with active descendant 15
      L"N" + sep + L"10" + sep + L"Combobox" + sep + L"eE" + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"Country" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"100" + sep + sep + L"11" + sep + L"15\n" +
      // 11: Listbox holding option 15
      L"N" + sep + L"11" + sep + L"Listbox" + sep + sep + L"0" + sep + L"30" + sep + L"120" + sep + L"60" + sep +
      L"Country" + sep + sep + sep + sep + sep + sep + sep + L"101" + sep + L"15\n" +
      // 15: Active Option
      L"N" + sep + L"15" + sep + L"Option" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"Japan" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"105" + sep + L"\n" +
      // 12: Meter with custom value text and read-only range [0, 3.5, 10]
      L"N" + sep + L"12" + sep + L"Meter" + sep + sep + L"0" + sep + L"100" + sep + L"200" + sep + L"20" + sep +
      L"Storage" + sep + L"3.5 GB free" + sep + sep + L"0" + sep + L"3.5" + sep + L"10" + sep + sep + L"102" + sep + L"\n" +
      // 13: Interactive Slider with increment/decrement actions
      L"N" + sep + L"13" + sep + L"Slider" + sep + sep + L"0" + sep + L"130" + sep + L"200" + sep + L"20" + sep +
      L"Volume" + sep + L"50%" + sep + sep + L"0" + sep + L"5" + sep + L"10" + sep + L"id" + sep + L"103" + sep + L"\n" +
      // 14: Disabled Slider
      L"N" + sep + L"14" + sep + L"Slider" + sep + L"d" + sep + L"0" + sep + L"160" + sep + L"200" + sep + L"20" + sep +
      L"Locked" + sep + L"50%" + sep + sep + L"0" + sep + L"5" + sep + L"10" + sep + L"id" + sep + L"104" + sep + L"\n";
  send_tree(wire);

  // 1. Meter: ValuePattern exposes custom text + RangeValuePattern is read-only & rejects SetValue
  IRawElementProviderSimple *m_frag = simple_of(12);
  if (!m_frag) return fail("missing meter provider");
  IUnknown *val_unk = NULL;
  if (FAILED(m_frag->GetPatternProvider(UIA_ValuePatternId, &val_unk)) || !val_unk)
    return fail("meter must expose UIA_ValuePatternId when value text is non-empty");
  IValueProvider *val_p = static_cast<IValueProvider *>(val_unk);
  BSTR bval = NULL;
  if (FAILED(val_p->get_Value(&bval)) || !bval || std::wstring(bval) != L"3.5 GB free")
    return fail("meter IValueProvider::get_Value mismatch");
  SysFreeString(bval);
  BOOL val_ro = FALSE;
  if (FAILED(val_p->get_IsReadOnly(&val_ro)) || !val_ro)
    return fail("meter IValueProvider::get_IsReadOnly must be TRUE");
  HRESULT hr_vset = val_p->SetValue(L"x");
  if (hr_vset != UIA_E_NOTSUPPORTED) return fail("meter IValueProvider::SetValue must return UIA_E_NOTSUPPORTED", hr_vset);
  val_p->Release();

  IUnknown *rng_unk = NULL;
  if (FAILED(m_frag->GetPatternProvider(UIA_RangeValuePatternId, &rng_unk)) || !rng_unk)
    return fail("meter must expose UIA_RangeValuePatternId");
  IRangeValueProvider *rng_p = static_cast<IRangeValueProvider *>(rng_unk);
  BOOL rng_ro = FALSE;
  double v_now = -1.0, v_min = -1.0, v_max = -1.0;
  if (FAILED(rng_p->get_IsReadOnly(&rng_ro)) || !rng_ro) return fail("meter RangeValue must be read-only");
  if (FAILED(rng_p->get_Value(&v_now)) || v_now != 3.5) return fail("meter RangeValue get_Value mismatch");
  if (FAILED(rng_p->get_Minimum(&v_min)) || v_min != 0.0) return fail("meter RangeValue get_Minimum mismatch");
  if (FAILED(rng_p->get_Maximum(&v_max)) || v_max != 10.0) return fail("meter RangeValue get_Maximum mismatch");
  HRESULT hr_mset = rng_p->SetValue(5.0);
  if (hr_mset != UIA_E_INVALIDOPERATION)
    return fail("meter SetValue(5.0) must return UIA_E_INVALIDOPERATION", hr_mset);
  HRESULT hr_mset_same = rng_p->SetValue(3.5);
  if (hr_mset_same != UIA_E_INVALIDOPERATION)
    return fail("meter SetValue(3.5) must return UIA_E_INVALIDOPERATION while read-only", hr_mset_same);
  rng_p->Release();
  m_frag->Release();

  // 2. Interactive Slider: SetValue dispatches increment/decrement and rejects out-of-range
  IRawElementProviderSimple *s_frag = simple_of(13);
  if (!s_frag) return fail("missing slider provider");
  IUnknown *srng_unk = NULL;
  if (FAILED(s_frag->GetPatternProvider(UIA_RangeValuePatternId, &srng_unk)) || !srng_unk)
    return fail("slider must expose RangeValue");
  IRangeValueProvider *srng = static_cast<IRangeValueProvider *>(srng_unk);
  BOOL s_ro = TRUE;
  if (FAILED(srng->get_IsReadOnly(&s_ro)) || s_ro) return fail("slider must not be read-only");
  g_posted.clear();
  if (srng->SetValue(7.0) != S_OK || g_posted.size() != 1 || g_posted[0].find("increment") == std::string::npos)
    return fail("slider SetValue(7.0) must post increment");
  g_posted.clear();
  if (srng->SetValue(2.0) != S_OK || g_posted.size() != 1 || g_posted[0].find("decrement") == std::string::npos)
    return fail("slider SetValue(2.0) must post decrement");
  HRESULT hr_oob = srng->SetValue(12.0);
  if (hr_oob != E_INVALIDARG) return fail("slider SetValue(12.0) must return E_INVALIDARG", hr_oob);
  srng->Release();
  s_frag->Release();

  // 3. Disabled Slider: SetValue returns UIA_E_ELEMENTNOTENABLED
  IRawElementProviderSimple *d_frag = simple_of(14);
  if (!d_frag) return fail("missing disabled slider provider");
  IUnknown *drng_unk = NULL;
  if (FAILED(d_frag->GetPatternProvider(UIA_RangeValuePatternId, &drng_unk)) || !drng_unk)
    return fail("disabled slider must expose RangeValue");
  IRangeValueProvider *drng = static_cast<IRangeValueProvider *>(drng_unk);
  HRESULT hr_dis = drng->SetValue(6.0);
  if (hr_dis != UIA_E_ELEMENTNOTENABLED)
    return fail("disabled slider SetValue must return UIA_E_ELEMENTNOTENABLED", hr_dis);
  drng->Release();
  d_frag->Release();

  // 4. Combobox: UIA_ControllerForPropertyId resolves to Listbox provider
  IRawElementProviderSimple *c_frag = simple_of(10);
  if (!c_frag) return fail("missing combobox provider");
  VARIANT ctrl;
  VariantInit(&ctrl);
  if (FAILED(c_frag->GetPropertyValue(UIA_ControllerForPropertyId, &ctrl)))
    return fail("combobox GetPropertyValue(UIA_ControllerForPropertyId) failed");
  if (ctrl.vt != (VT_UNKNOWN | VT_ARRAY) || !ctrl.parray)
    return fail("combobox ControllerFor must be VT_UNKNOWN|VT_ARRAY", ctrl.vt);
  LONG lbound = 0, ubound = -1;
  SafeArrayGetLBound(ctrl.parray, 1, &lbound);
  SafeArrayGetUBound(ctrl.parray, 1, &ubound);
  if (ubound - lbound + 1 != 1) return fail("combobox ControllerFor must have 1 target");
  IUnknown *target_unk = NULL;
  SafeArrayGetElement(ctrl.parray, &lbound, &target_unk);
  if (!target_unk) return fail("combobox ControllerFor target is null");
  IRawElementProviderSimple *target_simple = NULL;
  if (FAILED(target_unk->QueryInterface(IID_PPV_ARGS(&target_simple))) || !target_simple)
    return fail("ControllerFor target does not implement IRawElementProviderSimple");
  VARIANT ct;
  VariantInit(&ct);
  if (FAILED(target_simple->GetPropertyValue(UIA_ControlTypePropertyId, &ct)) || ct.vt != VT_I4 ||
      ct.lVal != UIA_ListControlTypeId)
    return fail("ControllerFor target must be UIA_ListControlTypeId");
  VariantClear(&ct);
  target_simple->Release();
  target_unk->Release();
  VariantClear(&ctrl);
  c_frag->Release();

  // 5. Active descendant: Root::GetFocus() and HasKeyboardFocus resolve to active option 15 (single focus)
  slot_of(0).focused = 10;
  Root *test_root = new Root(0, slot_of(0).generation);
  IRawElementProviderFragment *got_focus = NULL;
  if (FAILED(test_root->GetFocus(&got_focus)) || !got_focus)
    return fail("Root::GetFocus() must return active descendant fragment");
  IRawElementProviderSimple *got_simple = NULL;
  if (FAILED(got_focus->QueryInterface(IID_PPV_ARGS(&got_simple))) || !got_simple)
    return fail("Root::GetFocus() result must implement IRawElementProviderSimple");
  VARIANT foc_name, foc_ct, foc_has;
  VariantInit(&foc_name);
  VariantInit(&foc_ct);
  VariantInit(&foc_has);
  if (FAILED(got_simple->GetPropertyValue(UIA_NamePropertyId, &foc_name)) || foc_name.vt != VT_BSTR ||
      wcscmp(foc_name.bstrVal, L"Japan") != 0)
    return fail("Root::GetFocus() must resolve to option 'Japan'");
  if (FAILED(got_simple->GetPropertyValue(UIA_ControlTypePropertyId, &foc_ct)) || foc_ct.vt != VT_I4 ||
      foc_ct.lVal != UIA_ListItemControlTypeId)
    return fail("Root::GetFocus() must have ListItem control type");
  if (FAILED(got_simple->GetPropertyValue(UIA_HasKeyboardFocusPropertyId, &foc_has)) || foc_has.vt != VT_BOOL ||
      foc_has.boolVal != VARIANT_TRUE)
    return fail("active descendant option 15 must report HasKeyboardFocus=TRUE");
  VariantClear(&foc_name);
  VariantClear(&foc_ct);
  VariantClear(&foc_has);
  got_simple->Release();
  got_focus->Release();
  test_root->Release();

  // Controller 10 must report HasKeyboardFocus=FALSE while active descendant 15 holds focus
  IRawElementProviderSimple *cb_foc = simple_of(10);
  if (!cb_foc) return fail("missing combobox 10 provider");
  VARIANT cb_has;
  VariantInit(&cb_has);
  if (FAILED(cb_foc->GetPropertyValue(UIA_HasKeyboardFocusPropertyId, &cb_has)) || cb_has.vt != VT_BOOL ||
      cb_has.boolVal != VARIANT_FALSE)
    return fail("combobox 10 must report HasKeyboardFocus=FALSE while option 15 is active descendant");
  VariantClear(&cb_has);
  cb_foc->Release();

  // 6. Per-window embedded UIA isolation (wid=1 sidebar vs wid=2 overlay Settings button + Invoke wid routing)
  g_test_wid = 1;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"240" + sep + L"800" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20\n" +
      L"N" + sep + L"20" + sep + L"Button" + sep + sep + L"10" + sep + L"10" + sep + L"60" + sep + L"28" + sep +
      L"SidebarReload" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"201" + sep + L"\n");
  g_test_wid = 2;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"960" + sep + L"640" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20\n" +
      L"N" + sep + L"20" + sep + L"Button" + sep + sep + L"400" + sep + L"120" + sep + L"160" + sep + L"30" + sep +
      L"Top Address Toolbar: Hidden" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"202" + sep + L"\n");
  IRawElementProviderFragment *f_side = fragment_of(20, 1);
  IRawElementProviderFragment *f_ov = fragment_of(20, 2);
  if (!f_side || !f_ov) return fail("embedded wid=1/wid=2 UIA fragments must exist independently");
  IRawElementProviderSimple *s_side = NULL, *s_ov = NULL;
  f_side->QueryInterface(IID_PPV_ARGS(&s_side));
  f_ov->QueryInterface(IID_PPV_ARGS(&s_ov));
  VARIANT vn1, vn2;
  VariantInit(&vn1);
  VariantInit(&vn2);
  if (FAILED(s_side->GetPropertyValue(UIA_NamePropertyId, &vn1)) || vn1.vt != VT_BSTR ||
      wcscmp(vn1.bstrVal, L"SidebarReload") != 0)
    return fail("wid=1 UIA button name mismatch");
  if (FAILED(s_ov->GetPropertyValue(UIA_NamePropertyId, &vn2)) || vn2.vt != VT_BSTR ||
      wcscmp(vn2.bstrVal, L"Top Address Toolbar: Hidden") != 0)
    return fail("wid=2 UIA button name mismatch");
  g_posted.clear();
  IInvokeProvider *ov_inv = NULL;
  if (FAILED(f_ov->QueryInterface(IID_PPV_ARGS(&ov_inv))) || !ov_inv) return fail("wid=2 InvokePattern missing");
  if (FAILED(ov_inv->Invoke())) return fail("wid=2 Invoke failed");
  if (g_posted.empty() || g_posted.back().find("\"wid\":2") == std::string::npos ||
      g_posted.back().find("\"id\":202") == std::string::npos)
    return fail("wid=2 Invoke must post wid=2 & id=202");
  ov_inv->Release();
  VariantClear(&vn1);
  VariantClear(&vn2);
  s_side->Release();
  s_ov->Release();
  f_side->Release();
  f_ov->Release();
  mb_a11y_forget(1);
  mb_a11y_forget(2);
  g_test_wid = 0;

  // 7. Surface slot reuse lifetime: client holds old Root + Invoke COM refs across
  // mb_a11y_forget(2) and new surface B reusing wid=2 & same node id=20. Old refs MUST
  // return UIA_E_ELEMENTNOTAVAILABLE with 0 actions posted to B, while B's refs work!
  g_test_wid = 2;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"400" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20\n" +
      L"N" + sep + L"20" + sep + L"Button" + sep + sep + L"10" + sep + L"20" + sep + L"100" + sep + L"30" + sep +
      L"OldOverlayAction" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"301" + sep + L"\n");
  Root *old_root = new Root(2, slot_of(2).generation);
  slot_of(2).root = old_root;
  old_root->AddRef();  // client retains a COM ref across surface destruction!
  IRawElementProviderFragment *old_frag = fragment_of(20, 2);
  if (!old_frag) return fail("test 7: missing old surface A button fragment");
  IInvokeProvider *old_inv = NULL;
  if (FAILED(old_frag->QueryInterface(IID_PPV_ARGS(&old_inv))) || !old_inv)
    return fail("test 7: missing old surface A InvokePattern");

  // Destroy surface A and reuse the exact same slot wid=2 and node id=20 for surface B.
  mb_a11y_forget(2);
  g_test_wid = 2;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"400" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20\n" +
      L"N" + sep + L"20" + sep + L"Button" + sep + sep + L"10" + sep + L"20" + sep + L"100" + sep + L"30" + sep +
      L"NewOverlayAction" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"402" + sep + L"\n");
  Root *new_root = new Root(2, slot_of(2).generation);
  slot_of(2).root = new_root;

  g_posted.clear();
  IRawElementProviderFragment *stale_child = NULL;
  HRESULT hr_stale_nav = old_root->Navigate(NavigateDirection_FirstChild, &stale_child);
  if (hr_stale_nav != UIA_E_ELEMENTNOTAVAILABLE || stale_child != NULL)
    return fail("test 7: stale Root::Navigate must return UIA_E_ELEMENTNOTAVAILABLE", hr_stale_nav);
  IRawElementProviderFragment *stale_hit = NULL;
  HRESULT hr_stale_pt = old_root->ElementProviderFromPoint(50.0, 35.0, &stale_hit);
  if (hr_stale_pt != UIA_E_ELEMENTNOTAVAILABLE || stale_hit != NULL)
    return fail("test 7: stale Root::ElementProviderFromPoint must return UIA_E_ELEMENTNOTAVAILABLE", hr_stale_pt);
  HRESULT hr_stale_inv = old_inv->Invoke();
  if (hr_stale_inv != UIA_E_ELEMENTNOTAVAILABLE)
    return fail("test 7: stale Item::Invoke must return UIA_E_ELEMENTNOTAVAILABLE", hr_stale_inv);
  if (!g_posted.empty()) return fail("test 7: stale Item::Invoke must dispatch 0 actions to surface B");
  SAFEARRAY *stale_rid = NULL;
  HRESULT hr_stale_rid = old_frag->GetRuntimeId(&stale_rid);
  if (hr_stale_rid != UIA_E_ELEMENTNOTAVAILABLE || stale_rid != NULL)
    return fail("test 7: stale Item::GetRuntimeId must return UIA_E_ELEMENTNOTAVAILABLE", hr_stale_rid);

  // Surface B's own Root & Item must navigate and Invoke cleanly.
  IRawElementProviderFragment *new_child = NULL;
  if (FAILED(new_root->Navigate(NavigateDirection_FirstChild, &new_child)) || !new_child)
    return fail("test 7: surface B Root::Navigate must return new child");
  IInvokeProvider *new_inv = NULL;
  if (FAILED(new_child->QueryInterface(IID_PPV_ARGS(&new_inv))) || !new_inv)
    return fail("test 7: surface B InvokePattern missing");
  if (FAILED(new_inv->Invoke())) return fail("test 7: surface B Invoke failed");
  if (g_posted.size() != 1 || g_posted[0].find("\"wid\":2") == std::string::npos ||
      g_posted[0].find("\"id\":402") == std::string::npos)
    return fail("test 7: surface B Invoke must post wid=2 & id=402");
  new_inv->Release();
  new_child->Release();
  old_inv->Release();
  old_frag->Release();
  old_root->Release();
  mb_a11y_forget(2);

  // 8. Multi-DPI per-window UIA bounding rect & ElementProviderFromPoint:
  // wid=1 runs at 100% (1.0) and is active; wid=2 runs at 150% (1.5).
  // Querying wid=2 while active wid=1 MUST use 1.5x scale in BOTH directions!
  g_test_scales[1] = 1.0;
  g_test_scales[2] = 1.5;
  g_test_wid = 1;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"300" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"30\n" +
      L"N" + sep + L"30" + sep + L"Button" + sep + sep + L"20" + sep + L"40" + sep + L"100" + sep + L"30" + sep +
      L"Btn100" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"501" + sep + L"\n");
  g_test_wid = 2;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"300" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"30\n" +
      L"N" + sep + L"30" + sep + L"Button" + sep + sep + L"20" + sep + L"40" + sep + L"100" + sep + L"30" + sep +
      L"Btn150" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"502" + sep + L"\n");
  Root *dpi_root1 = new Root(1, slot_of(1).generation);
  Root *dpi_root2 = new Root(2, slot_of(2).generation);
  slot_of(1).root = dpi_root1;
  slot_of(2).root = dpi_root2;

  // Keep active slot at wid=1 (1.0x) while querying wid=2 (1.5x)!
  g_test_wid = 1;
  IRawElementProviderFragment *f_dpi1 = fragment_of(30, 1);
  IRawElementProviderFragment *f_dpi2 = fragment_of(30, 2);
  if (!f_dpi1 || !f_dpi2) return fail("test 8: missing DPI fragments");
  g_test_top_insets[2] = 2;
  UiaRect r1 = {}, r2 = {};
  if (FAILED(f_dpi1->get_BoundingRectangle(&r1)) || FAILED(f_dpi2->get_BoundingRectangle(&r2)))
    return fail("test 8: get_BoundingRectangle failed");
  if (fabs(r1.left - 20.0) > 0.5 || fabs(r1.top - 40.0) > 0.5 || fabs(r1.width - 100.0) > 0.5 ||
      fabs(r1.height - 30.0) > 0.5)
    return fail("test 8: wid=1 (1.0x) bounding rect mismatch");
  if (fabs(r2.left - 30.0) > 0.5 || fabs(r2.top - 62.0) > 0.5 || fabs(r2.width - 150.0) > 0.5 ||
      fabs(r2.height - 45.0) > 0.5)
    return fail("test 8: wid=2 (1.5x) bounding rect must scale by 1.5 even when active wid=1 is 1.0x");
  // The final pixel inside the shifted button lies outside its unshifted bounds.
  IRawElementProviderFragment *hit2 = NULL;
  if (FAILED(dpi_root2->ElementProviderFromPoint(105.0, 106.0, &hit2)) || !hit2)
    return fail("test 8: shifted button missed its bottom pixel");
  g_test_top_insets[2] = 0;
  IRawElementProviderSimple *hit2_s = NULL;
  hit2->QueryInterface(IID_PPV_ARGS(&hit2_s));
  VARIANT hit2_name;
  VariantInit(&hit2_name);
  if (!hit2_s || FAILED(hit2_s->GetPropertyValue(UIA_NamePropertyId, &hit2_name)) || hit2_name.vt != VT_BSTR ||
      wcscmp(hit2_name.bstrVal, L"Btn150") != 0)
    return fail("test 8: wid=2 ElementProviderFromPoint did not resolve to Btn150");
  VariantClear(&hit2_name);
  hit2_s->Release();
  hit2->Release();
  f_dpi1->Release();
  f_dpi2->Release();
  mb_a11y_forget(1);
  mb_a11y_forget(2);
  g_test_scales[1] = 1.0;
  g_test_scales[2] = 1.0;
  g_test_wid = 0;

  // 9. Paint-order overlap: smaller background node (id=40, 20x20) listed BEFORE larger foreground
  //    node (id=41, 60x60) in root's kids. Point (10, 10) inside both MUST resolve to frontmost id=41.
  g_test_wid = 1;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"40,41\n" +
      L"N" + sep + L"40" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"20" + sep + L"20" + sep +
      L"BackSmall" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"601" + sep + L"\n" +
      L"N" + sep + L"41" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"60" + sep + L"60" + sep +
      L"FrontLarge" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"602" + sep + L"\n");
  Root *z_root = new Root(1, slot_of(1).generation);
  slot_of(1).root = z_root;
  IRawElementProviderFragment *z_hit = NULL;
  if (FAILED(z_root->ElementProviderFromPoint(10.0, 10.0, &z_hit)) || !z_hit)
    return fail("test 9: ElementProviderFromPoint missed overlapping nodes");
  IRawElementProviderSimple *z_hit_s = NULL;
  z_hit->QueryInterface(IID_PPV_ARGS(&z_hit_s));
  VARIANT z_name;
  VariantInit(&z_name);
  if (!z_hit_s || FAILED(z_hit_s->GetPropertyValue(UIA_NamePropertyId, &z_name)) || z_name.vt != VT_BSTR ||
      wcscmp(z_name.bstrVal, L"FrontLarge") != 0)
    return fail("test 9: ElementProviderFromPoint must return frontmost node FrontLarge over smaller BackSmall");
  VariantClear(&z_name);
  z_hit_s->Release();
  z_hit->Release();
  mb_a11y_forget(1);

  // 10. Plain scroll_box viewport clipping (wire field 19 `clip` on virtual `v` ScrollArea):
  //     matches real `a11y.pion` output where node 52 is the translated content holder (`y=0, h=300`)
  //     carrying fixed outer viewport clip `0,50,200,100`. Scrolled-off row 53 at (0,0,120,30) MUST NOT
  //     shadow earlier header button 50 at (20,15), while visible row 54 wins at (20,75).
  g_test_wid = 1;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"50,52\n" +
      L"N" + sep + L"50" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"HeaderBtn" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"701" + sep + L"\n" +
      // Virtual ScrollArea content holder shifted up by scroll: own rect y=0..300, fixed viewport clip y=50..150 (field 19)
      L"N" + sep + L"52" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"53,54" + sep + sep + sep + L"0,50,200,100\n" +
      // 53: scrolled above viewport -> absolute y=[0,30), completely outside clip y=[50,150)
      L"N" + sep + L"53" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"ClippedRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"703" + sep + L"\n" +
      // 54: visible inside viewport -> absolute y=[60,90)
      L"N" + sep + L"54" + sep + L"Button" + sep + sep + L"0" + sep + L"60" + sep + L"120" + sep + L"30" + sep +
      L"VisibleRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"704" + sep + L"\n");
  Root *clip_root = new Root(1, slot_of(1).generation);
  slot_of(1).root = clip_root;
  IRawElementProviderFragment *hdr_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(20.0, 15.0, &hdr_hit)) || !hdr_hit)
    return fail("test 10: ElementProviderFromPoint(20, 15) missed HeaderBtn");
  IRawElementProviderSimple *hdr_s = NULL;
  hdr_hit->QueryInterface(IID_PPV_ARGS(&hdr_s));
  VARIANT hdr_name;
  VariantInit(&hdr_name);
  if (!hdr_s || FAILED(hdr_s->GetPropertyValue(UIA_NamePropertyId, &hdr_name)) || hdr_name.vt != VT_BSTR ||
      wcscmp(hdr_name.bstrVal, L"HeaderBtn") != 0)
    return fail("test 10: ClippedRow outside ScrollArea must not shadow HeaderBtn");
  VariantClear(&hdr_name);
  hdr_s->Release();
  hdr_hit->Release();

  IRawElementProviderFragment *vis_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(20.0, 75.0, &vis_hit)) || !vis_hit)
    return fail("test 10: ElementProviderFromPoint(20, 75) missed VisibleRow");
  IRawElementProviderSimple *vis_s = NULL;
  vis_hit->QueryInterface(IID_PPV_ARGS(&vis_s));
  VARIANT vis_name;
  VariantInit(&vis_name);
  if (!vis_s || FAILED(vis_s->GetPropertyValue(UIA_NamePropertyId, &vis_name)) || vis_name.vt != VT_BSTR ||
      wcscmp(vis_name.bstrVal, L"VisibleRow") != 0)
    return fail("test 10: ElementProviderFromPoint(20, 75) must resolve to VisibleRow");
  VariantClear(&vis_name);
  vis_s->Release();
  vis_hit->Release();
  if (expect_offscreen(1, 50, false, "test 10: HeaderBtn must be onscreen")) return 1;
  if (expect_offscreen(1, 53, true, "test 10: scrolled-off ClippedRow must report IsOffscreen=TRUE")) return 1;
  if (expect_offscreen(1, 54, false, "test 10: VisibleRow inside scroll viewport must report IsOffscreen=FALSE"))
    return 1;

  // 10b. Semantic Role::List scroll holder carrying field 19 `clip` still clips scrolled-off row 53.
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"50,52\n" +
      L"N" + sep + L"50" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"HeaderBtn" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"701" + sep + L"\n" +
      L"N" + sep + L"52" + sep + L"List" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"300" + sep +
      L"Rows" + sep + sep + sep + sep + sep + sep + sep + L"702" + sep + L"53,54" + sep + sep + sep + L"0,50,200,100\n" +
      L"N" + sep + L"53" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"ClippedRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"703" + sep + L"\n" +
      L"N" + sep + L"54" + sep + L"Button" + sep + sep + L"0" + sep + L"60" + sep + L"120" + sep + L"30" + sep +
      L"VisibleRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"704" + sep + L"\n");
  IRawElementProviderFragment *list_hdr_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(20.0, 15.0, &list_hdr_hit)) || !list_hdr_hit)
    return fail("test 10b: ElementProviderFromPoint(20, 15) missed HeaderBtn with List scroll holder");
  IRawElementProviderSimple *list_hdr_s = NULL;
  list_hdr_hit->QueryInterface(IID_PPV_ARGS(&list_hdr_s));
  VARIANT list_hdr_name;
  VariantInit(&list_hdr_name);
  if (!list_hdr_s || FAILED(list_hdr_s->GetPropertyValue(UIA_NamePropertyId, &list_hdr_name)) ||
      list_hdr_name.vt != VT_BSTR || wcscmp(list_hdr_name.bstrVal, L"HeaderBtn") != 0)
    return fail("test 10b: semantic List scroll holder failed to clip ClippedRow");
  VariantClear(&list_hdr_name);
  list_hdr_s->Release();
  list_hdr_hit->Release();
  if (expect_offscreen(1, 52, false, "test 10b: List scroll holder with non-empty clip must be onscreen")) return 1;
  if (expect_offscreen(1, 53, true, "test 10b: ClippedRow inside List scroll holder must be offscreen")) return 1;
  if (expect_offscreen(1, 54, false, "test 10b: VisibleRow inside List scroll holder must be onscreen")) return 1;

  // 10c. Collapsed 0-height viewport clip `0,50,200,0` MUST reject all hits inside the scrolled content.
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"50,52\n" +
      L"N" + sep + L"50" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"HeaderBtn" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"701" + sep + L"\n" +
      L"N" + sep + L"52" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"53,54" + sep + sep + sep + L"0,50,200,0\n" +
      L"N" + sep + L"53" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"120" + sep + L"30" + sep +
      L"ClippedRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"703" + sep + L"\n" +
      L"N" + sep + L"54" + sep + L"Button" + sep + sep + L"0" + sep + L"60" + sep + L"120" + sep + L"30" + sep +
      L"VisibleRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"704" + sep + L"\n");
  IRawElementProviderFragment *empty_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(20.0, 75.0, &empty_hit)) || empty_hit != NULL)
    return fail("test 10c: empty 0-height viewport clip must reject VisibleRow at (20, 75)");
  if (expect_offscreen(1, 50, false, "test 10c: HeaderBtn outside collapsed scroll area stays onscreen")) return 1;
  if (expect_offscreen(1, 53, true, "test 10c: ClippedRow in 0-height viewport must be offscreen")) return 1;
  if (expect_offscreen(1, 54, true, "test 10c: VisibleRow in 0-height viewport must be offscreen")) return 1;

  // 11. Full IsOffscreen viewport-clipping matrix:
  //     (a) partial overlap vs exact boundary touch, (b) non-virtual ScrollArea bounds,
  //     (c) nested ScrollArea intersection, (d) root viewport & 0-width collapsed window,
  //     (e) incremental scroll updates raising UIA_IsOffscreenPropertyId change events.
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"60,70,80\n" +
      // 60: virtual scroll holder with viewport clip y=[50, 150)
      L"N" + sep + L"60" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"61,62,63,64,65" + sep + sep + sep + L"0,50,200,100\n" +
      // 61: touches top edge [20, 50) -> empty intersection -> offscreen
      L"N" + sep + L"61" + sep + L"Button" + sep + sep + L"0" + sep + L"20" + sep + L"100" + sep + L"30" + sep +
      L"TouchTop" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"801" + sep + L"\n" +
      // 62: partially visible across top edge [40, 70) -> onscreen
      L"N" + sep + L"62" + sep + L"Button" + sep + sep + L"0" + sep + L"40" + sep + L"100" + sep + L"30" + sep +
      L"PartialTop" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"802" + sep + L"\n" +
      // 63: partially visible across bottom edge [140, 170) -> onscreen
      L"N" + sep + L"63" + sep + L"Button" + sep + sep + L"0" + sep + L"140" + sep + L"100" + sep + L"30" + sep +
      L"PartialBottom" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"803" + sep + L"\n" +
      // 64: touches bottom edge [150, 180) -> empty intersection -> offscreen
      L"N" + sep + L"64" + sep + L"Button" + sep + sep + L"0" + sep + L"150" + sep + L"100" + sep + L"30" + sep +
      L"TouchBottom" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"804" + sep + L"\n" +
      // 65: nested virtual ScrollArea with clip y=[100, 200) -> effective clip y=[100, 150)
      L"N" + sep + L"65" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"250" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"66,67,68" + sep + sep + sep + L"0,100,200,100\n" +
      // 66: inside outer [50,150) only (y=[60,90)) -> clipped by inner [100,200) -> offscreen
      L"N" + sep + L"66" + sep + L"Button" + sep + sep + L"0" + sep + L"60" + sep + L"100" + sep + L"30" + sep +
      L"OuterOnly" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"805" + sep + L"\n" +
      // 67: inside intersection [100,150) (y=[110,140)) -> onscreen
      L"N" + sep + L"67" + sep + L"Button" + sep + sep + L"0" + sep + L"110" + sep + L"100" + sep + L"30" + sep +
      L"NestedVisible" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"806" + sep + L"\n" +
      // 68: inside inner [100,200) only (y=[160,190)) -> clipped by outer [50,150) -> offscreen
      L"N" + sep + L"68" + sep + L"Button" + sep + sep + L"0" + sep + L"160" + sep + L"100" + sep + L"30" + sep +
      L"InnerOnly" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"807" + sep + L"\n" +
      // 70: non-virtual ScrollArea without field 19 clip, bounds x=[10,110), y=[10,50)
      L"N" + sep + L"70" + sep + L"ScrollArea" + sep + sep + L"10" + sep + L"10" + sep + L"100" + sep + L"40" + sep +
      L"PlainScroll" + sep + sep + sep + sep + sep + sep + sep + L"808" + sep + L"71,72\n" +
      L"N" + sep + L"71" + sep + L"Button" + sep + sep + L"0" + sep + L"5" + sep + L"80" + sep + L"20" + sep +
      L"InPlainScroll" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"809" + sep + L"\n" +
      L"N" + sep + L"72" + sep + L"Button" + sep + sep + L"0" + sep + L"45" + sep + L"80" + sep + L"20" + sep +
      L"BelowPlainScroll" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"810" + sep + L"\n" +
      // 80: positioned completely outside root window width [0, 200)
      L"N" + sep + L"80" + sep + L"Button" + sep + sep + L"210" + sep + L"10" + sep + L"50" + sep + L"20" + sep +
      L"OutsideWindow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"811" + sep + L"\n");
  if (expect_offscreen(1, 61, true, "test 11a: row touching top viewport edge must be offscreen")) return 1;
  if (expect_offscreen(1, 62, false, "test 11a: partially visible top row must be onscreen")) return 1;
  if (expect_offscreen(1, 63, false, "test 11a: partially visible bottom row must be onscreen")) return 1;
  if (expect_offscreen(1, 64, true, "test 11a: row touching bottom viewport edge must be offscreen")) return 1;
  if (expect_offscreen(1, 66, true, "test 11c: row outside inner nested clip must be offscreen")) return 1;
  if (expect_offscreen(1, 67, false, "test 11c: row inside nested clip intersection must be onscreen")) return 1;
  if (expect_offscreen(1, 68, true, "test 11c: row outside outer nested clip must be offscreen")) return 1;
  if (expect_offscreen(1, 71, false, "test 11b: row inside non-virtual ScrollArea must be onscreen")) return 1;
  if (expect_offscreen(1, 72, true, "test 11b: row below non-virtual ScrollArea must be offscreen")) return 1;
  if (expect_offscreen(1, 80, true, "test 11d: node outside root window bounds must be offscreen")) return 1;

  // 11e. Incremental scroll update on parent holder 60 (without resending child 62 or 64)
  //      must update IsOffscreen AND emit UIA_IsOffscreenPropertyId change events for cached items.
  g_prop_events.clear();
  g_test_listening = 1;
  // Scroll holder 60 up by -30: 62 moves from [40,70) to [10,40) (onscreen -> offscreen),
  // 64 moves from [150,180) to [120,150) (offscreen -> onscreen).
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"60" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"-30" + sep + L"200" + sep + L"300" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"61,62,63,64,65" + sep + sep + sep + L"0,50,200,100\n");
  if (expect_offscreen(1, 62, true, "test 11e: scrolled-out row 62 must flip to IsOffscreen=TRUE")) return 1;
  if (expect_offscreen(1, 64, false, "test 11e: scrolled-in row 64 must flip to IsOffscreen=FALSE")) return 1;
  if (expect_offscreen(1, 68, false, "test 11e: nested scrolled-in grandchild 68 must flip to IsOffscreen=FALSE"))
    return 1;
  bool saw_62_off = false, saw_64_on = false, saw_68_on = false;
  Item *item62 = slot_of(1).items.count(62) ? slot_of(1).items[62] : nullptr;
  Item *item64 = slot_of(1).items.count(64) ? slot_of(1).items[64] : nullptr;
  Item *item68 = slot_of(1).items.count(68) ? slot_of(1).items[68] : nullptr;
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_IsOffscreenPropertyId && ev.prov == (void *)item62 && !ev.was_b && ev.now_b) saw_62_off = true;
    if (ev.prop == UIA_IsOffscreenPropertyId && ev.prov == (void *)item64 && ev.was_b && !ev.now_b) saw_64_on = true;
    if (ev.prop == UIA_IsOffscreenPropertyId && ev.prov == (void *)item68 && ev.was_b && !ev.now_b) saw_68_on = true;
  }
  if (!saw_62_off || !saw_64_on || !saw_68_on)
    return fail("test 11e: incremental scroll must emit UIA_IsOffscreenPropertyId events for flipped children");
  g_test_listening = 0;

  // 11f. Collapsed 0-width root window (e.g., 0 DIP hidden sidebar) marks all elements offscreen and rejects hits.
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"0" + sep + L"800" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"90\n" +
      L"N" + sep + L"90" + sep + L"Button" + sep + sep + L"0" + sep + L"10" + sep + L"100" + sep + L"30" + sep +
      L"HiddenSidebarBtn" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"901" + sep + L"\n");
  if (expect_offscreen(1, 90, true, "test 11f: node inside 0-width root must report IsOffscreen=TRUE")) return 1;
  IRawElementProviderFragment *zero_root_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(10.0, 20.0, &zero_root_hit)) || zero_root_hit != NULL)
    return fail("test 11f: 0-width root must reject ElementProviderFromPoint hits");

  // 11g. Deferred flush: incremental scroll followed by full resend restoring the original tree
  //      before flush MUST drop stale pending IsOffscreen events and emit a structure invalidation.
  std::wstring base_defer_tree =
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"100" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"100\n" +
      L"N" + sep + L"100" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"101,102" + sep + sep + sep + L"0,0,200,100\n" +
      L"N" + sep + L"101" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"10" + sep +
      L"TopItem" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"911" + sep + L"\n" +
      L"N" + sep + L"102" + sep + L"Button" + sep + sep + L"0" + sep + L"105" + sep + L"100" + sep + L"10" + sep +
      L"BotItem" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"912" + sep + L"\n";
  send_tree(base_defer_tree);
  if (expect_offscreen(1, 101, false, "test 11g: TopItem starts onscreen")) return 1;
  if (expect_offscreen(1, 102, true, "test 11g: BotItem starts offscreen")) return 1;
  g_prop_events.clear();
  g_struct_events = 0;
  g_test_listening = 1;
  g_defer_flush = 1;
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"100" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"-20" + sep + L"200" + sep + L"200" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"101,102" + sep + sep + sep + L"0,0,200,100\n");
  send_tree(base_defer_tree);
  flush_deferred();
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_IsOffscreenPropertyId)
      return fail("test 11g: full resend before deferred flush must not dispatch stale IsOffscreen events");
  }
  if (g_struct_events < 1) return fail("test 11g: full resend must emit structure invalidation");
  g_defer_flush = 0;
  g_test_listening = 0;

  // 11h. Large offscreen burst (> 256 cached items) falls back to structure invalidation
  //      and MUST NOT starve subsequent Name notifications before flush.
  std::wstring burst_kids, burst_rows;
  for (int bid = 200; bid < 520; bid++) {
    if (bid > 200) burst_kids += L",";
    burst_kids += std::to_wstring(bid);
    burst_rows += L"N" + sep + std::to_wstring(bid) + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" +
                  sep + L"10" + sep + L"Row" + std::to_wstring(bid) + sep + sep + sep + sep + sep + sep + L"a" + sep +
                  std::to_wstring(1000 + bid) + sep + L"\n";
  }
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"100" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"199\n" +
      L"N" + sep + L"199" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"20" + sep +
      L"Holder" + sep + sep + sep + sep + sep + sep + sep + L"999" + sep + burst_kids + L"\n" + burst_rows);
  for (int bid = 200; bid < 520; bid++) {
    IRawElementProviderSimple *bs = simple_of(bid, 1);
    if (!bs) return fail("test 11h: failed to cache burst item");
    bs->Release();
  }
  g_prop_events.clear();
  g_struct_events = 0;
  g_test_listening = 1;
  g_defer_flush = 1;
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"199" + sep + L"Group" + sep + sep + L"0" + sep + L"120" + sep + L"200" + sep + L"20" + sep +
      L"Holder" + sep + sep + sep + sep + sep + sep + sep + L"999" + sep + burst_kids + L"\n");
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"200" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"10" + sep +
      L"RenamedRow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"1200" + sep + L"\n");
  flush_deferred();
  bool saw_rename = false;
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_NamePropertyId) saw_rename = true;
  }
  if (!saw_rename || g_struct_events < 1)
    return fail("test 11h: offscreen burst must fall back to structure invalidation without starving Name events");
  g_defer_flush = 0;
  g_test_listening = 0;

  // 11i. Malformed/edge inputs: disconnected cycle, root clip larger than window, and NaN wire clip width.
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"80" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"\n" +
      L"N" + sep + L"301" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"50" + sep + L"20" + sep +
      L"CycleA" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"931" + sep + L"302\n" +
      L"N" + sep + L"302" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"50" + sep + L"20" + sep +
      L"CycleB" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"932" + sep + L"301\n");
  if (expect_offscreen(1, 302, true, "test 11i: disconnected cyclic node must report IsOffscreen=TRUE")) return 1;
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"80" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"310" + sep + sep + sep + L"0,0,300,300\n" +
      L"N" + sep + L"310" + sep + L"Button" + sep + sep + L"0" + sep + L"90" + sep + L"50" + sep + L"10" + sep +
      L"PastWindow" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"933" + sep + L"\n");
  if (expect_offscreen(1, 310, true, "test 11i: root explicit clip must not expand past root window bounds"))
    return 1;
  IRawElementProviderFragment *past_win_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(10.0, 95.0, &past_win_hit)) || past_win_hit != NULL)
    return fail("test 11i: ElementProviderFromPoint must reject hits past root window bounds");
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"80" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"320\n" +
      L"N" + sep + L"320" + sep + L"ScrollArea" + sep + L"v" + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"80" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"321" + sep + sep + sep + L"0,0,nan,50\n" +
      L"N" + sep + L"321" + sep + L"Button" + sep + sep + L"0" + sep + L"2" + sep + L"50" + sep + L"10" + sep +
      L"NanClipChild" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"934" + sep + L"\n");
  if (expect_offscreen(1, 321, true, "test 11i: NaN wire clip width must fail closed as offscreen")) return 1;
  IRawElementProviderFragment *nan_clip_hit = NULL;
  if (FAILED(clip_root->ElementProviderFromPoint(10.0, 5.0, &nan_clip_hit)) || nan_clip_hit != NULL)
    return fail("test 11i: NaN wire clip width must reject ElementProviderFromPoint hits");

  // 11j. Full resend before deferred flush MUST preserve confirmed Name changes (A -> B, full confirms B)
  //      and cancel reverted Name changes (A -> B, full restores A).
  auto build_named_tree = [&](const std::wstring &label) {
    return L"T" + sep + L"1" + sep + L"0\n" +
           L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"100" + sep +
           sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"330\n" +
           L"N" + sep + L"330" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"20" + sep +
           label + sep + sep + sep + sep + sep + sep + L"a" + sep + L"940" + sep + L"\n";
  };
  send_tree(build_named_tree(L"Alpha"));
  IRawElementProviderSimple *s330 = simple_of(330, 1);
  if (!s330) return fail("test 11j: missing provider 330");
  s330->Release();
  g_prop_events.clear();
  g_struct_events = 0;
  g_test_listening = 1;
  g_defer_flush = 1;
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"330" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"20" + sep +
      L"Beta" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"940" + sep + L"\n");
  send_tree(build_named_tree(L"Beta"));
  flush_deferred();
  int confirm_name_events = 0;
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_NamePropertyId) confirm_name_events++;
  }
  if (confirm_name_events != 1 || g_struct_events < 1)
    return fail("test 11j: full resend confirming Beta must preserve Name=1 and emit Structure");
  g_prop_events.clear();
  g_struct_events = 0;
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"330" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"20" + sep +
      L"Gamma" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"940" + sep + L"\n");
  send_tree(build_named_tree(L"Beta"));
  flush_deferred();
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_NamePropertyId)
      return fail("test 11j: full resend restoring Beta must cancel reverted Name change");
  }
  g_defer_flush = 0;
  g_test_listening = 0;

  // 11k. Cumulative multi-batch offscreen updates before a single flush (3 x 200 = 600 > 256)
  //      must prune queued IsOffscreen notes and fall back to Structure without starving Name.
  std::wstring mb_groups, mb_rows, mb_leaves;
  for (int g = 1; g <= 3; g++) {
    if (g > 1) mb_groups += L",";
    mb_groups += std::to_wstring(400 + g);
    std::wstring gkids;
    for (int k = 0; k < 200; k++) {
      int lid = 1000 + g * 200 + k;
      if (k > 0) gkids += L",";
      gkids += std::to_wstring(lid);
      mb_leaves += L"N" + sep + std::to_wstring(lid) + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"80" +
                   sep + L"10" + sep + L"L" + std::to_wstring(lid) + sep + sep + sep + sep + sep + sep + L"a" + sep +
                   std::to_wstring(2000 + lid) + sep + L"\n";
    }
    mb_rows += L"N" + sep + std::to_wstring(400 + g) + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" +
               sep + L"10" + sep + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + gkids + L"\n";
  }
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"100" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + mb_groups + L"\n" + mb_rows + mb_leaves);
  for (int g = 1; g <= 3; g++) {
    for (int k = 0; k < 200; k++) {
      IRawElementProviderSimple *ls = simple_of(1000 + g * 200 + k, 1);
      if (!ls) return fail("test 11k: failed to cache leaf");
      ls->Release();
    }
  }
  g_prop_events.clear();
  g_struct_events = 0;
  g_test_listening = 1;
  g_defer_flush = 1;
  for (int g = 1; g <= 3; g++) {
    std::wstring gkids;
    for (int k = 0; k < 200; k++) {
      if (k > 0) gkids += L",";
      gkids += std::to_wstring(1000 + g * 200 + k);
    }
    send_tree(
        L"T" + sep + L"0" + sep + L"0\n" +
        L"N" + sep + std::to_wstring(400 + g) + sep + L"Group" + sep + sep + L"0" + sep + L"200" + sep + L"100" +
        sep + L"10" + sep + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + gkids + L"\n");
  }
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"1200" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"80" + sep + L"10" + sep +
      L"RenamedLeaf" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"3200" + sep + L"\n");
  flush_deferred();
  int mb_off = 0, mb_name = 0;
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_IsOffscreenPropertyId) mb_off++;
    if (ev.prop == UIA_NamePropertyId) mb_name++;
  }
  if (mb_off != 0 || mb_name != 1 || g_struct_events < 1)
    return fail("test 11k: cumulative offscreen burst must prune offscreen notes and preserve Name=1 + Structure");
  g_defer_flush = 0;
  g_test_listening = 0;

  // 11l. Dedicated offscreen queue: 256 offscreen changes + 4,096 Name changes before a single flush
  //      must deliver ALL 4,096 Name notifications AND 256 IsOffscreen notifications without contention.
  std::wstring off256_kids, off256_rows, nm4096_kids, nm4096_rows, nm4096_renamed;
  for (int i = 0; i < 256; i++) {
    int id = 5000 + i;
    if (i > 0) off256_kids += L",";
    off256_kids += std::to_wstring(id);
    off256_rows += L"N" + sep + std::to_wstring(id) + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"50" +
                   sep + L"10" + sep + L"O" + std::to_wstring(id) + sep + sep + sep + sep + sep + sep + L"a" + sep +
                   std::to_wstring(id) + sep + L"\n";
  }
  for (int i = 0; i < 4096; i++) {
    int id = 6000 + i;
    if (i > 0) nm4096_kids += L",";
    nm4096_kids += std::to_wstring(id);
    nm4096_rows += L"N" + sep + std::to_wstring(id) + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"50" +
                   sep + L"10" + sep + L"A" + std::to_wstring(id) + sep + sep + sep + sep + sep + sep + L"a" + sep +
                   std::to_wstring(id) + sep + L"\n";
    nm4096_renamed += L"N" + sep + std::to_wstring(id) + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep +
                      L"50" + sep + L"10" + sep + L"B" + std::to_wstring(id) + sep + sep + sep + sep + sep + sep +
                      L"a" + sep + std::to_wstring(id) + sep + L"\n";
  }
  send_tree(
      L"T" + sep + L"1" + sep + L"0\n" +
      L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"200" + sep + L"100" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"4998,4999\n" +
      L"N" + sep + L"4998" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"10" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + off256_kids + L"\n" +
      L"N" + sep + L"4999" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"10" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + nm4096_kids + L"\n" + off256_rows + nm4096_rows);
  for (int i = 0; i < 256; i++) {
    IRawElementProviderSimple *s = simple_of(5000 + i, 1);
    if (!s) return fail("test 11l: cache off256");
    s->Release();
  }
  for (int i = 0; i < 4096; i++) {
    IRawElementProviderSimple *s = simple_of(6000 + i, 1);
    if (!s) return fail("test 11l: cache nm4096");
    s->Release();
  }
  g_prop_events.clear();
  g_struct_events = 0;
  g_test_listening = 1;
  g_defer_flush = 1;
  send_tree(
      L"T" + sep + L"0" + sep + L"0\n" +
      L"N" + sep + L"4998" + sep + L"Group" + sep + sep + L"0" + sep + L"200" + sep + L"100" + sep + L"10" + sep +
      sep + sep + sep + sep + sep + sep + sep + L"0" + sep + off256_kids + L"\n");
  send_tree(L"T" + sep + L"0" + sep + L"0\n" + nm4096_renamed);
  flush_deferred();
  int q_off = 0, q_name = 0;
  for (const TestPropEvent &ev : g_prop_events) {
    if (ev.prop == UIA_IsOffscreenPropertyId) q_off++;
    if (ev.prop == UIA_NamePropertyId) q_name++;
  }
  if (q_off != 256 || q_name != 4096 || g_struct_events != 0)
    return fail("test 11l: 256 offscreen + 4096 Name changes must deliver 256 offscreen and all 4096 Names");
  g_defer_flush = 0;
  g_test_listening = 0;

  mb_a11y_forget(1);
  g_test_wid = 0;

  // 12. Headless embed A11y tree export & action dispatch (no HWND / no WM_GETOBJECT).
  {
    struct CapturedNode {
      int32_t id;
      int32_t parent_id;
      std::wstring role;
      std::wstring label;
      std::wstring value;
      double x, y, w, h;
      int32_t offscreen;
      int32_t controls_id;
    };
    static int32_t cap_wid = -1;
    static int32_t cap_focus = -1;
    static int cap_calls = 0;
    static std::vector<CapturedNode> cap_nodes;
    cap_wid = -1;
    cap_focus = -1;
    cap_calls = 0;
    cap_nodes.clear();
    auto on_embed_tree = [](int32_t wid, int32_t focused_id, const MbEmbedA11yNode *nodes, int32_t count) {
      cap_wid = wid;
      cap_focus = focused_id;
      cap_calls++;
      cap_nodes.clear();
      for (int32_t i = 0; i < count; i++) {
        cap_nodes.push_back(CapturedNode{
            nodes[i].id, nodes[i].parent_id,
            nodes[i].role ? nodes[i].role : L"",
            nodes[i].label ? nodes[i].label : L"",
            nodes[i].value ? nodes[i].value : L"",
            nodes[i].x, nodes[i].y, nodes[i].w, nodes[i].h,
            nodes[i].offscreen, nodes[i].controls_id});
      }
    };
    g_test_wid = 2;
    g_test_listening = 0;
    if (mb_host_a11y_on() != 0) return fail("test 12: a11y_on should be 0 before host_enabled");
    mb_embed_set_a11y_callback(on_embed_tree);
    mb_embed_set_a11y_enabled(2, 1);
    if (mb_host_a11y_on() != 1) return fail("test 12: a11y_on should be 1 when host_enabled (even with listening=0)");

    // Build a headless tree with a ScrollArea, a virtual ('v') offset wrapper,
    // an onscreen button, an offscreen button (scrolled below ScrollArea),
    // a disabled button, and an editable TextField.
    send_tree(
        L"T" + sep + L"1" + sep + L"23\n" +
        L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"240" + sep + L"120" + sep +
        sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20,25,26\n" +
        L"N" + sep + L"20" + sep + L"ScrollArea" + sep + sep + L"10" + sep + L"20" + sep + L"200" + sep + L"60" + sep +
        L"Tabs" + sep + sep + sep + sep + sep + sep + sep + L"200" + sep + L"21\n" +
        L"N" + sep + L"21" + sep + L"Group" + sep + L"v" + sep + L"5" + sep + L"4" + sep + L"200" + sep + L"200" + sep +
        sep + sep + sep + sep + sep + sep + sep + L"201" + sep + L"22,23,24\n" +
        L"N" + sep + L"22" + sep + L"Button" + sep + L"f" + sep + L"0" + sep + L"0" + sep + L"180" + sep + L"28" + sep +
        L"Visible Tab" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"202" + sep + L"\n" +
        L"N" + sep + L"23" + sep + L"Button" + sep + L"f" + sep + L"0" + sep + L"100" + sep + L"180" + sep + L"28" + sep +
        L"Offscreen Tab" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"203" + sep + L"\n" +
        L"N" + sep + L"24" + sep + L"Button" + sep + L"d" + sep + L"0" + sep + L"30" + sep + L"180" + sep + L"20" + sep +
        L"Disabled Btn" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"204" + sep + L"\n" +
        L"N" + sep + L"25" + sep + L"TextField" + sep + L"f" + sep + L"10" + sep + L"85" + sep + L"180" + sep + L"28" + sep +
        L"Filter" + sep + L"abc" + sep + sep + sep + sep + sep + L"ft" + sep + L"205" + sep + L"\n" +
        L"N" + sep + L"26" + sep + L"Button" + sep + L"e" + sep + L"195" + sep + L"85" + sep + L"24" + sep + L"24" + sep +
        L"Folder" + sep + sep + sep + sep + sep + sep + L"ae" + sep + L"206" + sep + L"" + sep + L"20\n");

    if (cap_calls != 1 || cap_wid != 2 || cap_focus != 23)
      return fail("test 12: expected 1 embed callback on wid=2 with focus=23");
    // Virtual node 21 must be flattened out -> 6 non-virtual nodes (20, 22, 23, 24, 25, 26)
    if (cap_nodes.size() != 6) return fail("test 12: expected 6 non-virtual nodes", (long)cap_nodes.size());
    // Node 22: parent flattened to 20, coordinates accumulated (10+5, 20+4) = (15, 24), onscreen (offscreen=0)
    if (cap_nodes[1].id != 22 || cap_nodes[1].parent_id != 20 || cap_nodes[1].x != 15.0 || cap_nodes[1].y != 24.0 ||
        cap_nodes[1].offscreen != 0 || cap_nodes[1].label != L"Visible Tab")
      return fail("test 12: node 22 flattened parent/coords/onscreen mismatch");
    // Node 23: scrolled to y = 20+4+100 = 124 (outside ScrollArea [20, 80]) -> offscreen=1
    if (cap_nodes[2].id != 23 || cap_nodes[2].parent_id != 20 || cap_nodes[2].y != 124.0 || cap_nodes[2].offscreen != 1)
      return fail("test 12: node 23 offscreen clipping mismatch");
    // Node 26: controls_id resolved to 20
    if (cap_nodes[5].id != 26 || cap_nodes[5].controls_id != 20)
      return fail("test 12: node 26 controls_id mismatch");

    // Action dispatch & guardrails
    g_posted.clear();
    if (mb_embed_a11y_action(2, 22, "activate") != 1) return fail("test 12: activate node 22 must succeed");
    if (mb_embed_a11y_action(2, 20, "activate") != 0) return fail("test 12: non-activatable ScrollArea 20 must reject activate");
    if (mb_embed_a11y_action(2, 24, "activate") != 0) return fail("test 12: disabled node 24 must reject activate");
    if (mb_embed_a11y_action(2, 21, "activate") != 0) return fail("test 12: virtual node 21 must reject activate");
    if (mb_embed_a11y_action(2, 22, "bogus") != 0) return fail("test 12: unknown action must be rejected");
    if (mb_embed_a11y_action(2, 26, "expand") != 1) return fail("test 12: expand node 26 must succeed");
    const uint16_t hi_u16[2] = {L'H', L'i'};
    if (mb_embed_a11y_set_text(2, 25, hi_u16, 2) != 1) return fail("test 12: set_text on TextField 25 must succeed");
    if (mb_embed_a11y_set_text(2, 25, NULL, 0) != 1) return fail("test 12: empty set_text on TextField 25 must succeed");
    if (mb_embed_a11y_set_text(2, 22, hi_u16, 2) != 0) return fail("test 12: set_text on non-editable Button 22 must fail");
    if (g_posted.size() != 4 ||
        g_posted[0] != "a11y:{\"id\":202,\"wid\":2,\"action\":\"activate\"}" ||
        g_posted[1] != "a11y:{\"id\":206,\"wid\":2,\"action\":\"expand\"}" ||
        g_posted[2] != "a11y:{\"id\":205,\"wid\":2,\"action\":\"set_text\",\"text\":\"Hi\"}" ||
        g_posted[3] != "a11y:{\"id\":205,\"wid\":2,\"action\":\"set_text\",\"text\":\"\"}")
      return fail("test 12: posted a11y action payloads mismatch");

    // Forgetting wid=2 emits empty snapshot and turns off host_enabled (even if callback tries to re-enable or re-enter WM_GETOBJECT!)
    static int cap_reenter_rc = -1;
    static intptr_t cap_reenter_res = -1;
    static int cap_reenter_wake_delta = -1;
    cap_reenter_rc = -1;
    cap_reenter_res = -1;
    cap_reenter_wake_delta = -1;
    mb_embed_set_a11y_callback([](int32_t wid, int32_t focused_id, const MbEmbedA11yNode *nodes, int32_t count) {
      cap_wid = wid;
      cap_focus = focused_id;
      cap_calls++;
      cap_nodes.clear();
      for (int32_t i = 0; i < count; i++) {
        cap_nodes.push_back(CapturedNode{
            nodes[i].id, nodes[i].parent_id,
            nodes[i].role ? nodes[i].role : L"",
            nodes[i].label ? nodes[i].label : L"",
            nodes[i].value ? nodes[i].value : L"",
            nodes[i].x, nodes[i].y, nodes[i].w, nodes[i].h,
            nodes[i].offscreen, nodes[i].controls_id});
      }
      if (count == 0) {
        // Nested forget + re-enable + WM_GETOBJECT re-entry inside forget callback must stay idempotent and blocked.
        mb_a11y_forget(wid);
        mb_embed_set_a11y_enabled(wid, 1);
        int prev_wid = g_test_wid;
        int wakes_before = g_test_wakes;
        g_test_wid = wid;
        cap_reenter_res = 99;
        cap_reenter_rc = mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &cap_reenter_res);
        cap_reenter_wake_delta = g_test_wakes - wakes_before;
        g_test_wid = prev_wid;
      }
    });
    // Replacing callback on an already-enabled static window immediately delivers the current snapshot!
    if (cap_calls != 2 || cap_nodes.size() != 6)
      return fail("test 12: replacing callback must immediately deliver snapshot for enabled static window");

    // Late callback registration: enable + send tree with NULL callback, then register callback -> delivers full tree.
    mb_a11y_forget(2);
    if (cap_calls != 3 || cap_wid != 2 || cap_focus != 0 || !cap_nodes.empty() || mb_host_a11y_on() != 0)
      return fail("test 12: forget must emit empty snapshot once and block nested forget + re-entrant re-enable");
    if (cap_reenter_rc != 0 || cap_reenter_res != 99 || cap_reenter_wake_delta != 0 || slot_of(2).root != NULL ||
        slot_of(2).asked || slot_of(2).has_query_ms || slot_of(2).last_query_ms != 0 || slot_of(2).tree_active ||
        slot_of(2).wake_pending)
      return fail("test 12: re-entrant mb_a11y_object during forget must return 0 and leave slot cleared");

    mb_embed_set_a11y_callback(NULL);
    mb_embed_set_a11y_enabled(2, 1);
    // Include an unreachable orphan node 99, a state-only expandable 27 (no e/c/a action),
    // an expand-only 28, a collapse-only expanded 29, and a TextField 30 with an embedded NUL value.
    std::wstring nul_val(L"A");
    nul_val.push_back(L'\0');
    nul_val.push_back(L'Z');
    send_tree(
        L"T" + sep + L"1" + sep + L"27\n" +
        L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"240" + sep + L"120" + sep +
        sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"27,28,29,30\n" +
        L"N" + sep + L"27" + sep + L"Button" + sep + L"e" + sep + L"0" + sep + L"0" + sep + L"40" + sep + L"20" + sep +
        L"StateOnly" + sep + sep + sep + sep + sep + sep + sep + L"301" + sep + L"" + sep + L"99\n" +
        L"N" + sep + L"28" + sep + L"Button" + sep + L"e" + sep + L"0" + sep + L"20" + sep + L"40" + sep + L"20" + sep +
        L"ExpandOnly" + sep + sep + sep + sep + sep + sep + L"e" + sep + L"302" + sep + L"\n" +
        L"N" + sep + L"29" + sep + L"Button" + sep + L"eE" + sep + L"0" + sep + L"40" + sep + L"40" + sep + L"20" + sep +
        L"CollapseOnly" + sep + sep + sep + sep + sep + sep + L"c" + sep + L"303" + sep + L"\n" +
        L"N" + sep + L"30" + sep + L"TextField" + sep + L"f" + sep + L"0" + sep + L"60" + sep + L"80" + sep + L"20" + sep +
        L"Input" + sep + nul_val + sep + sep + sep + sep + sep + L"ft" + sep + L"304" + sep + L"\n" +
        L"N" + sep + L"99" + sep + L"Button" + sep + sep + L"0" + sep + L"80" + sep + L"40" + sep + L"20" + sep +
        L"Orphan" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"399" + sep + L"\n");
    // Before any callback is registered, actions/set_text MUST be rejected!
    if (mb_embed_a11y_set_text(2, 30, hi_u16, 2) != 0 || mb_embed_a11y_action(2, 28, "expand") != 0)
      return fail("test 12: actions/set_text must be rejected before snapshot delivery");

    static int32_t cap_val_len = -1;
    static std::wstring cap_val_exact;
    cap_val_len = -1;
    cap_val_exact.clear();
    cap_calls = 0;
    cap_nodes.clear();
    mb_embed_set_a11y_callback([](int32_t wid, int32_t focused_id, const MbEmbedA11yNode *nodes, int32_t count) {
      cap_wid = wid;
      cap_focus = focused_id;
      cap_calls++;
      cap_nodes.clear();
      for (int32_t i = 0; i < count; i++) {
        if (nodes[i].id == 30) {
          cap_val_len = nodes[i].value_len;
          cap_val_exact.assign(nodes[i].value, (size_t)nodes[i].value_len);
        }
        cap_nodes.push_back(CapturedNode{
            nodes[i].id, nodes[i].parent_id,
            nodes[i].role ? nodes[i].role : L"",
            nodes[i].label ? nodes[i].label : L"",
            nodes[i].value ? nodes[i].value : L"",
            nodes[i].x, nodes[i].y, nodes[i].w, nodes[i].h,
            nodes[i].offscreen, nodes[i].controls_id});
      }
    });
    if (cap_calls != 1 || cap_nodes.size() != 4)
      return fail("test 12: late callback registration must immediately deliver 4 reachable nodes");
    if (cap_val_len != 3 || cap_val_exact != nul_val)
      return fail("test 12: value_len must preserve embedded NUL code units (A\\0Z)");
    if (cap_nodes[0].id != 27 || cap_nodes[0].controls_id != 0)
      return fail("test 12: controls_id pointing to unreachable orphan 99 must be clamped to 0");

    // Unreachable orphan 99 must reject action; state-only 27 rejects expand AND activate;
    // expand-only 28 allows expand & idempotent collapse; collapse-only expanded 29 allows collapse & idempotent expand;
    // lone surrogate replaced with U+FFFD.
    g_posted.clear();
    if (mb_embed_a11y_action(2, 99, "activate") != 0) return fail("test 12: unreachable orphan 99 must reject action");
    if (mb_embed_a11y_action(2, 27, "expand") != 0) return fail("test 12: state-only expandable 27 must reject expand");
    if (mb_embed_a11y_action(2, 27, "activate") != 0) return fail("test 12: state-only expandable 27 must reject activate");
    if (mb_embed_a11y_action(2, 27, "collapse") != 1) return fail("test 12: already-collapsed 27 collapse is idempotent");
    if (mb_embed_a11y_action(2, 28, "expand") != 1) return fail("test 12: expand-only 28 must allow expand");
    if (mb_embed_a11y_action(2, 29, "expand") != 1) return fail("test 12: already-expanded 29 expand is idempotent");
    if (mb_embed_a11y_action(2, 29, "collapse") != 1) return fail("test 12: collapse-only 29 must allow collapse");
    const uint16_t lone_surr[2] = {0xD800, L'x'};
    if (mb_embed_a11y_set_text(2, 30, lone_surr, 2) != 1) return fail("test 12: lone surrogate set_text must succeed");
    if (g_posted.size() != 3 ||
        g_posted[0] != "a11y:{\"id\":302,\"wid\":2,\"action\":\"expand\"}" ||
        g_posted[1] != "a11y:{\"id\":303,\"wid\":2,\"action\":\"collapse\"}" ||
        g_posted[2] != "a11y:{\"id\":304,\"wid\":2,\"action\":\"set_text\",\"text\":\"\xEF\xBF\xBDx\"}")
      return fail("test 12: R2 expand/collapse/surrogate payloads mismatch");

    // Unregistering callback rejects further embed actions/set_text immediately.
    mb_embed_set_a11y_callback(NULL);
    if (mb_embed_a11y_action(2, 28, "expand") != 0 || mb_embed_a11y_set_text(2, 30, hi_u16, 2) != 0)
      return fail("test 12: NULL callback must block embed action/set_text");

    // Callback replacement during multi-window replay delivers each enabled window exactly once to B.
    g_test_wid = 3;
    mb_embed_set_a11y_enabled(3, 1);
    send_tree(
        L"T" + sep + L"1" + sep + L"0\n" +
        L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"50" + sep +
        sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"40\n" +
        L"N" + sep + L"40" + sep + L"Button" + sep + sep + L"0" + sep + L"0" + sep + L"40" + sep + L"20" + sep +
        L"W3" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"401" + sep + L"\n");
    static int b_wid2 = 0, b_wid3 = 0;
    b_wid2 = b_wid3 = 0;
    static mb_embed_a11y_tree_fn cb_b = [](int32_t wid, int32_t, const MbEmbedA11yNode *, int32_t) {
      if (wid == 2) b_wid2++;
      if (wid == 3) b_wid3++;
    };
    mb_embed_set_a11y_callback([](int32_t, int32_t, const MbEmbedA11yNode *, int32_t) {
      mb_embed_set_a11y_callback(cb_b);
    });
    if (b_wid2 != 1 || b_wid3 != 1)
      return fail("test 12: callback replacement during replay must deliver wid=2 and wid=3 once each");

    mb_a11y_forget(2);
    mb_a11y_forget(3);
    mb_embed_set_a11y_callback(NULL);
    g_test_wid = 0;
  }

  // test 13: Tree / TreeItem / Grid roles, aria-roledescription as the localized control type, aria-current as an ARIA
  // property
  {
    g_test_wid = 0;
    send_tree(
        L"T" + sep + L"1" + sep + L"0\n" +
        L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep + L"50" + sep +
        sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"60,61\n" +
        L"N" + sep + L"60" + sep + L"TreeItem" + sep + L"s" + sep + L"0" + sep + L"0" + sep + L"40" + sep + L"20" + sep +
        L"src" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"600" + sep + sep + sep + sep + sep + L"folder" +
        sep + L"page\n" +
        L"N" + sep + L"61" + sep + L"Grid" + sep + sep + L"0" + sep + L"20" + sep + L"40" + sep + L"20" + sep +
        L"December" + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"\n");
    IRawElementProviderSimple *item = simple_of(60, 0);
    IRawElementProviderSimple *grid = simple_of(61, 0);
    if (!item || !grid) return fail("test 13: tree item and grid fragments");
    VARIANT v;
    VariantInit(&v);
    if (FAILED(item->GetPropertyValue(UIA_ControlTypePropertyId, &v)) || v.vt != VT_I4 || v.lVal != UIA_TreeItemControlTypeId)
      return fail("test 13: TreeItem control type", v.lVal);
    VariantClear(&v);
    if (FAILED(grid->GetPropertyValue(UIA_ControlTypePropertyId, &v)) || v.vt != VT_I4 || v.lVal != UIA_DataGridControlTypeId)
      return fail("test 13: Grid control type", v.lVal);
    VariantClear(&v);
    if (FAILED(item->GetPropertyValue(UIA_LocalizedControlTypePropertyId, &v)) || v.vt != VT_BSTR ||
        std::wstring(v.bstrVal) != L"folder")
      return fail("test 13: roledescription as LocalizedControlType");
    VariantClear(&v);
    if (FAILED(item->GetPropertyValue(UIA_AriaPropertiesPropertyId, &v)) || v.vt != VT_BSTR ||
        std::wstring(v.bstrVal) != L"current=page")
      return fail("test 13: current as AriaProperties");
    VariantClear(&v);
    if (FAILED(grid->GetPropertyValue(UIA_AriaPropertiesPropertyId, &v)) || v.vt != VT_EMPTY)
      return fail("test 13: no current, no AriaProperties");
    VariantClear(&v);
    // an update changing only the role description and current tells both properties changed (to a window a reader
    // has asked for: its root made, as mb_a11y_object makes it)
    if (!slot_of(0).root) slot_of(0).root = new Root(0, slot_of(0).generation);
    g_prop_events.clear();
    g_test_listening = 1;
    send_tree(
        L"T" + sep + L"0" + sep + L"0\n" +
        L"N" + sep + L"60" + sep + L"TreeItem" + sep + L"s" + sep + L"0" + sep + L"0" + sep + L"40" + sep + L"20" + sep +
        L"src" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"600" + sep + sep + sep + sep + sep + L"package" +
        sep + L"step\n");
    flush_deferred();
    bool told_type = false, told_aria = false;
    for (const TestPropEvent &ev : g_prop_events) {
      if (ev.prop == UIA_LocalizedControlTypePropertyId) told_type = true;
      if (ev.prop == UIA_AriaPropertiesPropertyId) told_aria = true;
    }
    g_test_listening = 0;
    if (!told_type) return fail("test 13: a role description change raises LocalizedControlType changed");
    if (!told_aria) return fail("test 13: a current change raises AriaProperties changed");
    // the same, told by an update whose flush waits and a whole resend coming before it: the full resend reconciles
    // what waits, and keeps both notes
    {
      auto tree_with = [&sep](const std::wstring &desc, const std::wstring &cur, bool full) {
        std::wstring head = L"T" + sep + (full ? L"1" : L"0") + sep + L"0\n";
        std::wstring root = L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"100" + sep +
                            L"50" + sep + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"60,61\n";
        std::wstring item = L"N" + sep + L"60" + sep + L"TreeItem" + sep + L"s" + sep + L"0" + sep + L"0" + sep + L"40" +
                            sep + L"20" + sep + L"src" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"600" + sep +
                            sep + sep + sep + sep + desc + sep + cur + L"\n";
        std::wstring grid = L"N" + sep + L"61" + sep + L"Grid" + sep + sep + L"0" + sep + L"20" + sep + L"40" + sep +
                            L"20" + sep + L"December" + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"\n";
        return full ? head + root + item + grid : head + item;
      };
      g_prop_events.clear();
      g_test_listening = 1;
      g_defer_flush = 1;
      send_tree(tree_with(L"crate", L"date", false));
      send_tree(tree_with(L"crate", L"date", true));
      flush_deferred();
      g_defer_flush = 0;
      bool kept_type = false, kept_aria = false;
      for (const TestPropEvent &ev : g_prop_events) {
        if (ev.prop == UIA_LocalizedControlTypePropertyId) kept_type = true;
        if (ev.prop == UIA_AriaPropertiesPropertyId) kept_aria = true;
      }
      g_test_listening = 0;
      if (!kept_type) return fail("test 13: a full resend before the flush keeps the LocalizedControlType note");
      if (!kept_aria) return fail("test 13: a full resend before the flush keeps the AriaProperties note");
    }
    item->Release();
    grid->Release();
  }

  // test 14: aria-haspopup as an ARIA property, beside aria-current, told as it comes, changes and goes
  {
    g_test_wid = 0;
    auto line = [&sep](const std::wstring &cur, const std::wstring &pop) {
      return L"N" + sep + L"70" + sep + L"Button" + sep + L"e" + sep + L"0" + sep + L"0" + sep + L"40" + sep + L"20" + sep +
             L"More" + sep + sep + sep + sep + sep + sep + L"a" + sep + L"700" + sep + sep + sep + sep + sep + sep + cur + sep + pop +
             L"\n";
    };
    send_tree(L"T" + sep + L"1" + sep + L"0\n" + L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep +
              L"100" + sep + L"50" + sep + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"70\n" + line(L"", L"menu"));
    IRawElementProviderSimple *btn = simple_of(70, 0);
    if (!btn) return fail("test 14: the button's fragment");
    VARIANT v;
    VariantInit(&v);
    if (FAILED(btn->GetPropertyValue(UIA_AriaPropertiesPropertyId, &v)) || v.vt != VT_BSTR ||
        wcscmp(v.bstrVal, L"haspopup=menu") != 0)
      return fail("test 14: haspopup as AriaProperties");
    VariantClear(&v);
    if (!slot_of(0).root) slot_of(0).root = new Root(0, slot_of(0).generation);
    g_prop_events.clear();
    g_test_listening = 1;
    send_tree(L"T" + sep + L"0" + sep + L"0\n" + line(L"page", L"dialog"));
    flush_deferred();
    bool told = false;
    for (const TestPropEvent &ev : g_prop_events)
      if (ev.prop == UIA_AriaPropertiesPropertyId) told = true;
    if (!told) return fail("test 14: a haspopup change raises AriaProperties changed");
    if (FAILED(btn->GetPropertyValue(UIA_AriaPropertiesPropertyId, &v)) || v.vt != VT_BSTR ||
        wcscmp(v.bstrVal, L"current=page;haspopup=dialog") != 0)
      return fail("test 14: current and haspopup, `;` between them");
    VariantClear(&v);
    g_prop_events.clear();
    send_tree(L"T" + sep + L"0" + sep + L"0\n" + line(L"", L""));
    flush_deferred();
    told = false;
    for (const TestPropEvent &ev : g_prop_events)
      if (ev.prop == UIA_AriaPropertiesPropertyId) told = true;
    g_test_listening = 0;
    if (!told) return fail("test 14: haspopup gone raises AriaProperties changed");
    if (FAILED(btn->GetPropertyValue(UIA_AriaPropertiesPropertyId, &v)) || v.vt != VT_EMPTY)
      return fail("test 14: none said, no AriaProperties");
    VariantClear(&v);
    btn->Release();
  }

  // test 15: pull-only UIA clients (UiaClientsAreListening() == 0) still build & read the tree while active,
  //          emit zero UIA events, renew the idle TTL on provider queries, sleep after kA11yPullIdleMs,
  //          preserve listener-connected residency, and clear query state on mb_a11y_forget.
  {
    mb_a11y_forget(0);
    mb_a11y_forget(1);
    g_test_wid = 0;
    g_test_listening = 0;
    g_test_now_ms = 0;
    g_test_wakes = 0;
    g_prop_events.clear();
    g_struct_events = 0;
    g_uia_events = 0;

    auto pull_tree = [&sep](const std::wstring &label, int focus_id) {
      return L"T" + sep + L"1" + sep + std::to_wstring(focus_id) + L"\n" +
             L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"300" + sep + L"200" + sep +
             sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"80\n" +
             L"N" + sep + L"80" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"20" + sep + L"100" + sep +
             L"30" + sep + label + sep + sep + sep + sep + sep + sep + L"af" + sep + L"800" + sep + L"\n";
    };

    // Non-UIA WM_GETOBJECT lParam must not activate the slot or wake the app.
    intptr_t raw_res = 0;
    if (mb_a11y_object(NULL, 0, 0, &raw_res) != 0)
      return fail("test 15: non-UIA WM_GETOBJECT must return 0");
    if (mb_host_a11y_on() != 0 || g_test_wakes != 0)
      return fail("test 15: non-UIA WM_GETOBJECT must leave a11y_on=0 and wakes=0");

    // 15a. WM_GETOBJECT(UiaRootObjectId) at timestamp 0 with listening=0 activates tree generation and wakes once;
    //      repeat queries before the woken frame checks a11y_on() coalesce without extra wakes.
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1 || raw_res != 1)
      return fail("test 15a: WM_GETOBJECT(UiaRootObjectId) must return 1");
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1 || g_test_wakes != 1)
      return fail("test 15a: repeated WM_GETOBJECT before frame must coalesce wake");
    if (mb_host_a11y_on() != 1 || g_test_wakes != 1)
      return fail("test 15a: WM_GETOBJECT with listening=0 must turn a11y_on=1 and wake once");

    // Multi-window isolation: wid=0 query must not enable wid=1.
    g_test_wid = 1;
    if (mb_host_a11y_on() != 0)
      return fail("test 15a: wid=0 WM_GETOBJECT must not enable wid=1");
    g_test_wid = 0;

    // Tree updates build the live tree and stay readable, while emitting zero UIA events when listening=0.
    send_tree(pull_tree(L"FirstLabel", 80));
    send_tree(
        L"T" + sep + L"0" + sep + L"80\n" +
        L"N" + sep + L"80" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"20" + sep + L"100" + sep +
        L"30" + sep + L"UpdatedLabel" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"800" + sep + L"\n");
    flush_deferred();
    if (!g_prop_events.empty() || g_struct_events != 0 || g_uia_events != 0)
      return fail("test 15a: listening=0 must raise zero UIA prop/struct/automation events");

    Root *pull_root = slot_of(0).root;
    if (!pull_root) return fail("test 15a: mb_a11y_object must create Root");
    pull_root->AddRef();
    IRawElementProviderFragment *child = NULL;
    if (FAILED(pull_root->Navigate(NavigateDirection_FirstChild, &child)) || !child)
      return fail("test 15a: Root::Navigate must return button 80 while listening=0");
    IRawElementProviderSimple *child_s = NULL;
    if (FAILED(child->QueryInterface(IID_PPV_ARGS(&child_s))) || !child_s)
      return fail("test 15a: child must implement IRawElementProviderSimple");
    // Update cached item's name and focus while listening=0: readable via provider, zero UIA events broadcast.
    send_tree(
        L"T" + sep + L"0" + sep + L"0\n" +
        L"N" + sep + L"80" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"20" + sep + L"100" + sep +
        L"30" + sep + L"CachedLabel" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"800" + sep + L"\n");
    send_tree(
        L"T" + sep + L"0" + sep + L"80\n" +
        L"N" + sep + L"80" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"20" + sep + L"100" + sep +
        L"30" + sep + L"UpdatedLabel" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"800" + sep + L"\n");
    flush_deferred();
    if (!g_prop_events.empty() || g_struct_events != 0 || g_uia_events != 0)
      return fail("test 15a: cached-item updates while listening=0 must raise zero UIA events");
    VARIANT name_v;
    VariantInit(&name_v);
    if (FAILED(child_s->GetPropertyValue(UIA_NamePropertyId, &name_v)) || name_v.vt != VT_BSTR ||
        wcscmp(name_v.bstrVal, L"UpdatedLabel") != 0)
      return fail("test 15a: pull-only client must read UpdatedLabel while listening=0");
    VariantClear(&name_v);

    // 15b. Idle TTL boundary: stays 1 up to kA11yPullIdleMs - 1, drops to 0 at kA11yPullIdleMs.
    g_test_now_ms = kA11yPullIdleMs - 1;
    if (mb_host_a11y_on() != 1)
      return fail("test 15b: a11y_on must remain 1 at kA11yPullIdleMs - 1");
    g_test_now_ms = kA11yPullIdleMs;
    if (mb_host_a11y_on() != 0)
      return fail("test 15b: a11y_on must drop to 0 at kA11yPullIdleMs without new queries");

    // 15c. Querying after idle expiry wakes the app and restores a11y_on=1.
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1)
      return fail("test 15c: re-query WM_GETOBJECT must return 1");
    if (mb_host_a11y_on() != 1 || g_test_wakes != 2)
      return fail("test 15c: WM_GETOBJECT after expiry must restore a11y_on=1 and wake again");

    // Renewing before expiry via Navigate, GetPropertyValue, ElementProviderFromPoint, GetFocus,
    // get_BoundingRectangle, and GetPatternProvider keeps a11y_on=1 past the previous deadline
    // without extra wakes, using a strictly monotonic clock.
    uint64_t anchor = g_test_now_ms;
    auto check_renewal = [&](const char *label, auto &&query_fn) -> int {
      uint64_t query_at = anchor + kA11yPullIdleMs - 1000;
      uint64_t old_deadline = anchor + kA11yPullIdleMs;
      g_test_now_ms = query_at;
      if (query_fn() != 0) return fail(label);
      g_test_now_ms = old_deadline;
      if (mb_host_a11y_on() != 1 || g_test_wakes != 2) return fail(label);
      anchor = query_at;
      return 0;
    };

    if (check_renewal("test 15c: Item::Navigate must renew TTL without extra wake", [&]() {
          IRawElementProviderFragment *parent_f = NULL;
          if (FAILED(child->Navigate(NavigateDirection_Parent, &parent_f)) || !parent_f) return 1;
          parent_f->Release();
          return 0;
        }))
      return 1;
    if (check_renewal("test 15c: Item::GetPropertyValue must renew TTL without extra wake", [&]() {
          VariantInit(&name_v);
          HRESULT hr = child_s->GetPropertyValue(UIA_NamePropertyId, &name_v);
          VariantClear(&name_v);
          return FAILED(hr) ? 1 : 0;
        }))
      return 1;
    if (check_renewal("test 15c: Root::ElementProviderFromPoint must renew TTL without extra wake", [&]() {
          IRawElementProviderFragment *pt_hit = NULL;
          if (FAILED(pull_root->ElementProviderFromPoint(25.0, 30.0, &pt_hit)) || !pt_hit) return 1;
          pt_hit->Release();
          return 0;
        }))
      return 1;
    if (check_renewal("test 15c: Root::GetFocus must renew TTL without extra wake", [&]() {
          IRawElementProviderFragment *foc_f = NULL;
          if (FAILED(pull_root->GetFocus(&foc_f)) || !foc_f) return 1;
          foc_f->Release();
          return 0;
        }))
      return 1;
    if (check_renewal("test 15c: Item::get_BoundingRectangle must renew TTL without extra wake", [&]() {
          UiaRect br = {};
          return FAILED(child->get_BoundingRectangle(&br)) ? 1 : 0;
        }))
      return 1;
    if (check_renewal("test 15c: Item::GetPatternProvider must renew TTL without extra wake", [&]() {
          IUnknown *inv_unk = NULL;
          if (FAILED(child_s->GetPatternProvider(UIA_InvokePatternId, &inv_unk)) || !inv_unk) return 1;
          inv_unk->Release();
          return 0;
        }))
      return 1;

    // Provider method query after expiry wakes and re-activates the slot too.
    g_test_now_ms = anchor + kA11yPullIdleMs;
    if (mb_host_a11y_on() != 0)
      return fail("test 15c: a11y_on must expire again after last renewal");
    VariantInit(&name_v);
    if (FAILED(child_s->GetPropertyValue(UIA_NamePropertyId, &name_v)) || name_v.vt != VT_BSTR)
      return fail("test 15c: GetPropertyValue after expiry failed");
    VariantClear(&name_v);
    if (mb_host_a11y_on() != 1 || g_test_wakes != 3)
      return fail("test 15c: provider query after expiry must restore a11y_on=1 and wake");

    // 15d. Event listener (listening=1) connecting after pull TTL expiry must wake from both WM_GETOBJECT
    //      and retained provider entrypoints, stay active past TTL, deliver events, and sleep once listening=0.
    g_test_now_ms += kA11yPullIdleMs;
    if (mb_host_a11y_on() != 0)
      return fail("test 15d: a11y_on must expire before simulating late listener attach");
    g_test_listening = 1;
    int wakes_before_listen_obj = g_test_wakes;
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1 ||
        g_test_wakes != wakes_before_listen_obj + 1)
      return fail("test 15d: WM_GETOBJECT after expiry with listening=1 must wake the app");
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1 ||
        g_test_wakes != wakes_before_listen_obj + 1)
      return fail("test 15d: repeat WM_GETOBJECT before frame must coalesce wake");
    g_test_now_ms += kA11yPullIdleMs * 5;
    if (mb_host_a11y_on() != 1)
      return fail("test 15d: listening=1 must keep a11y_on=1 past pull idle TTL");
    g_prop_events.clear();
    send_tree(
        L"T" + sep + L"0" + sep + L"80\n" +
        L"N" + sep + L"80" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"20" + sep + L"100" + sep +
        L"30" + sep + L"ListenerLabel" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"800" + sep + L"\n");
    flush_deferred();
    if (g_prop_events.empty())
      return fail("test 15d: listening=1 must still deliver UIA property events");
    g_test_listening = 0;
    if (mb_host_a11y_on() != 0)
      return fail("test 15d: listening=0 after expired pull TTL must immediately drop a11y_on to 0");

    // Existing retained provider entrypoint when listening=1 attaches after TTL expiry must also wake once.
    g_test_listening = 1;
    int wakes_before_listen_prov = g_test_wakes;
    VariantInit(&name_v);
    if (FAILED(child_s->GetPropertyValue(UIA_NamePropertyId, &name_v)) || name_v.vt != VT_BSTR)
      return fail("test 15d: retained provider GetPropertyValue with listening=1 failed");
    VariantClear(&name_v);
    if (g_test_wakes != wakes_before_listen_prov + 1)
      return fail("test 15d: retained provider query after expiry with listening=1 must wake the app");
    IRawElementProviderFragment *coalesced_child = NULL;
    if (FAILED(pull_root->Navigate(NavigateDirection_FirstChild, &coalesced_child)) || !coalesced_child)
      return fail("test 15d: Root::Navigate during pending wake failed");
    coalesced_child->Release();
    if (g_test_wakes != wakes_before_listen_prov + 1)
      return fail("test 15d: repeat provider query before frame must coalesce wake");
    if (mb_host_a11y_on() != 1)
      return fail("test 15d: a11y_on must be 1 with listening=1");
    g_test_listening = 0;
    g_test_now_ms += kA11yPullIdleMs;
    if (mb_host_a11y_on() != 0)
      return fail("test 15d: a11y_on must sleep once listening=0 and renewed TTL elapsed");

    // 15e. mb_a11y_forget clears asked, has_query_ms, and last_query_ms; stale refs must not re-activate or wake.
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1 || mb_host_a11y_on() != 1)
      return fail("test 15e: re-enable before forget failed");
    int wakes_before_forget = g_test_wakes;
    mb_a11y_forget(0);
    if (mb_host_a11y_on() != 0)
      return fail("test 15e: mb_a11y_forget must clear asked and pull-query timestamp");
    VariantInit(&name_v);
    if (child_s->GetPropertyValue(UIA_NamePropertyId, &name_v) != UIA_E_ELEMENTNOTAVAILABLE)
      return fail("test 15e: stale Item::GetPropertyValue after forget must return UIA_E_ELEMENTNOTAVAILABLE");
    VariantClear(&name_v);
    IRawElementProviderFragment *stale_child = NULL;
    if (pull_root->Navigate(NavigateDirection_FirstChild, &stale_child) != UIA_E_ELEMENTNOTAVAILABLE || stale_child)
      return fail("test 15e: stale Root::Navigate after forget must return UIA_E_ELEMENTNOTAVAILABLE");
    if (mb_host_a11y_on() != 0 || g_test_wakes != wakes_before_forget)
      return fail("test 15e: stale provider calls after forget must not re-activate or wake");

    child_s->Release();
    child->Release();
    pull_root->Release();
    g_test_listening = 0;
    g_test_now_ms = 0;
    g_test_wakes = 0;
    g_test_wid = 0;
  }

  // 16a. Non-embed secondary window wake + WM_GETOBJECT predicate + bare Alt SC_KEYMENU guard checks.
  {
    if (!mb_win_allow_uia_getobject(0, 1, 0, 0))
      return fail("test 16a: primary live window must allow WM_GETOBJECT");
    if (!mb_win_allow_uia_getobject(1, 1, 0, 0))
      return fail("test 16a: non-embed secondary live window must allow WM_GETOBJECT");
    if (mb_win_allow_uia_getobject(-1, 1, 0, 0))
      return fail("test 16a: inactive window slot must not allow WM_GETOBJECT");
    if (mb_win_allow_uia_getobject(1, 0, 0, 0))
      return fail("test 16a: missing window slot struct must not allow WM_GETOBJECT");
    if (mb_win_allow_uia_getobject(1, 1, 1, 0))
      return fail("test 16a: overlay window must not allow WM_GETOBJECT");
    if (mb_win_allow_uia_getobject(1, 1, 0, 1))
      return fail("test 16a: closing window must not allow WM_GETOBJECT");

    if (!mb_win_suppress_bare_keymenu(SC_KEYMENU, 0, 0))
      return fail("test 16a: bare Alt SC_KEYMENU (lp=0, no menu) must be suppressed");
    if (mb_win_suppress_bare_keymenu(SC_KEYMENU, (LPARAM)' ', 0))
      return fail("test 16a: Alt+Space (lp=' ') must not be suppressed");
    if (mb_win_suppress_bare_keymenu(SC_KEYMENU, (LPARAM)'f', 0))
      return fail("test 16a: Alt+letter (lp='f') must not be suppressed");
    if (mb_win_suppress_bare_keymenu(SC_CLOSE, 0, 0))
      return fail("test 16a: Alt+F4 (SC_CLOSE) must not be suppressed");
    if (mb_win_suppress_bare_keymenu(SC_KEYMENU, 0, 1))
      return fail("test 16a: window with real HMENU must not be suppressed");

    g_test_wid = 1;
    g_test_wakes = 0;
    g_test_frame_reqs[0] = 0;
    g_test_frame_reqs[1] = 0;
    intptr_t raw_res = 0;
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1)
      return fail("test 16a: mb_a11y_object(wid=1) must return 1");
    if (g_test_frame_reqs[1] != 1)
      return fail("test 16a: mb_a11y_object(wid=1) must call mb_host_request_frame_win(1)", g_test_frame_reqs[1]);
    if (g_test_wakes != 1)
      return fail("test 16a: mb_a11y_object(wid=1) must also wake the UI loop", g_test_wakes);
    // Repeated query before frame coalesces.
    if (mb_a11y_object(NULL, 0, (intptr_t)UiaRootObjectId, &raw_res) != 1)
      return fail("test 16a: repeat mb_a11y_object(wid=1) must return 1");
    if (g_test_frame_reqs[1] != 1 || g_test_wakes != 1)
      return fail("test 16a: repeat query before frame must coalesce", g_test_frame_reqs[1]);
    mb_a11y_forget(1);
    g_test_wid = 0;
  }

  // 16b. Real Win32 HWND + real IUIAutomation probe:
  //   - Verifies non-embed secondary window (wid=1) responds to WM_GETOBJECT and exposes SecondaryBtn.
  //   - Verifies primary window (wid=0) retains PrimaryBtn and PrimaryInput on every poll (fresh + cached)
  //     after SetForegroundWindow + Alt tap (WM_SYSKEYDOWN/WM_SYSKEYUP VK_MENU) -> UIA SetFocus() ->
  //     IValueProvider::SetValue() + CreateCaret + >1s polling, without triggering SC_KEYMENU / WM_ENTERMENULOOP.
  {
    struct ProbeState {
      volatile LONG refs = 1;
      HWND h0 = NULL;
      HWND h1 = NULL;
      volatile LONG done = 0;
      volatile LONG failed = 0;
      volatile LONG sc_keymenu = 0;
      volatile LONG enter_menu = 0;
      volatile LONG exit_menu = 0;
      volatile LONG kill_focus = 0;
      volatile LONG getobj_h0 = 0;
      volatile LONG getobj_h1 = 0;
      volatile LONG caret_created = 0;
      volatile LONG focus_action_seen = 0;
      volatile LONG settext_action_seen = 0;
      int h0_focused_id = 0;
      std::wstring h0_input_val = L"init";
      std::string fail_msg;
    };
    static ProbeState *g_probe = NULL;
    auto probe_release = [](ProbeState *p) {
      if (InterlockedDecrement(&p->refs) == 0) delete p;
    };
    ProbeState *ps = new ProbeState();
    g_probe = ps;

    auto send_h0_tree = [&](bool full) {
      int prev_wid = g_test_wid;
      g_test_wid = 0;
      std::wstring w =
          L"T" + sep + (full ? L"1" : L"0") + sep + std::to_wstring(ps->h0_focused_id) + L"\n" +
          (full ? (L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"400" + sep + L"300" +
                   sep + sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"10,11\n" +
                   L"N" + sep + L"10" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"10" + sep + L"100" +
                   sep + L"30" + sep + L"PrimaryBtn" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"1001" +
                   sep + L"\n")
                : L"") +
          L"N" + sep + L"11" + sep + L"TextField" + sep + L"f" + sep + L"10" + sep + L"50" + sep + L"200" + sep +
          L"30" + sep + L"PrimaryInput" + sep + ps->h0_input_val + sep + sep + sep + sep + sep + L"ft" + sep +
          L"1002" + sep + L"\n";
      send_tree(w);
      g_test_wid = prev_wid;
    };
    auto send_h1_tree = [&]() {
      int prev_wid = g_test_wid;
      g_test_wid = 1;
      std::wstring w =
          L"T" + sep + L"1" + sep + L"0\n" +
          L"N" + sep + L"0" + sep + L"Group" + sep + sep + L"0" + sep + L"0" + sep + L"300" + sep + L"200" + sep +
          sep + sep + sep + sep + sep + sep + sep + L"0" + sep + L"20\n" +
          L"N" + sep + L"20" + sep + L"Button" + sep + L"f" + sep + L"10" + sep + L"10" + sep + L"120" + sep +
          L"30" + sep + L"SecondaryBtn" + sep + sep + sep + sep + sep + sep + L"af" + sep + L"2001" + sep + L"\n";
      send_tree(w);
      g_test_wid = prev_wid;
    };

    auto probe_wndproc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
      if (g_probe) {
        int wid = (h == g_probe->h1) ? 1 : (h == g_probe->h0) ? 0 : -1;
        switch (msg) {
          case WM_GETOBJECT: {
            if (mb_win_allow_uia_getobject(wid, 1, 0, 0)) {
              int prev_wid = g_test_wid;
              g_test_wid = wid;
              intptr_t r = 0;
              int handled = mb_a11y_object(h, (uintptr_t)wp, (intptr_t)lp, &r);
              g_test_wid = prev_wid;
              if (handled) {
                if (wid == 0) InterlockedIncrement(&g_probe->getobj_h0);
                else InterlockedIncrement(&g_probe->getobj_h1);
                return (LRESULT)r;
              }
            }
            break;
          }
          case WM_SYSCOMMAND:
            if (!(GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) &&
                mb_win_suppress_bare_keymenu(wp, lp, GetMenu(h) != NULL))
              return 0;
            if ((wp & 0xFFF0) == SC_KEYMENU) {
              InterlockedIncrement(&g_probe->sc_keymenu);
              fprintf(stderr, "probe: WM_SYSCOMMAND SC_KEYMENU wid=%d lp=0x%Ix\n", wid, lp);
            }
            break;
          case WM_ENTERMENULOOP:
            InterlockedIncrement(&g_probe->enter_menu);
            fprintf(stderr, "probe: WM_ENTERMENULOOP wid=%d wp=%Iu\n", wid, wp);
            break;
          case WM_EXITMENULOOP:
            InterlockedIncrement(&g_probe->exit_menu);
            fprintf(stderr, "probe: WM_EXITMENULOOP wid=%d wp=%Iu\n", wid, wp);
            break;
          case WM_KILLFOCUS:
            if (wid == 0) {
              InterlockedIncrement(&g_probe->kill_focus);
              DestroyCaret();
            }
            break;
        }
      }
      return DefWindowProcW(h, msg, wp, lp);
    };

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool co_uninit = SUCCEEDED(hr_co);
    g_use_real_raw_provider = 1;
    g_use_real_now_ms = 1;
    g_test_listening = 0;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = probe_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"InvarWinA11yProbeClass";
    RegisterClassExW(&wc);

    ps->h0 = CreateWindowExW(0, wc.lpszClassName, L"ProbePrimary", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 420,
                             340, NULL, NULL, wc.hInstance, NULL);
    ps->h1 = CreateWindowExW(0, wc.lpszClassName, L"ProbeSecondary", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 560, 100, 320,
                             240, NULL, NULL, wc.hInstance, NULL);
    if (!ps->h0 || !ps->h1) {
      g_use_real_raw_provider = 0;
      g_use_real_now_ms = 0;
      if (ps->h0) DestroyWindow(ps->h0);
      if (ps->h1) DestroyWindow(ps->h1);
      g_probe = NULL;
      probe_release(ps);
      if (co_uninit) CoUninitialize();
      return fail("test 16b: CreateWindowExW failed");
    }

    // Explicitly bring h0 to foreground/active before launching the UIA worker.
    SetForegroundWindow(ps->h0);
    SetActiveWindow(ps->h0);
    SetFocus(ps->h0);
    send_h0_tree(true);
    send_h1_tree();

    auto worker_proc = [](LPVOID param) -> DWORD {
      ProbeState *p = static_cast<ProbeState *>(param);
      HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
      bool uninit = SUCCEEDED(hr);
      IUIAutomation *uia = NULL;
      IUIAutomationCondition *true_cond = NULL;
      auto fail_w = [&](const char *m) {
        p->fail_msg = m;
        InterlockedExchange(&p->failed, 1);
      };
      auto find_by_name = [&](IUIAutomationElement *root, const wchar_t *name) -> IUIAutomationElement * {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(name);
        IUIAutomationCondition *cond = NULL;
        IUIAutomationElement *found = NULL;
        if (SUCCEEDED(uia->CreatePropertyCondition(UIA_NamePropertyId, v, &cond)) && cond) {
          root->FindFirst(TreeScope_Descendants, cond, &found);
          cond->Release();
        }
        VariantClear(&v);
        return found;
      };
      auto has_named = [&](HWND hw, IUIAutomationElement *cached_root, const wchar_t *name) -> bool {
        IUIAutomationElement *el = cached_root;
        bool own = false;
        if (!el) {
          if (FAILED(uia->ElementFromHandle(hw, &el)) || !el) return false;
          own = true;
        }
        IUIAutomationElement *f = find_by_name(el, name);
        bool ok = (f != NULL);
        if (f) f->Release();
        if (own) el->Release();
        return ok;
      };
      auto count_desc = [&](HWND hw, IUIAutomationElement *cached_root) -> int {
        IUIAutomationElement *el = cached_root;
        bool own = false;
        if (!el) {
          if (FAILED(uia->ElementFromHandle(hw, &el)) || !el) return -1;
          own = true;
        }
        IUIAutomationElementArray *arr = NULL;
        int cnt = -1;
        if (SUCCEEDED(el->FindAll(TreeScope_Descendants, true_cond, &arr)) && arr) {
          arr->get_Length(&cnt);
          arr->Release();
        }
        if (own) el->Release();
        return cnt;
      };

      if (FAILED(CoCreateInstance(CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        fail_w("test 16b: CoCreateInstance(CUIAutomation) failed");
        goto out;
      }
      if (FAILED(uia->CreateTrueCondition(&true_cond)) || !true_cond) {
        fail_w("test 16b: CreateTrueCondition failed");
        goto out;
      }

      {
        // Step A: verify secondary window h1 (wid=1) answers WM_GETOBJECT and exposes SecondaryBtn.
        IUIAutomationElement *root1 = NULL;
        if (FAILED(uia->ElementFromHandle(p->h1, &root1)) || !root1) {
          fail_w("test 16b: ElementFromHandle(h1) failed");
          goto out;
        }
        bool h1_btn_ok = has_named(p->h1, root1, L"SecondaryBtn");
        int c1 = count_desc(p->h1, root1);
        root1->Release();
        fprintf(stderr, "probe: step A h1 (wid=1) descendants=%d SecondaryBtn=%d getobj_h1=%ld\n", c1, h1_btn_ok ? 1 : 0,
                p->getobj_h1);
        if (!h1_btn_ok || p->getobj_h1 <= 0) {
          fail_w("test 16b: secondary window h1 did not expose SecondaryBtn via WM_GETOBJECT");
          goto out;
        }

        // Step B0: baseline h0 (wid=0) must expose PrimaryBtn and PrimaryInput.
        IUIAutomationElement *root0 = NULL;
        if (FAILED(uia->ElementFromHandle(p->h0, &root0)) || !root0) {
          fail_w("test 16b: ElementFromHandle(h0) failed");
          goto out;
        }
        bool b0_btn = has_named(p->h0, root0, L"PrimaryBtn");
        bool b0_inp = has_named(p->h0, root0, L"PrimaryInput");
        int c0 = count_desc(p->h0, root0);
        fprintf(stderr, "probe: step B0 h0 baseline descendants=%d PrimaryBtn=%d PrimaryInput=%d getobj_h0=%ld\n", c0,
                b0_btn ? 1 : 0, b0_inp ? 1 : 0, p->getobj_h0);
        if (!b0_btn || !b0_inp) {
          root0->Release();
          fail_w("test 16b: primary window h0 baseline missing PrimaryBtn or PrimaryInput");
          goto out;
        }

        // Step B1: foreground h0, then exact Alt tap (same sequence as Windows automation).
        SetForegroundWindow(p->h0);
        Sleep(40);
        bool fg_ok = (GetForegroundWindow() == p->h0);
        PostMessageW(p->h0, WM_SYSKEYDOWN, VK_MENU, 0x20380001);
        PostMessageW(p->h0, WM_SYSKEYUP, VK_MENU, 0xE0380001);
        Sleep(120);
        int c_alt_fresh = count_desc(p->h0, NULL);
        int c_alt_cached = count_desc(p->h0, root0);
        fprintf(stderr,
                "probe: step B1 after Alt+SetFg: fg_ok=%d fresh=%d cached=%d sc_keymenu=%ld enter_menu=%ld "
                "exit_menu=%ld kill_focus=%ld\n",
                fg_ok ? 1 : 0, c_alt_fresh, c_alt_cached, p->sc_keymenu, p->enter_menu, p->exit_menu, p->kill_focus);
        if (!fg_ok) {
          root0->Release();
          fail_w("test 16b: h0 failed to become foreground window");
          goto out;
        }

        // Step B2: find TextField PrimaryInput by Name and call SetFocus().
        IUIAutomationElement *edit_el = find_by_name(root0, L"PrimaryInput");
        if (!edit_el) {
          root0->Release();
          fail_w("test 16b: PrimaryInput not found after Alt+SetFg");
          goto out;
        }
        HRESULT hr_sf = edit_el->SetFocus();
        Sleep(60);
        fprintf(stderr, "probe: step B2 after SetFocus hr=0x%08lx sc_keymenu=%ld enter_menu=%ld\n",
                (unsigned long)hr_sf, p->sc_keymenu, p->enter_menu);
        if (FAILED(hr_sf)) {
          edit_el->Release();
          root0->Release();
          fail_w("test 16b: PrimaryInput::SetFocus failed");
          goto out;
        }

        // Step B3: call ValuePattern.SetValue("hello").
        IUIAutomationValuePattern *vp = NULL;
        HRESULT hr_vp = edit_el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp));
        if (FAILED(hr_vp) || !vp) {
          edit_el->Release();
          root0->Release();
          fail_w("test 16b: GetCurrentPatternAs(ValuePattern) failed");
          goto out;
        }
        BSTR val = SysAllocString(L"hello");
        HRESULT hr_sv = vp->SetValue(val);
        SysFreeString(val);
        vp->Release();
        edit_el->Release();
        fprintf(stderr, "probe: step B3 after ValuePattern.SetValue hr=0x%08lx\n", (unsigned long)hr_sv);
        if (FAILED(hr_sv)) {
          root0->Release();
          fail_w("test 16b: ValuePattern::SetValue failed");
          goto out;
        }

        // Step B4: poll across 1000ms (covers 530ms caret blink & reported 0.5s drop).
        // Verify both PrimaryBtn and PrimaryInput remain discoverable on BOTH fresh and cached roots.
        ULONGLONG t0 = GetTickCount64();
        const int delays[] = {0, 100, 200, 200, 150, 200, 150};
        for (int i = 0; i < (int)(sizeof(delays) / sizeof(delays[0])); i++) {
          if (delays[i] > 0) Sleep((DWORD)delays[i]);
          int cf = count_desc(p->h0, NULL);
          int cc = count_desc(p->h0, root0);
          bool f_btn = has_named(p->h0, NULL, L"PrimaryBtn");
          bool f_inp = has_named(p->h0, NULL, L"PrimaryInput");
          bool c_btn = has_named(p->h0, root0, L"PrimaryBtn");
          bool c_inp = has_named(p->h0, root0, L"PrimaryInput");
          fprintf(stderr,
                  "probe: step B4 t=+%llums fresh=%d(btn=%d,inp=%d) cached=%d(btn=%d,inp=%d) sc_keymenu=%ld "
                  "enter_menu=%ld exit_menu=%ld kill_focus=%ld caret=%ld\n",
                  (unsigned long long)(GetTickCount64() - t0), cf, f_btn ? 1 : 0, f_inp ? 1 : 0, cc, c_btn ? 1 : 0,
                  c_inp ? 1 : 0, p->sc_keymenu, p->enter_menu, p->exit_menu, p->kill_focus, p->caret_created);
          if (!f_btn || !f_inp || !c_btn || !c_inp) {
            root0->Release();
            fail_w("test 16b: PrimaryBtn or PrimaryInput disappeared during post-Alt+SetValue polling");
            goto out;
          }
        }
        root0->Release();
      }

      // Cancel any modal menu loop DefWindowProcW may have entered so UI thread exits cleanly.
      PostMessageW(p->h0, WM_CANCELMODE, 0, 0);
      PostMessageW(p->h0, WM_KEYDOWN, VK_ESCAPE, 0);
      PostMessageW(p->h0, WM_KEYUP, VK_ESCAPE, 0);
    out:
      if (true_cond) true_cond->Release();
      if (uia) uia->Release();
      if (uninit) CoUninitialize();
      InterlockedExchange(&p->done, 1);
      PostMessageW(p->h0, WM_NULL, 0, 0);
      if (InterlockedDecrement(&p->refs) == 0) delete p;
      return 0;
    };

    InterlockedIncrement(&ps->refs);
    DWORD tid = 0;
    HANDLE th = CreateThread(NULL, 0, worker_proc, ps, 0, &tid);
    if (!th) {
      InterlockedDecrement(&ps->refs);
      g_use_real_raw_provider = 0;
      g_use_real_now_ms = 0;
      DestroyWindow(ps->h0);
      DestroyWindow(ps->h1);
      g_probe = NULL;
      probe_release(ps);
      if (co_uninit) CoUninitialize();
      return fail("test 16b: CreateThread failed");
    }

    auto drain_ui_and_actions = [&]() {
      MSG m;
      while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
      if (!g_posted.empty()) {
        std::vector<std::string> batch = std::move(g_posted);
        g_posted.clear();
        for (const std::string &act : batch) {
          if (act.find("\"action\":\"focus\"") != std::string::npos) {
            InterlockedIncrement(&ps->focus_action_seen);
            ps->h0_focused_id = 11;
            if (GetFocus() == ps->h0) {
              if (CreateCaret(ps->h0, NULL, 1, 20)) {
                InterlockedExchange(&ps->caret_created, 1);
                SetCaretPos(12, 54);
              }
            }
            send_h0_tree(false);
          } else if (act.find("\"action\":\"set_text\"") != std::string::npos) {
            InterlockedIncrement(&ps->settext_action_seen);
            ps->h0_input_val = L"hello";
            send_h0_tree(false);
          }
        }
      }
    };

    // Pump UI thread messages + drain posted a11y actions (mirroring win_app.c).
    g_posted.clear();
    ULONGLONG pump_start = GetTickCount64();
    while (!ps->done && (GetTickCount64() - pump_start) < 5000ULL) {
      drain_ui_and_actions();
      MsgWaitForMultipleObjects(0, NULL, FALSE, 15, QS_ALLINPUT);
    }
    bool timed_out = !ps->done;
    if (timed_out) {
      PostMessageW(ps->h0, WM_CANCELMODE, 0, 0);
      PostMessageW(ps->h0, WM_KEYDOWN, VK_ESCAPE, 0);
      PostMessageW(ps->h0, WM_KEYUP, VK_ESCAPE, 0);
    }
    // Keep pumping messages while waiting for worker exit so cross-thread UIA calls can never deadlock.
    ULONGLONG wait_start = GetTickCount64();
    DWORD wr = WAIT_TIMEOUT;
    while ((GetTickCount64() - wait_start) < 3000ULL) {
      drain_ui_and_actions();
      wr = MsgWaitForMultipleObjects(1, &th, FALSE, 15, QS_ALLINPUT);
      if (wr == WAIT_OBJECT_0) break;
    }
    if (wr != WAIT_OBJECT_0) wr = WaitForSingleObject(th, 0);
    CloseHandle(th);

    bool failed = ps->failed != 0;
    std::string fail_msg = ps->fail_msg;
    LONG sc_km = ps->sc_keymenu;
    LONG enter_m = ps->enter_menu;
    LONG focus_seen = ps->focus_action_seen;
    LONG settext_seen = ps->settext_action_seen;
    LONG caret_ok = ps->caret_created;

    DestroyCaret();
    DestroyWindow(ps->h0);
    DestroyWindow(ps->h1);
    mb_a11y_forget(0);
    mb_a11y_forget(1);
    g_use_real_raw_provider = 0;
    g_use_real_now_ms = 0;
    g_probe = NULL;
    probe_release(ps);
    if (co_uninit) CoUninitialize();

    if (timed_out || wr != WAIT_OBJECT_0) return fail("test 16b: UIA probe worker timed out");
    if (failed) return fail(fail_msg.c_str());
    if (focus_seen <= 0 || settext_seen <= 0)
      return fail("test 16b: expected focus and set_text actions to reach UI thread", focus_seen * 100 + settext_seen);
    if (sc_km > 0 || enter_m > 0) {
      return fail("test 16b: bare Alt triggered SC_KEYMENU / modal menu loop on WS_OVERLAPPEDWINDOW",
                  (long)(sc_km * 1000 + enter_m));
    }
    fprintf(stderr, "probe: done caret_created=%ld focus_seen=%ld settext_seen=%ld\n", caret_ok, focus_seen,
            settext_seen);
  }

  printf("win_a11y_test: PASS (meter Value+RangeValue, slider SetValue, disabled SetValue, combobox ControllerFor + Root::GetFocus + single focus + embedded multi-wid UIA + stale slot-reuse invalidation + multi-DPI scale + paint-order z-index + ScrollArea clip + IsOffscreen viewport clipping + headless embed a11y export + tree/grid roles, roledescription, current, haspopup + pull-only UIA TTL + secondary window wake & real HWND UIA probe)\n");
  return 0;
}
