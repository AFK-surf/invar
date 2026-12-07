// Provider-level unit tests for Windows UI Automation (`win_a11y.cpp`):
// verifies Role::Meter Value + read-only RangeValue SetValue error contracts,
// Slider RangeValue SetValue increment/decrement/bounds/disabled errors,
// and Combobox UIA_ControllerForPropertyId resolution.
#define MB_WIN_A11Y_TEST 1
#define MB_A11Y_CLIENTS_LISTENING() 0
#define MB_A11Y_RAISE_PROP(prov, prop, was, now) ((void)(prov), (void)(prop), (void)(was), (void)(now))
#define MB_A11Y_RAISE_STRUCT(prov, kind, rid, len) ((void)(prov), (void)(kind), (void)(rid), (void)(len))
#define MB_A11Y_RAISE_EVENT(prov, ev) ((void)(prov), (void)(ev))

#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>

typedef const uint16_t *moonbit_string_t;
static size_t g_test_str_len = 0;
static inline size_t Moonbit_array_length(moonbit_string_t) { return g_test_str_len; }

static std::vector<std::string> g_posted;
static int g_test_wid = 0;
extern "C" {
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *, size_t) {
  g_posted.push_back(std::string(channel) + ":" + std::string(json, len));
}
int mb_app_wid(void) { return g_test_wid; }
double mb_app_scale(void) { return 1.0; }
void mb_app_call(void (*fn)(void *), void *arg) {
  if (fn) fn(arg);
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

static IRawElementProviderSimple *simple_of(int id) {
  IRawElementProviderFragment *frag = fragment_of(id);
  if (!frag) return NULL;
  IRawElementProviderSimple *simple = NULL;
  frag->QueryInterface(IID_PPV_ARGS(&simple));
  frag->Release();
  return simple;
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
  Root *test_root = new Root(0);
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

  printf("win_a11y_test: PASS (meter Value+RangeValue, slider SetValue, disabled SetValue, combobox ControllerFor + Root::GetFocus + single focus + embedded multi-wid UIA)\n");
  return 0;
}
