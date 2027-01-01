// Internal to the terminal (terminal.cpp, termvt.cpp, termlink.cpp, termfind.cpp): a session with its cells.
#pragma once
#include "terminal.h"

#undef small  // rpcndr.h macro clashes with a libvterm field name
#include <vterm.h>

constexpr size_t kScrollback = 5000;

// Compact cell for scrollback (trailing blanks trimmed). `link` lives in what would be padding: the 5000 lines of
// history must not grow with it.
struct TCell {
  uint32_t ch = 0;
  uint32_t fg = 0, bg = 0;
  uint8_t attr = 0;  // ATTR_*
  uint8_t width = 1;
  uint16_t link = 0;  // OSC 8: the slot in TermLinks, 0 none
};
static_assert(sizeof(TCell) == 16);
enum : uint8_t {
  A_BOLD = 1, A_ITALIC = 2, A_UNDER = 4, A_REVERSE = 8, A_STRIKE = 16, A_DEFFG = 32, A_DEFBG = 64,
  A_WRAPS = 128  // scrollback only, on the last cell of a row: the text goes on in the next row (it was wrapped)
};

// The targets of a session's OSC 8 links. A cell carries a number; the text of each target is kept once. Programs can
// print any number of links, so the table is bounded: when it is full, what no cell shows any more is dropped
// (Sweep), and if that frees nothing the text is shown without its link.
class TermLinks {
 public:
  static constexpr size_t kMaxUri = 2083;  // (as VTE and others: what is longer is not a link)
  static constexpr size_t kMaxSlots = 8192, kMaxBytes = 1 << 20;
  // What the cells of libvterm's screen carry behind their character (never a code point): slot and generation. A
  // cell of a hidden buffer can outlive its slot; the generation then says that it does not mean the new one.
  static constexpr uint32_t kMark = 0x80000000u;
  static bool IsMark(uint32_t c) { return (c & kMark) != 0 && c != 0xFFFFFFFFu; }

  uint32_t Intern(std::string_view uri);  // the mark for it, 0 when there is no room (Full() then)
  bool Full() const { return full_; }
  uint16_t SlotOf(uint32_t mark) const;  // 0 when the slot was given to another link since
  uint32_t MarkOf(uint16_t slot) const;
  const string* Uri(uint16_t slot) const { return slot && slot < slots_.size() && slots_[slot].used ? &slots_[slot].uri : nullptr; }
  void Sweep(const std::vector<bool>& shown);  // frees the slots that are not shown
  size_t Count() const { return count_; }
  size_t Bytes() const { return bytes_; }
  size_t Slots() const { return slots_.size(); }

 private:
  struct Slot {
    string uri;
    uint16_t gen = 0;
    bool used = false;
  };
  std::vector<Slot> slots_;  // [0] is never used
  std::vector<uint16_t> free_;
  std::unordered_map<size_t, uint16_t> byHash_;
  size_t bytes_ = 0, count_ = 0;
  bool full_ = false;
};

struct TermShared {
  std::mutex mu;
  string pending;
  bool posted = false;
  bool lost = false;  // no memory for some of the output
};

