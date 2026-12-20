#include "macro.h"

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "findbar.h"
#include "gfx.h"
#include "mdedit.h"
#include "quickpick.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

extern "C" int ScintillaQuietCaret;  // (third_party/scintilla/win32/ScintillaWin.cxx)

namespace macro {
namespace {

// ================================================================ the macro
enum class Ev : uint8_t { Sci, Type, NewLine, Cmd, Find, Replace, Key, AutoC, Undo, Redo };
enum : int { kCase = 1, kWord = 2, kRegex = 4 };

struct Event {
  Ev kind = Ev::Sci;
  int msg = 0;       // Sci: the message; Find: 1 next / -1 previous / 0 as typed in the find bar; Replace: 1 all, 0 one; Key: vk; AutoC: prefix bytes
  intptr_t wp = 0;   // Sci: wParam; Key: modifiers
  intptr_t lp = 0;   // Sci: lParam (when it is not text)
  bool hasText = false;  // Sci: lParam is `text`
  bool hasArg = false;   // Cmd: played through the command's handler with `text2`
  int flags = 0;         // Find / Replace: kCase | kWord | kRegex
  string text;   // Type: the text; Sci: lParam; Cmd: the command id; Find / Replace: what is looked for; AutoC: the word
  string text2;  // Replace: the replacement; Cmd: the value
};
using Macro = std::vector<Event>;

constexpr size_t kMaxEvents = 200000;
constexpr int64_t kMaxRuns = 10000000;    // play until the end of the file
constexpr int64_t kMaxTimes = 1000000;    // play N times
constexpr uint64_t kSliceMs = 40;         // a long play paints and looks for Esc this often
constexpr uint64_t kProgressMs = 300;     // and shows its progress from then on

// recording
bool s_rec = false;
Macro s_cur;            // being recorded
bool s_full = false;    // s_cur reached kMaxEvents (said once)
Macro s_last;           // what plays
wstring s_lastName;     // the saved macro it is, "" none
int s_input = 0;        // in a key / character / IME / context-menu message of an editor
int s_keys = 0;         // of them: key messages (Ctrl+Z / Ctrl+Y)
int s_ime = 0;          // of them: IME messages (their composition undoes its own tentative text)
int s_menu = 0;         // of them: the context menu
int s_quiet = 0;        // Glance's own work meanwhile (auto-indent, a command's insides): not recorded
int s_high = 0;         // inside a recorded command / find / key: what it does is not recorded on its own
bool s_charPending = false;  // SCN_CHARADDED of typing: the ReplaceSel that follows is typed text
int s_eolLeft = 0;           // line-end characters of the same Enter still to come (one per caret and EOL byte)
sptr_t s_autocPrefix = -1;   // bytes typed before the completion being accepted
// playing
bool s_playing = false, s_cancel = false, s_progress = false;
int64_t s_playDone = 0, s_playTotal = 0;
std::map<wstring, std::function<bool(const wstring&)>> s_argCmds;
wstring s_timesText = L"10";
// test hook: the last outcome
wstring g_last = L"idle", g_msg;

void Say(const wstring& tag, const wstring& msg, int level = 0) {
  g_last = tag;
  g_msg = msg;
  if (!msg.empty() && g_wb) g_wb->Notify(msg, level);
}

wstring KeyOf(const wchar_t* id, const wchar_t* def) {
  Command* c = cmds::Find(id);
  return c && !c->keys.empty() ? c->keys : def;
}

// ---- what is recorded
// Glance's editing commands that are played again by running them (their own Scintilla messages are not recorded).
bool Recordable(const wstring& id) {
  static const std::unordered_set<wstring> ids = {
      L"editor.toggleComment", L"editor.blockComment", L"editor.copyLineDown", L"editor.copyLineUp",
      L"editor.moveLineUp", L"editor.moveLineDown", L"editor.deleteLines", L"editor.selectNextOccurrence",
      L"editor.selectAllOccurrences", L"editor.changeAll", L"editor.addCursorAbove", L"editor.addCursorBelow",
      L"editor.expandLineSelection", L"editor.insertLineAfter", L"editor.insertLineBefore", L"editor.jumpToBracket",
      L"editor.trimWhitespace", L"editor.joinLines", L"editor.upperCase", L"editor.lowerCase", L"editor.titleCase",
      L"editor.sortAsc", L"editor.sortDesc", L"editor.indentLines", L"editor.outdentLines", L"editor.pasteMarkdown",
      L"markdown.bold", L"markdown.italic", L"markdown.strikethrough", L"markdown.inlineCode", L"markdown.link",
      L"markdown.formatTable", L"markdown.formatAllTables", L"bookmarks.toggle", L"bookmarks.next", L"bookmarks.prev",
      L"text.uniqueLines", L"text.removeEmptyLines", L"text.reverseLines", L"text.sortNatural", L"text.base64Encode",
      L"text.base64Decode", L"text.urlEncode", L"text.urlDecode", L"text.jsonEscape", L"text.jsonUnescape",
      L"text.htmlEscape", L"text.htmlUnescape", L"text.insertUuid", L"text.insertDateTime", L"text.insertIsoDateTime"};
  return ids.count(id) != 0;
}
// editing commands that cannot be recorded (they finish later, or ask): said when run while recording
bool KnownUnrecordable(const wstring& id) {
  return id == L"editor.formatDocument" || id == L"editor.formatSelection" || id == L"text.jsonFormat" ||
         id == L"text.jsonMinify" || id == L"editor.rename" || id == L"workbench.gotoLine" ||
         id.rfind(L"merge.accept", 0) == 0;
}

// Scintilla's macro-recordable messages (Editor::NotifyMacroRecord): the only ones a macro file may hold
bool Macroable(int m) {
  static const std::unordered_set<int> ms = {
      SCI_CUT, SCI_COPY, SCI_PASTE, SCI_CLEAR, SCI_REPLACESEL, SCI_ADDTEXT, SCI_INSERTTEXT, SCI_APPENDTEXT,
      SCI_CLEARALL, SCI_SELECTALL, SCI_GOTOLINE, SCI_GOTOPOS, SCI_SEARCHANCHOR, SCI_SEARCHNEXT, SCI_SEARCHPREV,
      SCI_LINEDOWN, SCI_LINEDOWNEXTEND, SCI_PARADOWN, SCI_PARADOWNEXTEND, SCI_LINEUP, SCI_LINEUPEXTEND, SCI_PARAUP,
      SCI_PARAUPEXTEND, SCI_CHARLEFT, SCI_CHARLEFTEXTEND, SCI_CHARRIGHT, SCI_CHARRIGHTEXTEND, SCI_WORDLEFT,
      SCI_WORDLEFTEXTEND, SCI_WORDRIGHT, SCI_WORDRIGHTEXTEND, SCI_WORDPARTLEFT, SCI_WORDPARTLEFTEXTEND,
      SCI_WORDPARTRIGHT, SCI_WORDPARTRIGHTEXTEND, SCI_WORDLEFTEND, SCI_WORDLEFTENDEXTEND, SCI_WORDRIGHTEND,
      SCI_WORDRIGHTENDEXTEND, SCI_HOME, SCI_HOMEEXTEND, SCI_LINEEND, SCI_LINEENDEXTEND, SCI_HOMEWRAP,
      SCI_HOMEWRAPEXTEND, SCI_LINEENDWRAP, SCI_LINEENDWRAPEXTEND, SCI_DOCUMENTSTART, SCI_DOCUMENTSTARTEXTEND,
      SCI_DOCUMENTEND, SCI_DOCUMENTENDEXTEND, SCI_STUTTEREDPAGEUP, SCI_STUTTEREDPAGEUPEXTEND, SCI_STUTTEREDPAGEDOWN,
      SCI_STUTTEREDPAGEDOWNEXTEND, SCI_PAGEUP, SCI_PAGEUPEXTEND, SCI_PAGEDOWN, SCI_PAGEDOWNEXTEND,
      SCI_EDITTOGGLEOVERTYPE, SCI_CANCEL, SCI_DELETEBACK, SCI_TAB, SCI_LINEINDENT, SCI_BACKTAB, SCI_LINEDEDENT,
      SCI_FORMFEED, SCI_VCHOME, SCI_VCHOMEEXTEND, SCI_VCHOMEWRAP, SCI_VCHOMEWRAPEXTEND, SCI_VCHOMEDISPLAY,
      SCI_VCHOMEDISPLAYEXTEND, SCI_DELWORDLEFT, SCI_DELWORDRIGHT, SCI_DELWORDRIGHTEND, SCI_DELLINELEFT,
      SCI_DELLINERIGHT, SCI_LINECOPY, SCI_LINECUT, SCI_LINEDELETE, SCI_LINETRANSPOSE, SCI_LINEREVERSE,
      SCI_LINEDUPLICATE, SCI_LOWERCASE, SCI_UPPERCASE, SCI_LINESCROLLDOWN, SCI_LINESCROLLUP, SCI_DELETEBACKNOTLINE,
      SCI_HOMEDISPLAY, SCI_HOMEDISPLAYEXTEND, SCI_LINEENDDISPLAY, SCI_LINEENDDISPLAYEXTEND, SCI_SETSELECTIONMODE,
      SCI_LINEDOWNRECTEXTEND, SCI_LINEUPRECTEXTEND, SCI_CHARLEFTRECTEXTEND, SCI_CHARRIGHTRECTEXTEND,
      SCI_HOMERECTEXTEND, SCI_VCHOMERECTEXTEND, SCI_LINEENDRECTEXTEND, SCI_PAGEUPRECTEXTEND, SCI_PAGEDOWNRECTEXTEND,
      SCI_SELECTIONDUPLICATE, SCI_COPYALLOWLINE, SCI_CUTALLOWLINE, SCI_VERTICALCENTRECARET,
      SCI_MOVESELECTEDLINESUP, SCI_MOVESELECTEDLINESDOWN, SCI_SCROLLTOSTART, SCI_SCROLLTOEND};
  return ms.count(m) != 0;
}
bool TextMsg(int m) {
  return m == SCI_REPLACESEL || m == SCI_ADDTEXT || m == SCI_INSERTTEXT || m == SCI_APPENDTEXT || m == SCI_SEARCHNEXT ||
         m == SCI_SEARCHPREV;
}
bool LenMsg(int m) { return m == SCI_ADDTEXT || m == SCI_APPENDTEXT; }  // wParam: the text's length
// the context menu: only its clipboard items and 全选 (its other items are commands, or not recordable)
bool MenuMsg(int m) {
  return m == SCI_CUT || m == SCI_COPY || m == SCI_PASTE || m == SCI_CUTALLOWLINE || m == SCI_COPYALLOWLINE ||
         m == SCI_SELECTALL;
}

int SciFlags(int f) {
  return (f & kCase ? SCFIND_MATCHCASE : 0) | (f & kWord ? SCFIND_WHOLEWORD : 0) |
         (f & kRegex ? SCFIND_REGEXP | SCFIND_CXX11REGEX : 0);
}

void Add(Event e) {
  if (s_cur.size() >= kMaxEvents) {
    if (!s_full) Say(L"full", Format(L"宏太长 (超过 %zu 个操作)，后面的操作不再录制。", kMaxEvents), 1);
    s_full = true;
    return;
  }
  s_eolLeft = 0;
  s_cur.push_back(std::move(e));
}

// the active text editor a command acts on (its text shown in Scintilla)
bool EditorTarget() {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  Doc* d = g ? g->Current() : nullptr;
  return d && d->kind == DocKind::Text && d->sdoc && g->Attached() == d && !g->MdActive() && !g->DiffActive();
}

// ---- commands run while recording (cmds::onRun)
struct RunFrame {
  bool high = false;
  std::weak_ptr<Doc> doc;  // watched for a change by a command that is not recordable
  uint64_t version = 0;
  const Command* cmd = nullptr;
  size_t events = 0;       // recorded before it (what it did itself may be recorded: a find, a key)
};
std::vector<RunFrame> s_frames;

void OnRun(const Command& c, bool begin) {
  if (begin) {
    RunFrame f;
    f.cmd = &c;
    f.events = s_cur.size();
    s_quiet++;
    if (s_rec && s_high == 0 && c.id.rfind(L"macro.", 0) != 0) {
      if (Recordable(c.id) && EditorTarget()) {
        Event e;
        e.kind = Ev::Cmd;
        e.text = Narrow(c.id);
        Add(std::move(e));
        f.high = true;
        s_high++;
      } else if (s_frames.empty() && g_wb && g_wb->ActiveGroup()) {
        if (DocPtr d = g_wb->ActiveGroup()->CurrentPtr()) f.doc = d, f.version = d->version;
        if (KnownUnrecordable(c.id) && EditorTarget()) Say(L"unrecordable", L"宏录制: 「" + c.title + L"」不能录制，回放时不会执行。", 1);
      }
    }
    s_frames.push_back(std::move(f));
    return;
  }
  if (s_frames.empty()) return;
  RunFrame f = std::move(s_frames.back());
  s_frames.pop_back();
  s_quiet--;
  if (f.high) s_high--;
  if (DocPtr d = f.doc.lock(); d && s_rec && d->version != f.version && s_cur.size() == f.events && !KnownUnrecordable(c.id))
    Say(L"unrecordable", L"宏录制: 「" + c.title + L"」改动了文本，但不能录制，回放时不会执行。", 1);
}

// ---- Scintilla's notifications while recording
void OnMacroRecord(EditorGroup* g, SCNotification* n) {
  if (s_input <= 0 || s_quiet > 0 || s_high > 0) return;  // not the user's own keys, or what Glance does meanwhile
  int m = (int)n->message;
  if (s_menu > 0 && !MenuMsg(m)) return;
  bool typed = s_charPending;
  s_charPending = false;
  Sci& s = g->sci;
  // keys that move in (or accept) the completion list rather than in the text
  if (s(SCI_AUTOCACTIVE) && (m == SCI_LINEDOWN || m == SCI_LINEUP || m == SCI_PAGEDOWN || m == SCI_PAGEUP ||
                             m == SCI_VCHOME || m == SCI_LINEEND || m == SCI_TAB))
    return;
  Event e;
  e.kind = Ev::Sci;
  e.msg = m;
  e.hasText = TextMsg(m);
  if (e.hasText) {
    if (n->lParam) e.text = LenMsg(m) ? string((const char*)n->lParam, (size_t)n->wParam) : string((const char*)n->lParam);
  } else {
    e.lp = n->lParam;
  }
  e.wp = LenMsg(m) ? 0 : (intptr_t)n->wParam;
  if (m == SCI_REPLACESEL && typed) {
    if (!e.text.empty() && e.text.find_first_not_of("\r\n") == string::npos) {
      // Enter: each caret's line end comes as its characters one by one; played as one SCI_NEWLINE (the
      // document's own line end, auto-indent)
      if (s_eolLeft > 0) {
        s_eolLeft = std::max(0, s_eolLeft - (int)e.text.size());
        return;
      }
      Event nl;
      nl.kind = Ev::NewLine;
      Add(std::move(nl));
      int eolLen = s(SCI_GETEOLMODE) == SC_EOL_CRLF ? 2 : 1;
      s_eolLeft = std::max(0, (int)s(SCI_GETSELECTIONS) * eolLen - (int)e.text.size());
      return;
    }
    if (!s_cur.empty() && s_cur.back().kind == Ev::Type && s_eolLeft == 0) {
      s_cur.back().text += e.text;
      return;
    }
    e.kind = Ev::Type;
    e.hasText = false;
    Add(std::move(e));
    return;
  }
  Add(std::move(e));
}

// ================================================================ playing
struct Play {
  EditorGroup* g = nullptr;
  DocPtr d;
  intptr_t sdoc = 0;
};

bool GroupAlive(EditorGroup* g) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i) == g) return true;
  return false;
}
bool Still(const Play& p) { return GroupAlive(p.g) && p.g->Attached() == p.d.get() && p.d->sdoc == p.sdoc; }

