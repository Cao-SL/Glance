#include "uia.h"

#include <UIAutomation.h>

#include "pane.h"

// ---------------------------------------------------------------- recording
void CanvasRec::Text(std::wstring_view s, float x, float y, float w, float h) {
  D2D1_RECT_F r{x, y, x + w, y + h};
  if (!clips.empty()) {
    const auto& c = clips.back();
    r = {std::max(r.left, c.left), std::max(r.top, c.top), std::min(r.right, c.right), std::min(r.bottom, c.bottom)};
  }
  if (r.right - r.left < 1 || r.bottom - r.top < 2 || s.empty()) return;
  pieces.push_back({wstring(s.substr(0, 2000)), 0, r});
}
void CanvasRec::Icon(wchar_t glyph, float cx, float cy) {
  size_t n = pieces.size();
  Text(L"i", cx - 10, cy - 10, 20, 20);
  if (pieces.size() > n) pieces.back().text.clear(), pieces.back().icon = glyph;
}
void CanvasRec::Fill(float x, float y, float w, float h, const D2D1_COLOR_F& c) {
  auto is = [&](const D2D1_COLOR_F& o) { return c.r == o.r && c.g == o.g && c.b == o.b && c.a > 0.3f; };
  if (h > 8 && (is(g_theme.selected) || is(g_theme.selectedInactive))) selected.push_back({x, y, x + w, y + h});
}
// (within the one it is in, as Direct2D has it)
void CanvasRec::Clip(float x, float y, float w, float h) {
  D2D1_RECT_F r{x, y, x + w, y + h};
  if (!clips.empty()) {
    const auto& c = clips.back();
    r = {std::max(r.left, c.left), std::max(r.top, c.top), std::min(r.right, c.right), std::min(r.bottom, c.bottom)};
  }
  clips.push_back(r);
}

