#include "droptarget.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include "workbench.h"

namespace {

bool HasFiles(IDataObject* data) {
  FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
  return data && data->QueryGetData(&f) == S_OK;
}

std::vector<wstring> FileList(IDataObject* data) {
  std::vector<wstring> files;
  FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
  STGMEDIUM m{};
  if (!data || FAILED(data->GetData(&f, &m))) return files;
  HDROP drop = (HDROP)m.hGlobal;
  UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  for (UINT i = 0; i < n; i++) {
    UINT len = DragQueryFileW(drop, i, nullptr, 0);
    if (!len) continue;
    wstring p(len + 1, L'\0');
    p.resize(DragQueryFileW(drop, i, p.data(), len + 1));
    if (!p.empty()) files.push_back(std::move(p));
  }
  ReleaseStgMedium(&m);
  return files;
}

// `inner` is Scintilla's own target. It is a member of the Scintilla object (its AddRef / Release do nothing) and
// outlives this wrapper: Scintilla revokes the window's registration - which releases the wrapper - before it
// is destroyed.
class FileDropTarget final : public IDropTarget {
 public:
  explicit FileDropTarget(IDropTarget* inner) : inner_(inner) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
      *ppv = static_cast<IDropTarget*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    LONG r = InterlockedDecrement(&ref_);
    if (!r) delete this;
    return r;
  }

  STDMETHODIMP DragEnter(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override {
    if (!effect) return E_POINTER;
    files_ = HasFiles(data);
    if (files_) {
      *effect = Allowed(*effect);
      return S_OK;
    }
    return inner_->DragEnter(data, keys, pt, effect);
  }
  STDMETHODIMP DragOver(DWORD keys, POINTL pt, DWORD* effect) override {
    if (!effect) return E_POINTER;
    if (files_) {
      *effect = Allowed(*effect);
      return S_OK;
    }
    return inner_->DragOver(keys, pt, effect);
  }
  STDMETHODIMP DragLeave() override {
    if (files_) {
      files_ = false;
      return S_OK;
    }
    return inner_->DragLeave();
  }
  STDMETHODIMP Drop(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override {
    if (!effect) return E_POINTER;
    if (!files_) return inner_->Drop(data, keys, pt, effect);
    files_ = false;
    return job::Ui([&]() -> HRESULT {
      std::vector<wstring> files = FileList(data);
      *effect = files.empty() ? DROPEFFECT_NONE : Allowed(*effect);
      // Opened after the drop returns: the dragging program (Explorer) waits for this call, and opening a file can
      // show a dialog.
      if (!files.empty())
        RunOnUI([files = std::move(files)] {
          if (g_wb) g_wb->HandleArgs(files, L"");
        });
      return S_OK;
    }, E_OUTOFMEMORY);
  }

 private:
  ~FileDropTarget() = default;
  // Opening a file neither moves nor links it: "copy" is the honest cursor, when the source allows it.
  static DWORD Allowed(DWORD offered) {
    if (offered & DROPEFFECT_COPY) return DROPEFFECT_COPY;
    if (offered & DROPEFFECT_LINK) return DROPEFFECT_LINK;
    return DROPEFFECT_NONE;
  }

  LONG ref_ = 1;
  IDropTarget* inner_;
  bool files_ = false;  // the drag in progress carries files
};

const wchar_t kOleTargetProp[] = L"OleDropTargetInterface";  // where OLE keeps a window's registered target

}  // namespace

void InstallFileDrop(HWND h) {
  auto* inner = (IDropTarget*)GetPropW(h, kOleTargetProp);
  if (!inner) return;  // nothing registered (OLE unavailable): leave it as it is
  if (FAILED(RevokeDragDrop(h))) return;
  auto* t = new FileDropTarget(inner);
  if (FAILED(RegisterDragDrop(h, t))) RegisterDragDrop(h, inner);  // keep text drops working at least
  t->Release();  // the registration holds it now
}

wstring TestFileDrop(HWND target, const wstring& what) {
  auto* dt = (IDropTarget*)GetPropW(target, kOleTargetProp);
  if (!dt) return L"error: no drop target";
  IDataObject* data = nullptr;
  if (what.rfind(L"text:", 0) == 0) {
    wstring text = what.substr(5);
    if (FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&data)))) return L"error: data object";
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    FORMATETC f{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m{};
    m.tymed = TYMED_HGLOBAL;
    m.hGlobal = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (void* p = m.hGlobal ? GlobalLock(m.hGlobal) : nullptr) {
      memcpy(p, text.c_str(), bytes);
      GlobalUnlock(m.hGlobal);
    }
    if (!m.hGlobal || FAILED(data->SetData(&f, &m, TRUE))) {
      if (m.hGlobal) GlobalFree(m.hGlobal);
      data->Release();
      return L"error: set data";
    }
  } else {  // the same data object Explorer hands over for this item
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName(what.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) return L"error: bad path";
    IShellItem* item = nullptr;
    HRESULT hr = SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&item));
    if (SUCCEEDED(hr)) hr = item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data));
    if (item) item->Release();
    CoTaskMemFree(pidl);
    if (FAILED(hr) || !data) return L"error: data object";
  }
  POINT p{60, 30};
  ClientToScreen(target, &p);
  POINTL at{p.x, p.y};
  const DWORD all = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
  DWORD enter = all, over = all, drop = all;
  dt->AddRef();
  HRESULT h1 = dt->DragEnter(data, MK_LBUTTON, at, &enter);
  HRESULT h2 = dt->DragOver(MK_LBUTTON, at, &over);
  HRESULT h3 = S_FALSE;
  if (over != DROPEFFECT_NONE) h3 = dt->Drop(data, 0, at, &drop);
  else dt->DragLeave(), drop = DROPEFFECT_NONE;
  dt->Release();
  data->Release();
  return Format(L"enter=%u over=%u drop=%u hr=%x,%x,%x", (unsigned)enter, (unsigned)over, (unsigned)drop, (unsigned)h1,
                (unsigned)h2, (unsigned)h3);
}