bool Target(Play& p, wstring& why) {
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g_wb->ActiveDoc();
  if (!g || !d) return why = L"没有打开的文本编辑器。", false;
  if (d->kind == DocKind::Huge) return why = L"此文件很大，以只读的大文件模式打开，不能回放宏。", false;
  if (d->kind != DocKind::Text || !d->sdoc || d->binary || g->Attached() != d || g->MdActive() || g->DiffActive())
    return why = L"宏只能在文本编辑器中回放。", false;
  if (d->loading) return why = L"文件仍在加载。", false;
  if (d->readOnly || g->sci(SCI_GETREADONLY)) return why = L"文档是只读的，不能回放宏。", false;
  p.g = g;
  p.d = g->CurrentPtr();
  p.sdoc = d->sdoc;
  return true;
}

// While a long play runs: painting goes on, Esc cancels, other input is dropped (it would act on a document in
// the middle of the play). Timers and posted work wait until the play ends.
void Pump(HWND view) {
  RedrawWindow(view, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);  // (scroll bars: not repainted while playing)
  MSG m;
  auto quit = [&] {
    if (m.message != WM_QUIT) return false;
    PostQuitMessage((int)m.wParam);
    s_cancel = true;
    return true;
  };
  while (PeekMessageW(&m, nullptr, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE))
    if (!quit() && m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) s_cancel = true;
  while (PeekMessageW(&m, nullptr, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE)) quit();
  while (PeekMessageW(&m, nullptr, WM_NCMOUSEMOVE, WM_NCXBUTTONDBLCLK, PM_REMOVE)) quit();
  for (int i = 0; i < 32 && PeekMessageW(&m, nullptr, WM_PAINT, WM_PAINT, PM_REMOVE); i++)
    if (!quit()) DispatchMessageW(&m);
}