namespace uia {
namespace {
// Icons that are buttons when they stand on their own
const wchar_t* IconName(wchar_t g) {
  switch (g) {
    case ic::Files: return L"资源管理器";
    case ic::Search: return L"搜索";
    case ic::Scm: return L"源代码管理";
    case ic::Settings: return L"设置";
    case ic::Gear: return L"管理";
    case ic::Close: return L"关闭";
    case ic::NewFile: return L"新建文件";
    case ic::NewFolder: return L"新建文件夹";
    case ic::Refresh: case ic::Sync: return L"刷新";
    case ic::CollapseAll: return L"全部折叠";
    case ic::Split: return L"拆分";
    case ic::Add: return L"添加";
    case ic::Remove: return L"移除";
    case ic::Trash: return L"删除";
    case ic::Discard: return L"还原";
    case ic::Ellipsis: case ic::Kebab: return L"更多操作";
    case ic::CaseSensitive: return L"区分大小写";
    case ic::WholeWord: return L"全字匹配";
    case ic::Regex: return L"正则表达式";
    case ic::Replace: return L"替换";
    case ic::ReplaceAll: return L"全部替换";
    case ic::OpenPreview: return L"打开预览";
    case ic::GoToFile: return L"打开文件";
    case ic::ArrowUp: return L"上一处";
    case ic::ArrowDown: return L"下一处";
    case ic::Diff: return L"查看更改";
    case ic::Filter: return L"筛选";
    case ic::Checklist: return L"变更审阅";
    case ic::ListFlat: return L"以列表形式查看";
    case 0xEB86: return L"以树形式查看";
    case 0xEBCB: return L"交换左右";
    case 0xEAD7: return L"停止";
    case ic::ClearAll: return L"全部清除";
    case ic::Maximize: return L"最大化";
    case ic::Copy: return L"复制";
  }
  return nullptr;
}

// ---------------------------------------------------------------- uiautomationcore.dll, once something asks
struct Core {
  decltype(&::UiaReturnRawElementProvider) ret = nullptr;
  decltype(&::UiaHostProviderFromHwnd) host = nullptr;
  decltype(&::UiaRaiseAutomationEvent) raise = nullptr;
  decltype(&::UiaClientsAreListening) listening = nullptr;
  decltype(&::UiaDisconnectProvider) disconnect = nullptr;
  HRESULT(WINAPI* notify)(IRawElementProviderSimple*, NotificationKind, NotificationProcessing, BSTR, BSTR) = nullptr;
  bool ok = false;
} g_core;
bool Load() {
  static bool tried;
  if (std::exchange(tried, true)) return g_core.ok;
  HMODULE m = LoadLibraryExW(L"uiautomationcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!m) return false;
  auto get = [&](auto& f, const char* n) { f = (std::remove_reference_t<decltype(f)>)GetProcAddress(m, n); };
  get(g_core.ret, "UiaReturnRawElementProvider");
  get(g_core.host, "UiaHostProviderFromHwnd");
  get(g_core.raise, "UiaRaiseAutomationEvent");
  get(g_core.listening, "UiaClientsAreListening");
  get(g_core.disconnect, "UiaDisconnectProvider");
  get(g_core.notify, "UiaRaiseNotificationEvent");  // (Windows 10 1709)
  return g_core.ok = g_core.ret && g_core.host && g_core.raise && g_core.listening;
}

class Root;
std::unordered_map<Pane*, ComPtr<Root>> g_roots;  // of the views something asked about

SAFEARRAY* RuntimeId(int n) {
  SAFEARRAY* a = SafeArrayCreateVector(VT_I4, 0, 2);
  if (!a) return nullptr;
  int v[2] = {UiaAppendRuntimeId, n};
  for (LONG i = 0; i < 2; i++) SafeArrayPutElement(a, &i, &v[i]);
  return a;
}
HRESULT Str(VARIANT* v, const wstring& s) {
  v->bstrVal = SysAllocStringLen(s.data(), (UINT)s.size());
  if (!v->bstrVal) return E_OUTOFMEMORY;
  v->vt = VT_BSTR;
  return S_OK;
}
void Bool(VARIANT* v, bool b) { v->vt = VT_BOOL, v->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE; }

// (All of it runs on the UI thread: ProviderOptions_UseComThreading.)
class Item;
class Root final : public IRawElementProviderSimple, public IRawElementProviderFragment, public IRawElementProviderFragmentRoot {
 public:
  Pane* p;  // null once the view is gone
  std::vector<Element> els;
  ULONGLONG at = 0;
  wstring lastSel;
  explicit Root(Pane* pane) : p(pane) {}
  const std::vector<Element>& Els() {
    if (p && GetTickCount64() - at > 150) {  // (a client asks many things in a row)
      if (!job::Try([&] { els = Snapshot(p); })) els.clear();  // (COM is the caller: nothing may be thrown at it)
      at = GetTickCount64();
    }
    return els;
  }
  int Selected() {
    auto& e = Els();
    for (int i = 0; i < (int)e.size(); i++)
      if (e[i].selected && !e[i].button) return i;
    return -1;
  }
  ComPtr<IRawElementProviderFragment> Make(int i);
  // Whether the user could click there: not behind a dialog (its owner is disabled, which messages do not respect)
  HRESULT Reachable() const {
    if (!p || !p->Visible()) return UIA_E_ELEMENTNOTAVAILABLE;
    return IsWindowEnabled(p->hwnd) && IsWindowEnabled(GetAncestor(p->hwnd, GA_ROOT)) ? S_OK : UIA_E_ELEMENTNOTENABLED;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs_;
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple)) *out = static_cast<IRawElementProviderSimple*>(this);
    else if (id == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment*>(this);
    else if (id == __uuidof(IRawElementProviderFragmentRoot)) *out = static_cast<IRawElementProviderFragmentRoot*>(this);
    else return *out = nullptr, E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* o) override {
    *o = (ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** o) override { return *o = nullptr, S_OK; }
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* v) override {
    v->vt = VT_EMPTY;
    if (!p) return UIA_E_ELEMENTNOTAVAILABLE;
    switch (id) {
      case UIA_NamePropertyId: return p->uiaName ? Str(v, p->uiaName) : S_OK;
      case UIA_ControlTypePropertyId:
        v->vt = VT_I4, v->lVal = p->UiaByLine() ? UIA_ListControlTypeId : UIA_GroupControlTypeId;
        return S_OK;
      case UIA_IsControlElementPropertyId: case UIA_IsContentElementPropertyId: return Bool(v, p->uiaName != nullptr), S_OK;  // (not a sash)
      case UIA_IsKeyboardFocusablePropertyId: return Bool(v, true), S_OK;
      case UIA_HasKeyboardFocusPropertyId: return Bool(v, p->HasFocus()), S_OK;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** o) override {
    *o = nullptr;
    return p ? g_core.host(p->hwnd, o) : UIA_E_ELEMENTNOTAVAILABLE;
  }
  HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment** o) override {
    *o = nullptr;
    if (!p) return UIA_E_ELEMENTNOTAVAILABLE;
    int n = (int)Els().size();
    if (n && (d == NavigateDirection_FirstChild || d == NavigateDirection_LastChild))
      *o = Make(d == NavigateDirection_FirstChild ? 0 : n - 1).Detach();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** o) override { return *o = nullptr, S_OK; }  // (the window's)
  HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* r) override { return *r = {}, S_OK; }
  HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** o) override { return *o = nullptr, S_OK; }
  HRESULT STDMETHODCALLTYPE SetFocus() override {
    if (HRESULT hr = Reachable(); FAILED(hr)) return hr;
    p->Focus();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** o) override {
    *o = this;
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** o) override {
    *o = nullptr;
    if (!p) return UIA_E_ELEMENTNOTAVAILABLE;
    POINT pt{(LONG)x, (LONG)y};
    ScreenToClient(p->hwnd, &pt);
    float fx = p->Dip(pt.x), fy = p->Dip(pt.y);
    auto& e = Els();
    int hit = -1;
    for (int i = 0; i < (int)e.size(); i++)
      if (fx >= e[i].r.left && fx < e[i].r.right && fy >= e[i].r.top && fy < e[i].r.bottom && (hit < 0 || e[i].button)) hit = i;
    if (hit >= 0) *o = Make(hit).Detach();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** o) override {
    *o = nullptr;
    if (int i = p && p->HasFocus() ? Selected() : -1; i >= 0) *o = Make(i).Detach();
    return S_OK;
  }

