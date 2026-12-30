// The taskbar button's jump list (see jumplist.h).
#include "jumplist.h"

#include <objbase.h>
#include <propsys.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <thread>

#include "base.h"

using Microsoft::WRL::ComPtr;

namespace {
// PKEY_Title: the text a task shows (a link without it is rejected)
const PROPERTYKEY kTitle = {{0xF29F85E0, 0x4FF9, 0x1068, {0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9}}, 2};

HRESULT AddTask(IObjectCollection* tasks, const wchar_t* exe, const wchar_t* args, const wchar_t* title, const wchar_t* tip) {
  ComPtr<IShellLinkW> link;
  HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
  if (FAILED(hr)) return hr;
  if (FAILED(hr = link->SetPath(exe)) || FAILED(hr = link->SetArguments(args))) return hr;
  link->SetDescription(tip);
  link->SetIconLocation(exe, 0);
  ComPtr<IPropertyStore> props;
  if (FAILED(hr = link.As(&props))) return hr;
  PROPVARIANT v{};  // (SetValue copies the string: nothing to clear)
  v.vt = VT_LPWSTR;
  v.pwszVal = const_cast<wchar_t*>(title);
  if (FAILED(hr = props->SetValue(kTitle, v)) || FAILED(hr = props->Commit())) return hr;
  return tasks->AddObject(link.Get());
}

HRESULT Write() {
  wchar_t exe[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)std::size(exe));
  if (!n || n >= std::size(exe)) return E_FAIL;
  ComPtr<ICustomDestinationList> list;
  HRESULT hr = CoCreateInstance(CLSID_DestinationList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&list));
  if (FAILED(hr)) return hr;
  UINT slots = 0;
  ComPtr<IObjectArray> removed;
  if (FAILED(hr = list->BeginList(&slots, IID_PPV_ARGS(&removed)))) return hr;
  ComPtr<IObjectCollection> tasks;
  hr = CoCreateInstance(CLSID_EnumerableObjectCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tasks));
  // (the same command line as Workbench::NewWindow)
  if (SUCCEEDED(hr)) hr = AddTask(tasks.Get(), exe, L"--new-window --empty", L"新建窗口", L"再打开一个 Glance 窗口");
  if (SUCCEEDED(hr)) hr = list->AddUserTasks(tasks.Get());
  if (SUCCEEDED(hr)) return list->CommitList();
  list->AbortList();
  return hr;
}
}  // namespace

void jumplist::Update() {
  // Off the UI thread: the shell writes a file for this. Failing only means no extra menu item.
  StartJob([] {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return;
    Write();
    CoUninitialize();
  }, kNoMemQuiet);
}