// typing as the keyboard does it (every caret, overtype, auto-indent and closing brackets as when recorded)
void TypeText(Sci& s, const string& text) {
  wstring w = Widen(text);
  for (wchar_t ch : w) {
    if (ch < 0x20 || ch == 0x7F) {  // (not typed through WM_CHAR: as it is)
      string u = Narrow(wstring(1, ch));
      s(SCI_REPLACESEL, 0, (sptr_t)u.c_str());
    } else {
      SendMessageW(s.hwnd, WM_CHAR, ch, 1);
    }
  }
}

// from the selection on (no wrapping: a macro that searches ends where the matches end)
bool FindFrom(Sci& s, const string& needle, int flags, int dir) {
  s(SCI_SETSEARCHFLAGS, SciFlags(flags));
  sptr_t len = s(SCI_GETLENGTH), a = s(SCI_GETSELECTIONSTART), b = s(SCI_GETSELECTIONEND);
  auto search = [&](sptr_t from, sptr_t to, sptr_t& p, sptr_t& e) {
    s(SCI_SETTARGETRANGE, from, to);
    p = s(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
    e = p >= 0 ? s(SCI_GETTARGETEND) : -1;
    return p >= 0;
  };
  sptr_t p = -1, e = -1;
  if (dir == 0) {  // as the find bar searches while its text is typed: from the start of the selection on
    if (!search(a, len, p, e)) return false;
  } else if (dir > 0) {
    if (!search(b, len, p, e)) return false;
    if (e == p && p == b && a == b) {  // an empty match where the caret already is: the next one
      if (b >= len || !search(s(SCI_POSITIONAFTER, b), len, p, e)) return false;
    }
  } else {
    if (!search(a, 0, p, e)) return false;
    if (e == p && p == a && a == b) {
      if (a <= 0 || !search(s(SCI_POSITIONBEFORE, a), 0, p, e)) return false;
    }
  }
  s(SCI_SETSEL, p, e);
  return true;
}

bool PlayEvent(const Play& p, const Event& e, wstring& why, bool& findFailed) {
  Sci& s = p.g->sci;
  switch (e.kind) {
    case Ev::Sci: {
      uptr_t wp = LenMsg(e.msg) ? e.text.size() : (uptr_t)e.wp;
      sptr_t lp = e.hasText ? (sptr_t)e.text.c_str() : e.lp;
      s(e.msg, wp, lp);
      return true;
    }
    case Ev::Type: TypeText(s, e.text); return true;
    case Ev::NewLine: s(SCI_NEWLINE); return true;
    case Ev::Undo: s(SCI_UNDO); return true;
    case Ev::Redo: s(SCI_REDO); return true;
    case Ev::Key: {  // the Markdown helpers' key, else what the key does without them
      UINT vk = (UINT)e.msg;
      unsigned mods = (unsigned)e.wp;
      bool h = mdedit::KeyDown(*p.g, vk, mods);
      mdedit::EatChar(0);  // (no character follows)
      if (!h) {
        if (vk == VK_RETURN) s(SCI_NEWLINE);
        else if (vk == VK_TAB) s((mods & MOD_SHIFT_) ? SCI_BACKTAB : SCI_TAB);
        else if (vk == 'V' || vk == VK_INSERT) s(SCI_PASTE);
      }
      return true;
    }
    case Ev::AutoC: {  // the word typed so far becomes the completion
      sptr_t c = s(SCI_GETCURRENTPOS), ls = s(SCI_POSITIONFROMLINE, s(SCI_LINEFROMPOSITION, c));
      sptr_t a = std::max(ls, c - (sptr_t)e.msg);
      s(SCI_SETTARGETRANGE, a, c);
      s(SCI_REPLACETARGET, e.text.size(), (sptr_t)e.text.data());
      s(SCI_SETEMPTYSELECTION, a + (sptr_t)e.text.size());
      return true;
    }
    case Ev::Find:
      if (FindFrom(s, e.text, e.flags, e.msg)) return true;
      findFailed = true;
      why = L"查找「" + Widen(e.text) + L"」没有更多匹配";
      return false;
    case Ev::Replace: {
      s(SCI_SETSEARCHFLAGS, SciFlags(e.flags));
      unsigned replMsg = (e.flags & kRegex) ? SCI_REPLACETARGETRE : SCI_REPLACETARGET;
      const string& needle = e.text;
      if (e.msg) {  // replace all
        sptr_t pos = 0;
        for (;;) {
          sptr_t len = s(SCI_GETLENGTH);
          if (pos > len) break;
          s(SCI_SETTARGETRANGE, pos, len);
          sptr_t q = s(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
          if (q < 0) break;
          sptr_t qe = s(SCI_GETTARGETEND);
          sptr_t rl = s(replMsg, e.text2.size(), (sptr_t)e.text2.c_str());
          pos = q + rl;
          if (qe == q) {  // an empty match: on from the next character (not into the middle of one)
            if (pos >= s(SCI_GETLENGTH)) break;
            pos = s(SCI_POSITIONAFTER, pos);
          }
        }
        return true;
      }
      // the selection if it is a match, then the next one
      bool replaced = false;
      sptr_t a = s(SCI_GETSELECTIONSTART), b = s(SCI_GETSELECTIONEND);
      s(SCI_SETTARGETRANGE, a, b);
      sptr_t q = s(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
      if (q == a && s(SCI_GETTARGETEND) == b && b > a) {
        sptr_t rl = s(replMsg, e.text2.size(), (sptr_t)e.text2.c_str());
        s(SCI_SETSEL, a + rl, a + rl);
        replaced = true;
      }
      if (FindFrom(s, needle, e.flags, 1) || replaced) return true;
      findFailed = true;
      why = L"替换: 「" + Widen(needle) + L"」没有更多匹配";
      return false;
    }
    case Ev::Cmd: {
      wstring id = Widen(e.text);
      if (e.hasArg) {
        auto it = s_argCmds.find(id);
        if (it == s_argCmds.end()) return why = L"未知的命令 " + id, false;
        if (!it->second(Widen(e.text2))) return why = L"「" + id + L"」没有执行 (见状态栏消息)", false;
        return true;
      }
      Command* c = cmds::Find(id);
      if (!c || !Recordable(id)) return why = L"宏中的命令 " + id + L" 不能回放", false;
      if (!cmds::Run(id)) return why = L"命令「" + c->title + L"」当前不可用", false;
      return true;
    }
  }
  return true;
}

bool HasUndo(const Macro& m) {
  for (auto& e : m)
    if (e.kind == Ev::Undo || e.kind == Ev::Redo) return true;
  return false;
}

// times < 0: until the end of the file
void PlayMacro(Macro m, int64_t times) {  // (m by value: s_last may be replaced while the play lets messages through)
  if (s_playing) return;
  if (s_rec) return Say(L"refused", L"正在录制宏。请先停止录制 (" + KeyOf(L"macro.stopRecording", L"Ctrl+Alt+R") + L")。", 1);
  if (m.empty()) return Say(L"refused", L"还没有录制宏。按 " + KeyOf(L"macro.startRecording", L"Ctrl+Alt+R") + L" 开始录制。", 1);
  Play p;
  wstring why;
  if (!Target(p, why)) return Say(L"refused", why, 1);
  Sci& s = p.g->sci;
  if (GetFocus() != s.hwnd) p.g->FocusEditor();  // (the macro's commands act on the focused editor)
  s_playing = true;
  s_cancel = s_progress = false;
  s_playDone = 0;
  s_playTotal = times;
  bool group = !HasUndo(m);  // (an undo inside one undo group would undo the play itself)
  ScintillaQuietCaret = 1;  // (no system caret / accessibility event per caret move: they are slow)
  ScopeExit loud{[] { ScintillaQuietCaret = 0; }};
  if (group) s(SCI_BEGINUNDOACTION);
  uint64_t t0 = NowMs(), lastPump = t0;
  int64_t runs = 0;
  bool failed = false, findFailed = false, lost = false, eof = false, stuck = false, capped = false;
  auto dist = [&] { return s(SCI_GETLENGTH) - s(SCI_GETCURRENTPOS); };
  auto caretLine = [&] { return s(SCI_LINEFROMPOSITION, s(SCI_GETCURRENTPOS)); };
  sptr_t prevDist = dist(), prevLine = caretLine();
  for (bool stop = false; !stop;) {
    for (auto& e : m) {
      if (!PlayEvent(p, e, why, findFailed)) {
        failed = stop = true;
        break;
      }
      if (e.kind == Ev::Cmd && !Still(p)) {
        lost = stop = true;
        break;
      }
      if (uint64_t now = NowMs(); now - lastPump >= kSliceMs) {
        if (!s_progress && now - t0 >= kProgressMs) s_progress = true;
        if (s_progress) g_wb->UpdateStatus();
        Pump(s.hwnd);
        lastPump = NowMs();
        if (!Still(p)) {
          lost = stop = true;
          break;
        }
        if (s_cancel) {
          stop = true;
          break;
        }
      }
    }
    if (stop) break;
    s_playDone = ++runs;
    if (times >= 0) {
      if (runs >= times) break;
    } else {
      sptr_t dd = dist(), line = caretLine();
      // At the end of the text: done, unless the run went on to the last line and it has text (a file without a
      // line end after its last line: the end of that line is the end of the text). That line is played once
      // more; the next run then ends the play (at the end again, or no nearer to it).
      bool lastLine = dd <= 0 && prevDist > 0 && line > prevLine && s(SCI_POSITIONFROMLINE, line) < s(SCI_GETLENGTH);
      if (dd <= 0 && !lastLine) eof = true;
      else if (dd >= prevDist && !lastLine) stuck = true;
      else if (runs >= kMaxRuns) capped = true;
      if (eof || stuck || capped) break;
      prevDist = dd;
      prevLine = line;
    }
  }
  if (group) {
    if (GroupAlive(p.g) && p.g->Attached() == p.d.get() && p.d->sdoc == p.sdoc) {
      s(SCI_ENDUNDOACTION);
    } else if (p.d->sdoc == p.sdoc && p.sdoc) {  // (the editor shows another document now: closed in that one)
      Sci& h = HelperSci();
      h(SCI_SETDOCPOINTER, 0, p.sdoc);
      h(SCI_ENDUNDOACTION);
      h(SCI_SETDOCPOINTER, 0, 0);
    }
  }
  ScintillaQuietCaret = 0;
  if (!lost) {
    s(SCI_ENSUREVISIBLEENFORCEPOLICY, s(SCI_LINEFROMPOSITION, s(SCI_GETCURRENTPOS)));
    s(SCI_SCROLLCARET);
    int period = (int)s(SCI_GETCARETPERIOD);  // (the system caret and the blinking where the caret is now)
    s(SCI_SETCARETPERIOD, period + 1);
    s(SCI_SETCARETPERIOD, period);
    NotifyWinEvent(EVENT_OBJECT_LOCATIONCHANGE, s.hwnd, OBJID_CARET, CHILDID_SELF);
    RedrawWindow(s.hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
  }
  s_playing = s_progress = false;
  g_wb->UpdateStatus();
  wstring undo = group ? L"可按 Ctrl+Z 一步撤销。" : L"";
  if (lost) return Say(Format(L"lost runs=%lld", runs), Format(L"宏已停止 (完成 %lld 次): 编辑器切换到了其他文档。", runs) + undo, 1);
  if (s_cancel) return Say(Format(L"cancelled runs=%lld", runs), Format(L"已取消回放 (完成 %lld 次)。", runs) + undo, 1);
  if (failed && !(times < 0 && findFailed && runs > 0)) {
    if (times == 1) return Say(L"failed runs=0", L"宏已停止: " + why + L"。", 1);
    return Say(Format(L"failed runs=%lld", runs), Format(L"宏在第 %lld 次回放时停止: ", runs + 1) + why + L"。", 1);
  }
  if (times < 0) {
    wstring how = failed ? L"查找已没有更多匹配" : eof ? L"已到文件末尾" : stuck ? L"光标不再向文件末尾前进" : L"已达到上限";
    return Say(Format(L"done runs=%lld end=%s", runs, failed ? L"find" : eof ? L"eof" : stuck ? L"stuck" : L"cap"),
               Format(L"已回放宏 %lld 次 (", runs) + how + L")。");
  }
  if (times == 1) return Say(L"done runs=1", L"");
  Say(Format(L"done runs=%lld", runs), Format(L"已回放宏 %lld 次。", runs));
}

// ================================================================ saved macros (glance-macros.txt)
wstring FilePath() { return PathJoin(PathParent(settings::Path()), L"glance-macros.txt"); }

string Esc(std::string_view t) {
  string r;
  for (size_t i = 0; i < t.size(); i++) {
    unsigned char c = (unsigned char)t[i];
    if (c == '\\') r += "\\\\";
    else if (c == '\n') r += "\\n";
    else if (c == '\r') r += "\\r";
    else if (c == '\t') r += "\\t";
    else if (c < 0x20 || c == 0x7F) {
      char b[8];
      snprintf(b, sizeof b, "\\x%02X", c);
      r += b;
    } else if (c == ' ' && i + 1 == t.size()) r += "\\s";  // (a trailing space survives editors that trim)
    else r += (char)c;
  }
  return r;
}
string Unesc(std::string_view t) {
  string r;
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] != '\\' || i + 1 >= t.size()) {
      r += t[i];
      continue;
    }
    char c = t[++i];
    if (c == 'n') r += '\n';
    else if (c == 'r') r += '\r';
    else if (c == 't') r += '\t';
    else if (c == 's') r += ' ';
    else if (c == 'x' && i + 2 < t.size()) {
      int v = 0;
      bool ok = true;
      for (int k = 1; k <= 2 && ok; k++) {
        char h = t[i + k];
        int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
        if (d < 0) ok = false;
        else v = v * 16 + d;
      }
      if (ok) r += (char)v, i += 2;
      else r += c;
    } else r += c;  // (\\ and anything else: the character)
  }
  return r;
}
string FlagText(int f) {
  string r = string(f & kCase ? "c" : "") + (f & kWord ? "w" : "") + (f & kRegex ? "r" : "");
  return r.empty() ? "-" : r;
}
int ParseFlags(std::string_view t) {
  return (t.find('c') != string::npos ? kCase : 0) | (t.find('w') != string::npos ? kWord : 0) |
         (t.find('r') != string::npos ? kRegex : 0);
}

string Serialize(const Event& e) {
  char b[96];
  switch (e.kind) {
    case Ev::Sci:
      if (e.hasText) return snprintf(b, sizeof b, "scitext %d %lld ", e.msg, (long long)e.wp), b + Esc(e.text);
      snprintf(b, sizeof b, "sci %d %lld %lld", e.msg, (long long)e.wp, (long long)e.lp);
      return b;
    case Ev::Type: return "type " + Esc(e.text);
    case Ev::NewLine: return "nl";
    case Ev::Undo: return "undo";
    case Ev::Redo: return "redo";
    case Ev::Cmd: return e.hasArg ? "cmdarg " + e.text + " " + Esc(e.text2) : "cmd " + e.text;
    case Ev::Find: return snprintf(b, sizeof b, "find %d %s ", e.msg, FlagText(e.flags).c_str()), b + Esc(e.text);
    case Ev::Replace:
      return snprintf(b, sizeof b, "replace %d %s ", e.msg, FlagText(e.flags).c_str()), b + Esc(e.text) + "\t" + Esc(e.text2);
    case Ev::Key: snprintf(b, sizeof b, "key %d %lld", e.msg, (long long)e.wp); return b;
    case Ev::AutoC: return snprintf(b, sizeof b, "autoc %d ", e.msg), b + Esc(e.text);
  }
  return "";
}

// the next space-separated word of `rest` (advanced past it and one space)
std::string_view Word(std::string_view& rest) {
  size_t sp = rest.find(' ');
  std::string_view w = rest.substr(0, sp);
  rest = sp == string::npos ? std::string_view() : rest.substr(sp + 1);
  return w;
}
bool Num(std::string_view w, long long& v) {
  if (w.empty() || w.size() > 20) return false;
  string t(w);
  char* end = nullptr;
  v = strtoll(t.c_str(), &end, 10);
  return end && *end == 0;
}

bool Parse(std::string_view line, Event& e) {
  std::string_view rest = line;
  std::string_view k = Word(rest);
  long long a = 0, b = 0, c = 0;
  e = Event();
  if (k == "sci" || k == "scitext") {
    if (!Num(Word(rest), a) || !Num(Word(rest), b) || !Macroable((int)a)) return false;
    e.kind = Ev::Sci;
    e.msg = (int)a;
    e.hasText = k == "scitext";
    if (e.hasText != TextMsg(e.msg)) return false;
    e.wp = (intptr_t)b;
    if (e.hasText) e.text = Unesc(rest);
    else if (!Num(rest, c)) return false;
    else e.lp = (intptr_t)c;
    if (LenMsg(e.msg)) e.wp = 0;
    return true;
  }
  if (k == "type") return e.kind = Ev::Type, e.text = Unesc(rest), !e.text.empty();
  if (k == "nl" && rest.empty()) return e.kind = Ev::NewLine, true;
  if (k == "undo" && rest.empty()) return e.kind = Ev::Undo, true;
  if (k == "redo" && rest.empty()) return e.kind = Ev::Redo, true;
  if (k == "cmd") return e.kind = Ev::Cmd, e.text = string(rest), !e.text.empty() && e.text.find(' ') == string::npos;
  if (k == "cmdarg") {
    e.kind = Ev::Cmd;
    e.hasArg = true;
    e.text = string(Word(rest));
    e.text2 = Unesc(rest);
    return !e.text.empty();
  }
  if (k == "find" || k == "replace") {
    if (!Num(Word(rest), a)) return false;
    e.kind = k == "find" ? Ev::Find : Ev::Replace;
    e.msg = (int)a;
    e.flags = ParseFlags(Word(rest));
    if (e.kind == Ev::Find) {
      if (e.msg != 1 && e.msg != -1 && e.msg != 0) return false;
      e.text = Unesc(rest);
    } else {
      if (e.msg != 0 && e.msg != 1) return false;
      size_t tab = rest.find('\t');
      if (tab == string::npos) return false;
      e.text = Unesc(rest.substr(0, tab));
      e.text2 = Unesc(rest.substr(tab + 1));
    }
    return !e.text.empty();
  }
  if (k == "key") {
    if (!Num(Word(rest), a) || !Num(rest, b)) return false;
    if (a != VK_RETURN && a != VK_TAB && a != 'V' && a != VK_INSERT) return false;
    return e.kind = Ev::Key, e.msg = (int)a, e.wp = (intptr_t)b, true;
  }
  if (k == "autoc") {
    if (!Num(Word(rest), a) || a < 0 || a > 4096) return false;
    return e.kind = Ev::AutoC, e.msg = (int)a, e.text = Unesc(rest), !e.text.empty();
  }
  return false;
}

string SerializeMacro(const Macro& m) {
  string r;
  for (auto& e : m) r += Serialize(e) + "\n";
  return r;
}
// lines (blank and # comment lines skipped); false: a line that is not an action (bad = its number)
bool ParseMacro(const std::vector<std::string_view>& lines, Macro& m, size_t* bad = nullptr) {
  m.clear();
  for (size_t i = 0; i < lines.size(); i++) {
    std::string_view l = lines[i];
    if (l.empty() || l[0] == '#') continue;
    Event e;
    if (!Parse(l, e)) {
      if (bad) *bad = i + 1;
      return false;
    }
    m.push_back(std::move(e));
  }
  return true;
}

std::vector<std::string_view> Lines(std::string_view t) {
  std::vector<std::string_view> r;
  size_t p = 0;
  while (p < t.size()) {
    size_t e = t.find('\n', p);
    if (e == string::npos) e = t.size();
    std::string_view l = t.substr(p, e - p);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    r.push_back(l);
    p = e + 1;
  }
  return r;
}

struct Saved {
  wstring name;
  Macro m;
  size_t badLine = 0;  // a line (counted in the block) that is not an action: kept as written, not played
  string raw;          // the block as it was in the file (comments too), written back unless replaced
};
string s_head;  // the lines before the first macro (comments) as read by the last LoadSaved: written back as they were

// false: the file is there but could not be read (it is then not written over)
bool LoadSaved(std::vector<Saved>& out, wstring& err) {
  out.clear();
  s_head.clear();
  wstring path = FilePath();
  if (!IsFile(path)) return true;
  string raw;
  if (!ReadAll(path, raw, 64u << 20)) return err = L"无法读取 " + path, false;
  if (raw.size() >= 3 && raw.compare(0, 3, "\xEF\xBB\xBF") == 0) raw.erase(0, 3);
  std::vector<std::string_view> block;
  wstring name;
  bool have = false;
  auto flush = [&] {
    if (!have) return;
    while (!block.empty() && block.back().empty()) block.pop_back();
    Saved s;
    s.name = name;
    for (auto l : block) s.raw += string(l) + "\n";
    if (!ParseMacro(block, s.m, &s.badLine)) s.m.clear();
    else if (s.m.empty()) s.badLine = 1;
    out.push_back(std::move(s));
    block.clear();
  };
  for (std::string_view l : Lines(raw)) {
    if (l.size() >= 2 && l.front() == '[' && l.back() == ']') {
      flush();
      name = Widen(l.substr(1, l.size() - 2));
      have = true;
    } else if (have) {
      block.push_back(l);
    } else if (!l.empty() || !s_head.empty()) {
      s_head += string(l) + "\n";
    }
  }
  flush();
  while (s_head.size() >= 2 && s_head.compare(s_head.size() - 2, 2, "\n\n") == 0) s_head.pop_back();
  return true;
}

bool WriteSaved(const std::vector<Saved>& all, wstring& err) {
  string t = s_head.empty() ? "# Glance 键盘宏 (UTF-8)。每个宏以 [名称] 开头，下面每行一个操作。\n" : s_head;
  for (auto& s : all) t += "\n[" + Narrow(s.name) + "]\n" + (s.raw.empty() ? SerializeMacro(s.m) : s.raw);
  if (!WriteAtomic(FilePath(), t, &err)) {
    if (err.empty()) err = L"无法写入 " + FilePath();
    return false;
  }
  return true;
}

bool ValidName(const wstring& n, wstring& why) {
  if (n.empty()) return why = L"宏名称不能为空。", false;
  if (n.size() > 64) return why = L"宏名称太长 (最多 64 个字符)。", false;
  for (wchar_t c : n)
    if (c < 0x20 || c == L'[' || c == L']') return why = L"宏名称不能包含 [ ] 或控制字符。", false;
  return true;
}

// ---- descriptions (the list of saved macros)
wstring Short(const wstring& t) {
  wstring r;
  for (wchar_t c : t) r += c == L'\n' || c == L'\r' ? L'↵' : c == L'\t' ? L'→' : c;
  return r.size() > 16 ? r.substr(0, 15) + L"…" : r;
}
wstring Describe(const Event& e) {
  switch (e.kind) {
    case Ev::Type: return L"输入「" + Short(Widen(e.text)) + L"」";
    case Ev::NewLine: return L"Enter";
    case Ev::Undo: return L"撤销";
    case Ev::Redo: return L"重做";
    case Ev::Key: return e.msg == VK_RETURN ? L"Enter" : e.msg == VK_TAB ? ((e.wp & MOD_SHIFT_) ? L"Shift+Tab" : L"Tab") : L"粘贴";
    case Ev::AutoC: return L"补全「" + Short(Widen(e.text)) + L"」";
    case Ev::Find: return wstring(e.msg < 0 ? L"查找上一个「" : L"查找「") + Short(Widen(e.text)) + L"」";
    case Ev::Replace: return wstring(e.msg ? L"全部替换「" : L"替换「") + Short(Widen(e.text)) + L"」";
    case Ev::Cmd: {
      Command* c = cmds::Find(Widen(e.text));
      wstring t = c ? c->title : Widen(e.text);
      if (t.rfind(L"文本: ", 0) == 0) t = t.substr(4);
      if (!e.hasArg) return t;
      if (size_t p = t.find(L" ("); p != wstring::npos) t.resize(p);  // "插入序号 (每个光标 ...)..." -> "插入序号"
      while (!t.empty() && t.back() == L'.') t.pop_back();
      return t + L"「" + Short(Widen(e.text2)) + L"」";
    }
    case Ev::Sci: break;
  }
  static const std::pair<int, const wchar_t*> names[] = {
      {SCI_LINEDOWN, L"↓"}, {SCI_LINEUP, L"↑"}, {SCI_CHARLEFT, L"←"}, {SCI_CHARRIGHT, L"→"},
      {SCI_LINEDOWNEXTEND, L"Shift+↓"}, {SCI_LINEUPEXTEND, L"Shift+↑"}, {SCI_CHARLEFTEXTEND, L"Shift+←"},
      {SCI_CHARRIGHTEXTEND, L"Shift+→"}, {SCI_WORDLEFT, L"Ctrl+←"}, {SCI_WORDRIGHT, L"Ctrl+→"},
      {SCI_WORDLEFTEXTEND, L"Ctrl+Shift+←"}, {SCI_WORDRIGHTEXTEND, L"Ctrl+Shift+→"}, {SCI_VCHOMEWRAP, L"Home"},
      {SCI_VCHOME, L"Home"}, {SCI_HOME, L"Home"}, {SCI_LINEENDWRAP, L"End"}, {SCI_LINEEND, L"End"},
      {SCI_VCHOMEWRAPEXTEND, L"Shift+Home"}, {SCI_LINEENDWRAPEXTEND, L"Shift+End"}, {SCI_DELETEBACK, L"Backspace"},
      {SCI_CLEAR, L"Delete"}, {SCI_TAB, L"Tab"}, {SCI_BACKTAB, L"Shift+Tab"}, {SCI_PASTE, L"粘贴"},
      {SCI_COPY, L"复制"}, {SCI_COPYALLOWLINE, L"复制"}, {SCI_CUT, L"剪切"}, {SCI_CUTALLOWLINE, L"剪切"},
      {SCI_SELECTALL, L"全选"}, {SCI_DOCUMENTSTART, L"Ctrl+Home"}, {SCI_DOCUMENTEND, L"Ctrl+End"},
      {SCI_PAGEDOWN, L"PageDown"}, {SCI_PAGEUP, L"PageUp"}, {SCI_DELWORDLEFT, L"Ctrl+Backspace"},
      {SCI_DELWORDRIGHT, L"Ctrl+Delete"}, {SCI_CANCEL, L"Esc"}};
  for (auto& [m, n] : names)
    if (m == e.msg) return n;
  return L"按键";
}
wstring Summary(const Macro& m) {
  wstring r;
  size_t n = 0;
  for (auto& e : m) {
    if (n++ == 6) {
      r += L" …";
      break;
    }
    if (!r.empty()) r += L" · ";
    r += Describe(e);
  }
  return r;
}

// ================================================================ commands
void StartRecording() {
  if (s_rec || s_playing) return;
  s_rec = true;
  s_cur.clear();
  s_full = s_charPending = false;
  s_eolLeft = 0;
  s_autocPrefix = -1;
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->sci(SCI_STARTRECORD);
  g_wb->UpdateStatus();
  Say(L"recording", L"开始录制宏: 编辑器中的按键、输入和编辑命令会被录制。按 " + KeyOf(L"macro.stopRecording", L"Ctrl+Alt+R") + L" 停止。");
}

void StopRecording() {
  if (!s_rec) return;
  s_rec = false;
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->sci(SCI_STOPRECORD);
  g_wb->UpdateStatus();
  if (s_cur.empty())
    return Say(L"empty", wstring(L"没有录制到任何操作") + (s_last.empty() ? L"。" : L"，上一个宏保持不变。"), 1);
  s_last = std::move(s_cur);
  s_cur.clear();
  s_lastName.clear();
  Say(Format(L"recorded events=%zu", s_last.size()),
      Format(L"宏已录制 (%zu 个操作)。按 ", s_last.size()) + KeyOf(L"macro.play", L"Ctrl+Alt+P") + L" 回放，或用「宏: 保存上一个宏...」保存。");
}

bool SaveAs(const wstring& rawName, bool ask) {
  wstring name = Trim(rawName), why, err;
  if (s_last.empty()) return Say(L"refused", L"还没有录制宏。", 1), false;
  if (!ValidName(name, why)) return Say(L"refused", why, 1), false;
  std::vector<Saved> all;
  if (!LoadSaved(all, err)) return Say(L"error", L"保存宏失败: " + err, 2), false;
  auto it = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return s.name == name; });
  if (it != all.end()) {
    if (ask && MessageBoxW(g_mainHwnd, (L"已有名为「" + name + L"」的宏。要替换它吗？").c_str(), L"保存宏",
                           MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
      return Say(L"kept", L""), false;
    it->m = s_last;
    it->raw.clear();
    it->badLine = 0;
  } else {
    all.push_back({name, s_last});
  }
  if (!WriteSaved(all, err)) return Say(L"error", L"保存宏失败: " + err, 2), false;
  s_lastName = name;
  Say(L"saved " + name, L"宏「" + name + L"」已保存 (" + FilePath() + L")。");
  return true;
}

bool RunSaved(const wstring& name) {
  if (s_rec) return Say(L"refused", L"正在录制宏。请先停止录制。", 1), false;
  if (s_playing) return Say(L"refused", L"正在回放宏。", 1), false;
  std::vector<Saved> all;
  wstring err;
  if (!LoadSaved(all, err)) return Say(L"error", err, 2), false;
  for (auto& s : all)
    if (s.name == name) {
      if (s.badLine)
        return Say(L"refused", Format(L"宏「%s」的第 %zu 行无法识别，请在 ", name.c_str(), s.badLine) + FilePath() + L" 中修改。", 1), false;
      s_last = s.m;
      s_lastName = name;
      PlayMacro(s_last, 1);
      return true;
    }
  return Say(L"refused", L"没有名为「" + name + L"」的宏。", 1), false;
}

bool DeleteSaved(const wstring& name, bool ask) {
  std::vector<Saved> all;
  wstring err;
  if (!LoadSaved(all, err)) return Say(L"error", err, 2), false;
  auto it = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return s.name == name; });
  if (it == all.end()) return Say(L"refused", L"没有名为「" + name + L"」的宏。", 1), false;
  if (ask && MessageBoxW(g_mainHwnd, (L"删除宏「" + name + L"」？此操作无法撤销。").c_str(), L"删除宏",
                         MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
    return Say(L"kept", L""), false;
  all.erase(it);
  if (!WriteSaved(all, err)) return Say(L"error", L"删除宏失败: " + err, 2), false;
  if (s_lastName == name) s_lastName.clear();
  Say(L"deleted " + name, L"宏「" + name + L"」已删除。");
  return true;
}

// a list of the saved macros; accept(name)
void PickSaved(const wstring& placeholder, std::function<void(const wstring&)> accept) {
  std::vector<Saved> all;
  wstring err;
  if (!LoadSaved(all, err)) return Say(L"error", err, 2);
  if (all.empty()) return Say(L"none", L"还没有保存的宏。录制后用「宏: 保存上一个宏...」保存。", 1);
  std::vector<PickItem> items;
  for (auto& s : all) {
    PickItem it;
    it.label = s.name;
    it.desc = s.badLine ? Format(L"第 %zu 行无法识别", s.badLine) : Format(L"%zu 个操作", s.m.size());
    it.detail = Summary(s.m);
    wstring n = s.name;
    it.accept = [accept, n] { accept(n); };
    items.push_back(std::move(it));
  }
  g_wb->quick->OpenList(placeholder, std::move(items));
}

void AskTimes() {
  if (s_rec) return PlayMacro(s_last, 1);  // (says why not)
  if (s_last.empty()) return PlayMacro(s_last, 1);
  g_wb->quick->OpenInput(Format(L"回放次数 (1 – %lld)", kMaxTimes), s_timesText, [](const wstring& text) {
    wstring t = Trim(text);
    long long n = 0;
    if (!Num(Narrow(t), n) || n < 1 || n > kMaxTimes)
      return Say(L"refused", Format(L"请输入 1 到 %lld 之间的次数。", kMaxTimes), 1);
    s_timesText = t;
    PlayMacro(s_last, n);
  });
}

void AskSave() {
  if (s_rec) return Say(L"refused", L"正在录制宏。请先停止录制。", 1);
  if (s_last.empty()) return Say(L"refused", L"还没有录制宏。按 " + KeyOf(L"macro.startRecording", L"Ctrl+Alt+R") + L" 开始录制。", 1);
  g_wb->quick->OpenInput(L"宏名称 (保存后可用「宏: 运行已保存的宏...」运行)", s_lastName, [](const wstring& text) { SaveAs(text, true); });
}
}  // namespace