 private:
  std::atomic<ULONG> refs_ = 0;
};

class Item final : public IRawElementProviderSimple, public IRawElementProviderFragment, public IInvokeProvider, public ISelectionItemProvider {
 public:
  Item(Root* root, int i, Element e) : root_(root), i_(i), e_(std::move(e)) {}
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs_;
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple)) *out = static_cast<IRawElementProviderSimple*>(this);
    else if (id == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment*>(this);
    else if (id == __uuidof(IInvokeProvider)) *out = static_cast<IInvokeProvider*>(this);
    else if (id == __uuidof(ISelectionItemProvider)) *out = static_cast<ISelectionItemProvider*>(this);
    else return *out = nullptr, E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* o) override { return root_->get_ProviderOptions(o); }
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID id, IUnknown** o) override {
    *o = nullptr;
    if (id == UIA_InvokePatternId) *o = static_cast<IInvokeProvider*>(this);
    else if (id == UIA_SelectionItemPatternId && !e_.button) *o = static_cast<ISelectionItemProvider*>(this);
    if (*o) AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* v) override {
    v->vt = VT_EMPTY;
    if (!root_->p) return UIA_E_ELEMENTNOTAVAILABLE;
    switch (id) {
      case UIA_NamePropertyId: return Str(v, e_.name);
      case UIA_ControlTypePropertyId:
        v->vt = VT_I4;
        v->lVal = e_.button || !root_->p->UiaByLine() ? UIA_ButtonControlTypeId : UIA_ListItemControlTypeId;
        return S_OK;
      case UIA_IsControlElementPropertyId: case UIA_IsContentElementPropertyId: case UIA_IsEnabledPropertyId: return Bool(v, true), S_OK;
      case UIA_IsKeyboardFocusablePropertyId: return Bool(v, !e_.button && root_->p->UiaByLine()), S_OK;
      case UIA_HasKeyboardFocusPropertyId: return Bool(v, root_->p->HasFocus() && root_->Selected() == i_), S_OK;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** o) override { return *o = nullptr, S_OK; }
  HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment** o) override {
    *o = nullptr;
    if (!root_->p) return UIA_E_ELEMENTNOTAVAILABLE;
    if (d == NavigateDirection_Parent) return root_->QueryInterface(__uuidof(IRawElementProviderFragment), (void**)o);
    int k = d == NavigateDirection_NextSibling ? i_ + 1 : d == NavigateDirection_PreviousSibling ? i_ - 1 : -1;
    if (k >= 0 && k < (int)root_->Els().size()) *o = root_->Make(k).Detach();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** o) override { return (*o = RuntimeId(i_ + 1)) ? S_OK : E_OUTOFMEMORY; }
  HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* r) override {
    *r = {};
    if (!root_->p) return UIA_E_ELEMENTNOTAVAILABLE;
    POINT o{root_->p->Px(e_.r.left), root_->p->Px(e_.r.top)};
    ClientToScreen(root_->p->hwnd, &o);
    *r = {(double)o.x, (double)o.y, (double)root_->p->Px(e_.r.right - e_.r.left), (double)root_->p->Px(e_.r.bottom - e_.r.top)};
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** o) override { return *o = nullptr, S_OK; }
  // Only the view gets it: clients also call this right before Invoke, so a click here would be a second one
  HRESULT STDMETHODCALLTYPE SetFocus() override { return root_->SetFocus(); }
  HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** o) override { return root_->get_FragmentRoot(o); }
  HRESULT STDMETHODCALLTYPE Invoke() override { return Click(); }
  HRESULT STDMETHODCALLTYPE Select() override { return Click(); }
  HRESULT STDMETHODCALLTYPE AddToSelection() override { return UIA_E_INVALIDOPERATION; }
  HRESULT STDMETHODCALLTYPE RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
  HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* b) override {
    auto& e = root_->Els();
    *b = i_ < (int)e.size() && e[i_].selected;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** o) override {
    return root_->QueryInterface(__uuidof(IRawElementProviderSimple), (void**)o);
  }

 private:
  // A click where it is now: only when it is still what the client was told about
  HRESULT Click() {
    if (HRESULT hr = root_->Reachable(); FAILED(hr)) return hr;
    root_->at = 0;
    auto& els = root_->Els();
    int k = i_ < (int)els.size() && els[i_].name == e_.name ? i_ : -1, same = 0;
    for (int i = 0; k < 0 && i < (int)els.size(); i++)
      if (els[i].name == e_.name && ++same == 1) k = i;
    if (k < 0 || same > 1) return UIA_E_ELEMENTNOTAVAILABLE;
    const auto& r = els[k].r;
    HWND h = root_->p->hwnd;
    LPARAM pt = MAKELPARAM(root_->p->Px(std::min((r.left + r.right) / 2, r.left + 40)), root_->p->Px((r.top + r.bottom) / 2));
    root_->at = 0;
    PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, pt);  // (posted: what it does may show a menu or a dialog)
    PostMessageW(h, WM_LBUTTONUP, 0, pt);
    return S_OK;
  }
  ComPtr<Root> root_;
  int i_;
  Element e_;
  std::atomic<ULONG> refs_ = 0;
};

