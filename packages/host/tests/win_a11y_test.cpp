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
static int g_defer_flush = 0;
static int g_struct_events = 0;
static std::vector<TestPropEvent> g_prop_events;
static std::vector<TestDeferredCall> g_deferred_calls;

#define MB_A11Y_CLIENTS_LISTENING() (g_test_listening)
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
#define MB_A11Y_RAISE_EVENT(prov, ev) ((void)(prov), (void)(ev))

typedef const uint16_t *moonbit_string_t;
static size_t g_test_str_len = 0;
static inline size_t Moonbit_array_length(moonbit_string_t) { return g_test_str_len; }

static std::vector<std::string> g_posted;
static int g_test_wid = 0;
static double g_test_scales[32] = {1.0, 1.0, 1.0};
extern "C" {
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *, size_t) {
  g_posted.push_back(std::string(channel) + ":" + std::string(json, len));
}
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
void mb_app_wake(void) {}
}

#include "win_a11y.cpp"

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
  UiaRect r1 = {}, r2 = {};
  if (FAILED(f_dpi1->get_BoundingRectangle(&r1)) || FAILED(f_dpi2->get_BoundingRectangle(&r2)))
    return fail("test 8: get_BoundingRectangle failed");
  if (fabs(r1.left - 20.0) > 0.5 || fabs(r1.top - 40.0) > 0.5 || fabs(r1.width - 100.0) > 0.5 ||
      fabs(r1.height - 30.0) > 0.5)
    return fail("test 8: wid=1 (1.0x) bounding rect mismatch");
  if (fabs(r2.left - 30.0) > 0.5 || fabs(r2.top - 60.0) > 0.5 || fabs(r2.width - 150.0) > 0.5 ||
      fabs(r2.height - 45.0) > 0.5)
    return fail("test 8: wid=2 (1.5x) bounding rect must scale by 1.5 even when active wid=1 is 1.0x");
  // Center of wid=2 button in physical px is (30+75, 60+22.5) = (105, 82.5);
  // under wrong 1.0x scale that would map to logical (105, 82.5) which is OUTSIDE y=[40, 70)!
  IRawElementProviderFragment *hit2 = NULL;
  if (FAILED(dpi_root2->ElementProviderFromPoint(105.0, 82.5, &hit2)) || !hit2)
    return fail("test 8: wid=2 ElementProviderFromPoint at 1.5x center missed button");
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

  printf("win_a11y_test: PASS (meter Value+RangeValue, slider SetValue, disabled SetValue, combobox ControllerFor + Root::GetFocus + single focus + embedded multi-wid UIA + stale slot-reuse invalidation + multi-DPI scale + paint-order z-index + ScrollArea clip + IsOffscreen viewport clipping)\n");
  return 0;
}