// ================================================================ API
bool Recording() { return s_rec; }
bool Playing() { return s_playing; }
void CancelPlay() { s_cancel = s_playing; }

void RegisterCommands() {
  cmds::onRun = OnRun;
  auto idle = [] { return !s_playing; };
  cmds::Add(L"macro.startRecording", L"宏: 开始录制", L"Ctrl+Alt+R", StartRecording, [] { return !s_rec && !s_playing; });
  cmds::Add(L"macro.stopRecording", L"宏: 停止录制", L"Ctrl+Alt+R", StopRecording, [] { return s_rec; });
  cmds::Add(L"macro.play", L"宏: 回放上一个宏", L"Ctrl+Alt+P", [] { PlayMacro(s_last, 1); }, idle);
  cmds::Add(L"macro.playTimes", L"宏: 回放多次...", L"", AskTimes, idle);
  cmds::Add(L"macro.playToEnd", L"宏: 回放到文件末尾", L"", [] { PlayMacro(s_last, -1); }, idle);
  cmds::Add(L"macro.save", L"宏: 保存上一个宏...", L"", AskSave, idle);
  cmds::Add(L"macro.run", L"宏: 运行已保存的宏...", L"", [] {
    if (s_rec) return Say(L"refused", L"正在录制宏。请先停止录制。", 1);
    PickSaved(L"选择要运行的宏 (之后 " + KeyOf(L"macro.play", L"Ctrl+Alt+P") + L" 会再次回放它)", [](const wstring& n) { RunSaved(n); });
  }, idle);
  cmds::Add(L"macro.delete", L"宏: 删除已保存的宏...", L"", [] {
    PickSaved(L"选择要删除的宏", [](const wstring& n) { DeleteSaved(n, true); });
  }, idle);
}