ComPtr<IRawElementProviderFragment> Root::Make(int i) {
  ComPtr<IRawElementProviderFragment> r;
  if (i < (int)els.size()) job::Try([&] { r = new Item(this, i, els[i]); });
  return r;
}
}  // namespace

std::vector<Element> Snapshot(Pane* p) {
  if (!p->Visible()) return {};  // (painting could load again what a hidden view let go of)
  CanvasRec rec;
  rec.Clip(0, 0, p->W(), p->H());
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP bmp = CreateBitmap(1, 1, 1, 32, nullptr);
  if (dc && bmp) {
    HGDIOBJ old = SelectObject(dc, bmp);
    Canvas::rec = &rec;
    struct Off {
      ~Off() { Canvas::rec = nullptr; }
    } off;
    SendMessageW(p->hwnd, WM_PRINTCLIENT, (WPARAM)dc, PRF_CLIENT);
    SelectObject(dc, old);
  }
  if (bmp) DeleteObject(bmp);
  if (dc) DeleteDC(dc);

  auto& v = rec.pieces;
  auto mid = [](const D2D1_RECT_F& r) { return (r.top + r.bottom) / 2; };
  const bool byLine = p->UiaByLine();
  std::stable_sort(v.begin(), v.end(), [&](auto& a, auto& b) { return std::lround(mid(a.r) / 6) != std::lround(mid(b.r) / 6) ? mid(a.r) < mid(b.r) : a.r.left < b.r.left; });
  std::vector<Element> out, buttons;
  float lineMid = -100, lineH = 0;
  for (auto& x : v) {
    if (x.icon) {
      const wchar_t* n = p->UiaIcon(x.icon);
      if (n && !*n) continue;
      if (n || (n = IconName(x.icon))) buttons.push_back({n, x.r, true, false});
      continue;
    }
    // (words of the private use area are icons drawn as text)
    if (x.text.size() == 1 && x.text[0] >= 0xE000 && x.text[0] < 0xF900) continue;
    if (byLine && !out.empty() && std::abs(mid(x.r) - lineMid) < std::max(4.f, lineH * 0.4f)) {
      auto& e = out.back();
      e.name += L" " + x.text;
      e.r = {std::min(e.r.left, x.r.left), std::min(e.r.top, x.r.top), std::max(e.r.right, x.r.right), std::max(e.r.bottom, x.r.bottom)};
      continue;
    }
    out.push_back({x.text, x.r, false, false});
    lineMid = mid(x.r), lineH = x.r.bottom - x.r.top;
  }
  for (auto& e : out) {
    for (auto& c : e.name)
      if (c == L'\n' || c == L'\r' || c == L'\t') c = L' ';
    float cx = byLine ? e.r.left : (e.r.left + e.r.right) / 2;
    for (auto& s : rec.selected)
      if (mid(e.r) >= s.top && mid(e.r) < s.bottom && cx >= s.left - 1 && cx < s.right) e.selected = true;
  }
  // The number painted over the corner of a button (activity bar) belongs to it
  if (!byLine)
    std::erase_if(out, [&](const Element& e) {
      if (e.name.size() > 3) return false;
      for (auto& b : buttons)
        if (e.r.left < b.r.right && e.r.right > b.r.left && e.r.top < b.r.bottom && e.r.bottom > b.r.top) return b.name += L" " + e.name, true;
      return false;
    });
  out.insert(out.end(), buttons.begin(), buttons.end());
  return out;
}

