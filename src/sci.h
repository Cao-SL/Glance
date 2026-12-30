// Thin wrapper around a Scintilla window using the direct function.
#pragma once
#include "base.h"

#include <Scintilla.h>

struct Sci {
  HWND hwnd = nullptr;
  SciFnDirect fn = nullptr;
  sptr_t ptr = 0;

  bool Create(HWND parent, DWORD style = WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS) {
    hwnd = CreateWindowExW(0, L"Scintilla", L"", style, 0, 0, 10, 10, parent, nullptr, g_hInst, nullptr);
    if (!hwnd) return false;
    fn = (SciFnDirect)SendMessageW(hwnd, SCI_GETDIRECTFUNCTION, 0, 0);
    ptr = (sptr_t)SendMessageW(hwnd, SCI_GETDIRECTPOINTER, 0, 0);
    return true;
  }
  sptr_t operator()(unsigned msg, uptr_t w = 0, sptr_t l = 0) const {
    const sptr_t r = fn(ptr, msg, w, l);
    // no memory: what follows would take another text, or none, for this one (Scintilla catches it and goes on)
    if (msg == SCI_GETCHARACTERPOINTER && !r) throw std::bad_alloc();
    if (msg == SCI_SETDOCPOINTER && l && fn(ptr, SCI_GETDOCPOINTER, 0, 0) != l) throw std::bad_alloc();
    return r;
  }
  sptr_t Call(unsigned msg, uptr_t w = 0, sptr_t l = 0) const { return fn(ptr, msg, w, l); }
  sptr_t S(unsigned msg, uptr_t w, const char* s) const { return fn(ptr, msg, w, (sptr_t)s); }

  string Text(sptr_t a, sptr_t b) const {
    if (b <= a) return {};
    string buf((size_t)(b - a) + 1, 0);
    Sci_TextRangeFull tr{{a, b}, buf.data()};
    fn(ptr, SCI_GETTEXTRANGEFULL, 0, (sptr_t)&tr);
    buf.resize((size_t)(b - a));
    return buf;
  }
  string All() const { return Text(0, Call(SCI_GETLENGTH)); }
  string SelText() const {
    sptr_t a = Call(SCI_GETSELECTIONSTART), b = Call(SCI_GETSELECTIONEND);
    return Text(a, b);
  }
  string LineText(sptr_t line) const {
    return Text(Call(SCI_POSITIONFROMLINE, line), Call(SCI_GETLINEENDPOSITION, line));
  }
};