void AddStatusItems(std::vector<StatusItem>& items) {
  if (s_rec) {
    StatusItem it;
    static D2D1_COLOR_F red;
    red = g_theme.gitDeleted;
    it.color = &red;
    it.text = L"● 正在录制宏";
    it.tip = Format(L"已录制 %zu 个操作\n点击停止录制 (", s_cur.size()) + KeyOf(L"macro.stopRecording", L"Ctrl+Alt+R") + L")";
    it.onClick = [] { StopRecording(); };
    items.push_back(std::move(it));
  }
  if (s_playing && s_progress) {
    StatusItem it;
    it.icon = ic::Sync;
    it.text = s_playTotal > 0 ? Format(L"正在回放宏 %lld/%lld", s_playDone, s_playTotal)
                              : Format(L"正在回放宏… 已 %lld 次", s_playDone);
    it.tip = L"按 Esc 取消";
    items.push_back(std::move(it));
  }
}

void EditorNotify(EditorGroup* g, void* p) {
  auto* n = (SCNotification*)p;
  switch (n->nmhdr.code) {
    case SCN_FOCUSIN:
      if (s_rec) g->sci(SCI_STARTRECORD);  // (a group made while recording)
      break;
    case SCN_CHARADDED:
      if (s_rec) s_charPending = n->characterSource != SC_CHARACTERSOURCE_TENTATIVE_INPUT;
      break;
    case SCN_MACRORECORD:
      if (s_rec) OnMacroRecord(g, n);
      break;
    case SCN_AUTOCSELECTION:
      if (s_rec) s_autocPrefix = n->listType == 0 ? g->sci(SCI_GETCURRENTPOS) - n->position : -1;
      break;
    case SCN_AUTOCCOMPLETED:
      if (s_rec && s_autocPrefix >= 0 && s_quiet == 0 && s_high == 0 && n->text) {
        Event e;
        e.kind = Ev::AutoC;
        e.msg = (int)std::min<sptr_t>(s_autocPrefix, 4096);
        e.text = n->text;
        Add(std::move(e));
      }
      s_autocPrefix = -1;
      break;
    case SCN_MODIFIED:
      // Ctrl+Z / Ctrl+Y (an IME composition undoes its own tentative text: not one)
      if (s_rec && (n->modificationType & (SC_PERFORMED_UNDO | SC_PERFORMED_REDO)) &&
          (n->modificationType & SC_LASTSTEPINUNDOREDO) && s_keys > 0 && s_ime == 0 && s_quiet == 0 && s_high == 0) {
        Event e;
        e.kind = (n->modificationType & SC_PERFORMED_UNDO) ? Ev::Undo : Ev::Redo;
        Add(std::move(e));
      }
      break;
  }
}