struct TermSession {
  TerminalPanel* panel = nullptr;
  uint64_t uid = 0;  // of every session (ids are the tasks')
  wstring shell, name, title, cwd;
  HPCON pc = nullptr;
  HANDLE inW = nullptr, outR = nullptr;
  PROCESS_INFORMATION pi{};
  job::Thread reader, waiter;
  std::shared_ptr<TermShared> shared = std::make_shared<TermShared>();
  VTerm* vt = nullptr;
  VTermScreen* screen = nullptr;
  int rows = 24, cols = 80;
  int resized = 0;  // how often, for the test hooks
  std::deque<std::vector<TCell>> sb;
  int64_t dropped = 0;  // rows that left the scrollback at its start: dropped + index names a row for good ...
  uint32_t epoch = 0;   // ... until this changes (resized, cleared)
  VTermPos cursor{};
  bool cursorVisible = true, altscreen = false;
  int cursorShape = VTERM_PROP_CURSORSHAPE_BAR_LEFT;
  int64_t scrollOff = 0;
  // selection, absolute rows (0 = oldest scrollback line)
  bool hasSel = false;
  int64_t anchorRow = 0, caretRow = 0;
  int anchorCol = 0, caretCol = 0;
  bool exited = false;
  DWORD exitCode = 0;
  string titleBuf;
  // tasks (TerminalPanel::RunTask)
  int id = 0;
  bool task = false;
  int taskState = 0;      // 1 running, 2 succeeded, 3 failed
  HANDLE job = nullptr;   // the task's process tree (killed when closed)
  HANDLE quit = nullptr;  // set when the session is destroyed (cuts the waiter's grace period short)
  std::function<void(DWORD)> onExit;
  std::function<void(std::string_view)> tap;  // SetOutputTap
  // escape sequences libvterm hands over (termvt.cpp)
  VTermStateCallbacks stateCbs{};      // libvterm's own, with some calls passing through here
  const VTermStateCallbacks* screenCbs = nullptr;
  int scrolled = 0, pushed = 0;        // the rows this scroll moves to the scrollback; how many it has
  bool resizing = false;
  string osc;                          // the operating system command being received
  bool oscBad = false;                 // too long: ignored to its end
  TermLinks links;
  uint32_t linkMark = 0;               // what is printed now belongs to this link
  int linkWait = 0;                    // links to let go by before looking for room again
  int mouse = VTERM_PROP_MOUSE_NONE;   // what the program wants to hear of the mouse
  // what asks for attention: collected while the output is read, then handled once (TerminalPanel::Attention)
  bool bell = false;
  std::optional<wstring> note;         // the text of a notification
  string kittyId, kittyTitle, kittyBody;  // OSC 99 comes in parts
  bool attention = false;              // the tab is marked
  wstring attentionText;               // why (its tip)

  ~TermSession();
  bool Start(int r, int c);
  void Resize(int r, int c);
  void Write(const char* p, size_t n) {
    if (exited || !inW) return;
    DWORD w;
    WriteFile(inW, p, (DWORD)n, &w, nullptr);
  }
  void Write(const string& s) { Write(s.data(), s.size()); }
  void Feed(std::string_view s) {  // to the screen, as output
    vterm_input_write(vt, s.data(), s.size());
    vterm_screen_flush_damage(screen);
  }
  int64_t AbsRows() const { return (int64_t)sb.size() + rows; }
  TCell CellAbs(int64_t a, int col) const;
  TCell Convert(const VTermScreenCell& vc) const;
  bool Wraps(int64_t a) const;     // the text of this row goes on in the next one
  bool NextContinues() const;      // (while libvterm hands over a row: whether the one below continues it)
  void HookVt();                   // before anything is printed
  void Osc(int command, std::string_view s);
  void SetLink(std::string_view uri);
  wstring Title() const { return task || title.empty() ? name : title; }
};

// What a program may put into a line of ours: no control or direction characters, one line, bounded.
wstring CleanText(std::string_view utf8, size_t most);

// ---------------------------------------------------------------- links (termlink.cpp)
struct UriTarget {
  enum Kind { Web, File, Remote, Other } kind = Other;  // Remote: a file of another computer
  wstring text;                                         // the address to open, or the path
  int line = -1, col = -1;
};
UriTarget ParseUri(std::string_view uri);
wstring UriTip(std::string_view uri);  // the address as shown to the user before it is opened
void OpenUri(const string& uri);       // http, https, mailto in the browser; file: in Glance; nothing else, ever

// ---------------------------------------------------------------- find (termfind.cpp)
class FindBar;
struct TermFind {
  struct Hit {
    int64_t r0;  // dropped + index
    int c0;
    int64_t r1;  // (the same row unless the text is wrapped)
    int c1;      // behind the last cell
  };
  std::unique_ptr<FindBar> bar;
  std::vector<Hit> hits;  // in order, not overlapping
  int cur = -1;
  uint64_t uid = 0;       // the session they are in
  uint32_t epoch = 0;
  int64_t settled = 0;    // hits that begin in rows before this one stay: the text there does not change any more
  bool valid = false;     // hits belong to what is in the bar
  bool bad = false, capped = false;
  bool busy = false, again = false, timer = false;
  bool jump = false;      // the first hit is to be chosen when the search is done
  bool low = false;       // the bar is at the bottom (at the top it would cover what was found)
  int step = 0;           // next / previous asked meanwhile
  int64_t fromRow = 0;    // where the choice starts
  int fromCol = 0;
  uint64_t seq = 0;
  std::shared_ptr<std::atomic<uint64_t>> latest = std::make_shared<std::atomic<uint64_t>>(0);
  int runs = 0;           // (tests)
  ~TermFind();
};