bool GetObject(Pane* p, WPARAM wp, LPARAM lp, LRESULT& result) {
  if ((long)lp != UiaRootObjectId || !Load()) return false;
  ComPtr<Root>& r = g_roots[p];
  if (!r) r = new Root(p);
  result = g_core.ret(p->hwnd, wp, lp, r.Get());
  return true;
}

void Changed(Pane* p) {
  if (g_roots.empty() || !g_roots.count(p) || !g_core.listening()) return;
  PostMessageW(p->hwnd, kMessage, 0, 0);
}

void Handle(Pane* p) {
  auto it = g_roots.find(p);
  if (it == g_roots.end() || !p->HasFocus()) return;
  ComPtr<Root> root = it->second;
  root->at = 0;
  int i = root->Selected();
  if (i < 0) return;
  wstring now = std::to_wstring(i) + L"|" + root->els[i].name;
  if (now == root->lastSel) return;
  root->lastSel = now;
  ComPtr<IRawElementProviderSimple> e;
  if (auto f = root->Make(i); f && SUCCEEDED(f.As(&e))) g_core.raise(e.Get(), UIA_AutomationFocusChangedEventId);
}

void Say(HWND from, const wstring& text) {
  if (g_roots.empty() || !g_core.notify || text.empty() || !g_core.listening()) return;
  ComPtr<IRawElementProviderSimple> host;
  if (FAILED(g_core.host(from, &host)) || !host) return;
  BSTR s = SysAllocString(text.c_str()), id = SysAllocString(L"status");
  g_core.notify(host.Get(), NotificationKind_Other, NotificationProcessing_ImportantMostRecent, s, id);
  SysFreeString(s);
  SysFreeString(id);
}

void Gone(Pane* p) {
  auto it = g_roots.find(p);
  if (it == g_roots.end()) return;
  ComPtr<Root> r = it->second;
  g_roots.erase(it);
  r->p = nullptr;
  if (p->hwnd) g_core.ret(p->hwnd, 0, 0, nullptr);  // (UI Automation forgets the window)
  if (g_core.disconnect) g_core.disconnect(r.Get());
}

wstring Dump(Pane* p) {
  wstring s = (p->uiaName ? wstring(p->uiaName) : L"(no name)") + L"\n";
  for (auto& e : Snapshot(p)) s += (e.selected ? L"* " : L"  ") + wstring(e.button ? L"[" + e.name + L"]" : e.name) + L"\n";
  return s;
}
}  // namespace uia