InputScope::InputScope(UINT msg) : kind(0) {
  switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: kind = 2; break;
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_UNICHAR: kind = 1; break;
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_CHAR: kind = 3; break;
    case WM_CONTEXTMENU: kind = 4; break;
    default: return;
  }
  if (s_input == 0) s_charPending = false;  // (a stale mark of typing Glance did itself)
  s_input++;
  if (kind == 2) s_keys++;
  if (kind == 3) s_ime++;
  if (kind == 4) s_menu++;
}
InputScope::~InputScope() {
  if (!kind) return;
  s_input--;
  if (kind == 2) s_keys--;
  if (kind == 3) s_ime--;
  if (kind == 4) s_menu--;
}

Quiet::Quiet() { s_quiet++; }
Quiet::~Quiet() { s_quiet--; }

KeyScope::KeyScope(UINT v, unsigned m) : vk(v), mods(m) { s_quiet++; }
KeyScope::~KeyScope() { s_quiet--; }
bool KeyScope::Handled(bool h) {
  if (h && s_rec && s_high == 0 && s_input > 0 && (vk == VK_RETURN || vk == VK_TAB || vk == 'V' || vk == VK_INSERT)) {
    Event e;
    e.kind = Ev::Key;
    e.msg = (int)vk;
    e.wp = (intptr_t)mods;
    Add(std::move(e));
  }
  return h;
}

FindScope::FindScope(EditorGroup* g, int what) {
  if (s_rec && s_high == 0 && g && g->find) {
    FindOpts o = g->find->Opts();
    if (!o.text.empty()) {
      Event e;
      e.kind = what >= 2 ? Ev::Replace : Ev::Find;
      e.msg = what >= 2 ? (what == 3 ? 1 : 0) : what;
      e.flags = (o.matchCase ? kCase : 0) | (o.word ? kWord : 0) | (o.regex ? kRegex : 0);
      e.text = Narrow(o.text);
      if (e.kind == Ev::Replace) e.text2 = Narrow(g->find->ReplaceText());
      // the search as the text is typed in the find bar (or its options change): only where it ends up. Then find
      // next / previous (Enter, F3) with that text: only it, as one move to the next match (played again, typing then
      // Enter would move two matches on every run, as the typing's own move is not something one counts).
      Event* last = s_cur.empty() ? nullptr : &s_cur.back();
      bool typed = last && last->kind == Ev::Find && last->msg == 0;
      if (typed && (what == 0 || (e.kind == Ev::Find && last->text == e.text && last->flags == e.flags))) *last = std::move(e);
      else Add(std::move(e));
    }
  }
  s_high++;
}
FindScope::~FindScope() { s_high--; }

void RegisterArgCommand(const wstring& id, std::function<bool(const wstring& arg)> run) { s_argCmds[id] = std::move(run); }

void RecordCmd(const wstring& id, const wstring& arg) {
  if (!s_rec || s_high > 0 || !s_argCmds.count(id)) return;
  Event e;
  e.kind = Ev::Cmd;
  e.hasArg = true;
  e.text = Narrow(id);
  e.text2 = Narrow(arg);
  Add(std::move(e));
}

// ================================================================ test hook
// macro state | start | stop | play | playn <n> | playeof | cancel | type <text> | key <name> | sci <msg> [wp] |
// stroke <keys> | autocshow <prefixLen> <words> | dump <file> | set <file> | save <name> | run <name> |
// delete <name> | list | file
wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : arg.substr(sp + 1);
  if (op == L"state") {
    return Format(L"rec=%d play=%d events=%zu last=%zu name=%s done=%lld", (int)s_rec, (int)s_playing, s_cur.size(),
                  s_last.size(), s_lastName.c_str(), s_playDone) + L" | " + g_last + L" | " + g_msg;
  }
  if (op == L"cancel") return s_cancel = true, L"ok";
  if (op == L"file") return FilePath();
  auto run = [](const wchar_t* id) { return cmds::Run(id) ? L"ok " + g_last + L" | " + g_msg : wstring(L"error: disabled ") + id; };
  if (op == L"start") return run(L"macro.startRecording");
  if (op == L"stop") return run(L"macro.stopRecording");
  g_last = L"(none)";
  g_msg.clear();
  if (op == L"play" || op == L"playeof" || op == L"playn") {
    if (s_playing) return L"error: playing";
    uint64_t t0 = NowMs();
    PlayMacro(s_last, op == L"play" ? 1 : op == L"playeof" ? -1 : _wtoi64(rest.c_str()));
    return g_last + Format(L" ms=%llu | ", NowMs() - t0) + g_msg;
  }
  if (op == L"dump") return WriteAtomic(Trim(rest), SerializeMacro(s_last)) ? L"ok" : L"error: cannot write";
  if (op == L"set") {
    string raw;
    if (!ReadAll(Trim(rest), raw)) return L"error: cannot read";
    Macro m;
    size_t bad = 0;
    if (!ParseMacro(Lines(raw), m, &bad)) return Format(L"error: line %zu", bad);
    s_last = std::move(m);
    s_lastName.clear();
    return Format(L"ok events=%zu", s_last.size());
  }
  if (op == L"save") return SaveAs(rest, false) ? L"ok " + g_last : L"error: " + g_last + L" | " + g_msg;
  if (op == L"run") return RunSaved(Trim(rest)) ? g_last + L" | " + g_msg : L"error: " + g_last + L" | " + g_msg;
  if (op == L"delete") return DeleteSaved(Trim(rest), false) ? L"ok " + g_last : L"error: " + g_last + L" | " + g_msg;
  if (op == L"list") {
    std::vector<Saved> all;
    wstring err;
    if (!LoadSaved(all, err)) return L"error: " + err;
    wstring r;
    for (auto& s : all) r += s.name + Format(L" (%zu) ", s.m.size()) + (s.badLine ? Format(L"bad line %zu", s.badLine) : Summary(s.m)) + L"\n";
    return r.empty() ? L"none" : r;
  }
  if (op == L"stroke") {  // a key through the command dispatch, as typed in the editor
    unsigned mods = 0;
    wstring k = rest;
    for (size_t p; (p = k.find(L'+', 1)) != wstring::npos; k = k.substr(p + 1)) {
      wstring m = Lower(k.substr(0, p));
      mods |= m == L"ctrl" ? MOD_CTRL_ : m == L"shift" ? MOD_SHIFT_ : m == L"alt" ? MOD_ALT_ : 0;
    }
    wstring u = Lower(k);
    UINT vk = u.size() == 1 && iswalnum(u[0]) ? (UINT)towupper(u[0]) : u == L"enter" ? VK_RETURN : u == L"up" ? VK_UP
            : u == L"down" ? VK_DOWN : u == L"/" ? VK_OEM_2 : u == L"]" ? VK_OEM_6 : u == L"[" ? VK_OEM_4 : 0;
    if (!vk) return L"error: stroke <keys>";
    return cmds::HandleKey(vk, mods, false) ? L"handled " + g_last + L" | " + g_msg : L"passed";
  }
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g || !g->Attached()) return L"error: no text editor";
  HWND h = g->sci.hwnd;
  if (op == L"type") {  // characters as the keyboard sends them (\n: the Enter key)
    for (size_t i = 0; i < rest.size(); i++) {
      if (rest[i] == L'\\' && i + 1 < rest.size() && rest[i + 1] == L'n') {
        SendMessageW(h, WM_KEYDOWN, VK_RETURN, 1);
        SendMessageW(h, WM_CHAR, L'\r', 1);
        i++;
      } else {
        SendMessageW(h, WM_CHAR, rest[i], 1);
      }
    }
    return L"ok";
  }
  if (op == L"key") {  // a key without modifiers, as the keyboard sends it to the editor
    wstring u = Lower(Trim(rest));
    static const std::pair<const wchar_t*, UINT> keys[] = {
        {L"enter", VK_RETURN}, {L"tab", VK_TAB}, {L"down", VK_DOWN}, {L"up", VK_UP}, {L"left", VK_LEFT},
        {L"right", VK_RIGHT}, {L"home", VK_HOME}, {L"end", VK_END}, {L"back", VK_BACK}, {L"delete", VK_DELETE},
        {L"esc", VK_ESCAPE}, {L"pgdn", VK_NEXT}, {L"pgup", VK_PRIOR}};
    for (auto& [n, vk] : keys)
      if (u == n) {
        SendMessageW(h, WM_KEYDOWN, vk, 1);
        if (vk == VK_RETURN || vk == VK_TAB) SendMessageW(h, WM_CHAR, vk == VK_RETURN ? L'\r' : L'\t', 1);
        return L"ok";
      }
    return L"error: key enter|tab|down|up|left|right|home|end|back|delete|esc|pgdn|pgup";
  }
  if (op == L"sci") {  // a key-map command (what a key with modifiers does in Scintilla), as during a key
    auto parts = Split(Trim(rest), L' ');
    if (parts.empty() || parts[0].empty()) return L"error: sci <msg> [wparam]";
    InputScope in(WM_KEYDOWN);
    SendMessageW(h, (UINT)_wtoi(parts[0].c_str()), parts.size() > 1 ? (WPARAM)_wtoi64(parts[1].c_str()) : 0, 0);
    return L"ok";
  }
  if (op == L"autocshow") {  // autocshow <prefixLen> <words separated by spaces>: the completion list
    size_t s2 = rest.find(L' ');
    if (s2 == wstring::npos) return L"error: autocshow <prefixLen> <words>";
    string words = Narrow(rest.substr(s2 + 1));
    g->sci(SCI_AUTOCSETSEPARATOR, ' ');
    g->sci.S(SCI_AUTOCSHOW, _wtoi(rest.c_str()), words.c_str());
    return g->sci(SCI_AUTOCACTIVE) ? L"ok" : L"error: not shown";
  }
  return L"error: macro state|start|stop|play|playn <n>|playeof|cancel|type <text>|key <name>|sci <msg> [wp]|stroke <keys>|"
         L"autocshow <n> <words>|dump <file>|set <file>|save <name>|run <name>|delete <name>|list|file";
}
}  // namespace macro
