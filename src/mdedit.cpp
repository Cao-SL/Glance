// Markdown writing helpers in the text editor (see mdedit.h).
#include "mdedit.h"

#include <wincodec.h>

#include <cmath>

#include "chrome.h"
#include "commands.h"
#include "doc.h"
#include "editor.h"
#include "languages.h"
#include "netio.h"
#include "pane.h"
#include "quickpick.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace mdedit {
namespace {
constexpr size_t npos = std::string::npos;

bool MdDoc(const Doc* d) {
  return d && d->kind == DocKind::Text && d->sdoc && !d->binary && d->lang && wcscmp(d->lang->id, L"markdown") == 0;
}

// g shows a Markdown text document in its Scintilla view (editable: it can be changed)
bool MdShown(EditorGroup& g, bool editable) {
  Doc* d = g.Current();
  if (!MdDoc(d) || g.Attached() != d || d->loading || !IsWindowVisible(g.sci.hwnd)) return false;
  return !editable || (!d->readOnly && !g.sci(SCI_GETREADONLY));
}

EditorGroup* MdGroup(bool editable) {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  return g && MdShown(*g, editable) ? g : nullptr;
}

const char* EolOf(const Sci& s) {
  int m = (int)s(SCI_GETEOLMODE);
  return m == SC_EOL_CRLF ? "\r\n" : m == SC_EOL_CR ? "\r" : "\n";
}

bool Ws(char c) { return c == ' ' || c == '\t'; }
bool Blank(std::string_view t) {
  for (char c : t)
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
  return true;
}
std::string_view TrimWs(std::string_view t) {
  while (!t.empty() && Ws(t.front())) t.remove_prefix(1);
  while (!t.empty() && Ws(t.back())) t.remove_suffix(1);
  return t;
}
size_t LeadWs(std::string_view t) {
  size_t i = 0;
  while (i < t.size() && Ws(t[i])) i++;
  return i;
}

// ================================================================ characters
uint32_t NextCp(std::string_view s, size_t& i) {
  unsigned char c = (unsigned char)s[i];
  if (c < 0x80) return i++, c;
  int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
  if (!n) return i++, 0xFFFD;
  uint32_t cp = n == 3 ? c & 7 : n == 2 ? c & 15 : c & 31;
  size_t j = i + 1;
  for (int k = 0; k < n; k++, j++) {
    if (j >= s.size() || ((unsigned char)s[j] & 0xC0) != 0x80) return i = j, 0xFFFD;
    cp = (cp << 6) | ((unsigned char)s[j] & 0x3F);
  }
  i = j;
  return cp;
}

// East Asian Width W / F (two columns in a terminal and in CJK monospaced fonts)
bool Wide(uint32_t c) {
  static const uint32_t r[][2] = {
      {0x1100, 0x115F},   {0x231A, 0x231B},   {0x2329, 0x232A},   {0x23E9, 0x23EC},   {0x23F0, 0x23F0},
      {0x23F3, 0x23F3},   {0x25FD, 0x25FE},   {0x2614, 0x2615},   {0x2648, 0x2653},   {0x267F, 0x267F},
      {0x2693, 0x2693},   {0x26A1, 0x26A1},   {0x26AA, 0x26AB},   {0x26BD, 0x26BE},   {0x26C4, 0x26C5},
      {0x26CE, 0x26CE},   {0x26D4, 0x26D4},   {0x26EA, 0x26EA},   {0x26F2, 0x26F3},   {0x26F5, 0x26F5},
      {0x26FA, 0x26FA},   {0x26FD, 0x26FD},   {0x2705, 0x2705},   {0x270A, 0x270B},   {0x2728, 0x2728},
      {0x274C, 0x274C},   {0x274E, 0x274E},   {0x2753, 0x2755},   {0x2757, 0x2757},   {0x2795, 0x2797},
      {0x27B0, 0x27B0},   {0x27BF, 0x27BF},   {0x2B1B, 0x2B1C},   {0x2B50, 0x2B50},   {0x2B55, 0x2B55},
      {0x2E80, 0x303E},   {0x3041, 0x33FF},   {0x3400, 0x4DBF},   {0x4E00, 0x9FFF},   {0xA000, 0xA4CF},
      {0xA960, 0xA97F},   {0xAC00, 0xD7A3},   {0xF900, 0xFAFF},   {0xFE10, 0xFE19},   {0xFE30, 0xFE6F},
      {0xFF00, 0xFF60},   {0xFFE0, 0xFFE6},   {0x16FE0, 0x16FE4}, {0x17000, 0x18CFF}, {0x1AFF0, 0x1B2FF},
      {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F200, 0x1F2FF},
      {0x1F300, 0x1F320}, {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C}, {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA},
      {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0}, {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440},
      {0x1F442, 0x1F4FC}, {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A},
      {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5}, {0x1F6CC, 0x1F6CC},
      {0x1F6D0, 0x1F6D2}, {0x1F6D5, 0x1F6D7}, {0x1F6DC, 0x1F6DF}, {0x1F6EB, 0x1F6EC}, {0x1F6F4, 0x1F6FC},
      {0x1F7E0, 0x1F7EB}, {0x1F7F0, 0x1F7F0}, {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945}, {0x1F947, 0x1F9FF},
      {0x1FA70, 0x1FAFF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD}};
  if (c < 0x1100) return false;
  size_t lo = 0, hi = std::size(r);
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c < r[mid][0]) hi = mid;
    else if (c > r[mid][1]) lo = mid + 1;
    else return true;
  }
  return false;
}

int Cols(uint32_t c) {
  if (c == 0x200B || c == 0x200C || c == 0x200D || c == 0x2060 || c == 0xFEFF) return 0;
  if ((c >= 0x0300 && c <= 0x036F) || (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) ||
      (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xFE20 && c <= 0xFE2F) ||
      (c >= 0x1F3FB && c <= 0x1F3FF) || (c >= 0xE0100 && c <= 0xE01EF))
    return 0;
  return Wide(c) ? 2 : 1;
}

size_t Width(std::string_view s) {
  size_t w = 0;
  for (size_t i = 0; i < s.size();) w += Cols(NextCp(s, i));
  return w;
}

bool HasWide(std::string_view s) {
  for (size_t i = 0; i < s.size();)
    if (Wide(NextCp(s, i))) return true;
  return false;
}

// ================================================================ fenced code
// Feeds lines in order; tells whether a line is in a fenced code block (its fences included).
struct Fence {
  char fc = 0;
  size_t flen = 0;
  bool Feed(std::string_view t) {
    size_t k = 0;
    while (k < t.size() && (Ws(t[k]) || t[k] == '>')) k++;  // (in quotes and list items too)
    bool was = fc != 0;
    if (k < t.size() && (t[k] == '`' || t[k] == '~')) {
      char ch = t[k];
      size_t run = 0;
      while (k + run < t.size() && t[k + run] == ch) run++;
      if (run >= 3) {
        if (!fc) {
          bool tick = false;  // ("```js`x" is no fence)
          for (size_t r = k + run; ch == '`' && r < t.size(); r++)
            if (t[r] == '`') tick = true;
          if (!tick) {
            fc = ch, flen = run;
            return true;
          }
        } else if (ch == fc && run >= flen && Blank(t.substr(k + run))) {
          fc = 0;
          return true;
        }
      }
    }
    return was;
  }
};

// Calls fn(lineIndex, text) for each line of p[0, n) (line ends \r\n, \n or \r, as Scintilla counts them);
// fn returns false to stop.
template <class F>
void ForLines(const char* p, size_t n, F&& fn) {
  size_t i = 0;
  sptr_t line = 0;
  while (i <= n) {
    size_t e = i;
    while (e < n && p[e] != '\n' && p[e] != '\r') e++;
    if (!fn(line, std::string_view(p + i, e - i))) return;
    if (e >= n) return;
    i = e + (p[e] == '\r' && e + 1 < n && p[e + 1] == '\n' ? 2 : 1);
    line++;
  }
}

// the start of `line` is inside a fenced code block
bool InFence(const Sci& s, sptr_t line) {
  if (line <= 0) return false;
  sptr_t end = s(SCI_POSITIONFROMLINE, line);
  const char* p = (const char*)s(SCI_GETRANGEPOINTER, 0, end);
  if (!p) return false;
  Fence f;
  ForLines(p, (size_t)end, [&](sptr_t l, std::string_view t) {
    if (l < line) f.Feed(t);
    return l < line;
  });
  return f.fc != 0;
}

// ================================================================ tables
struct RowSplit {
  std::vector<std::pair<size_t, size_t>> raw;    // between the pipes (the leading / trailing ones dropped)
  std::vector<std::pair<size_t, size_t>> cells;  // the same, trimmed: start, length
  int pipes = 0;
};

// The cells of a table row: split at the pipes that are not escaped (\|) or in a code span.
RowSplit SplitRow(std::string_view t) {
  RowSplit r;
  size_t ind = LeadWs(t);
  std::vector<size_t> bars;
  size_t i = ind;
  while (i < t.size()) {
    char c = t[i];
    if (c == '\\') {
      i += 2;
      continue;
    }
    if (c == '`') {
      size_t n = 0;
      while (i + n < t.size() && t[i + n] == '`') n++;
      size_t j = i + n, close = npos;
      while (j < t.size()) {
        if (t[j] != '`') {
          j++;
          continue;
        }
        size_t m = 0;
        while (j + m < t.size() && t[j + m] == '`') m++;
        if (m == n) {
          close = j;
          break;
        }
        j += m;
      }
      i = close == npos ? i + n : close + n;
      continue;
    }
    if (c == '|') bars.push_back(i);
    i++;
  }
  r.pipes = (int)bars.size();
  size_t start = ind;
  for (size_t b : bars) r.raw.push_back({start, b}), start = b + 1;
  r.raw.push_back({start, t.size()});
  if (!bars.empty()) {
    if (bars.front() == ind) r.raw.erase(r.raw.begin());                                    // leading pipe
    if (!r.raw.empty() && Blank(t.substr(r.raw.back().first))) r.raw.pop_back();             // trailing pipe
  }
  for (auto [a, b] : r.raw) {
    while (a < b && Ws(t[a])) a++;
    while (b > a && Ws(t[b - 1])) b--;
    r.cells.push_back({a, b - a});
  }
  return r;
}

bool IsPipeLine(std::string_view t) {
  if (Blank(t)) return false;
  size_t i = LeadWs(t);
  if (t[i] == '>') return false;  // (tables in quotes are left alone)
  if (t.find('|') == npos) return false;
  return SplitRow(t).pipes > 0;
}

// a delimiter row: | --- | :--: | ---: |; align: 0 none, 'l', 'c', 'r' per cell
bool IsDelimRow(std::string_view t, std::vector<char>* align = nullptr) {
  if (t.find('|') == npos || t.find('-') == npos) return false;
  RowSplit r = SplitRow(t);
  if (!r.pipes || r.cells.empty()) return false;
  if (align) align->clear();
  for (auto [a, n] : r.cells) {
    std::string_view c = t.substr(a, n);
    if (c.empty()) return false;
    bool l = c.front() == ':', rr = c.size() > 1 && c.back() == ':';
    std::string_view mid = c.substr(l ? 1 : 0, c.size() - (l ? 1 : 0) - (rr ? 1 : 0));
    if (mid.empty()) return false;
    for (char ch : mid)
      if (ch != '-') return false;
    if (align) align->push_back(l && rr ? 'c' : l ? 'l' : rr ? 'r' : 0);
  }
  return true;
}

struct Table {
  sptr_t first = -1;            // the header's line (the delimiter row is first + 1)
  std::vector<string> lines;    // header, delimiter, rows
};

// The GFM table that has `line` in it (not in a fenced code block)
bool FindTable(const Sci& s, sptr_t line, Table& tb) {
  sptr_t n = s(SCI_GETLINECOUNT);
  if (line < 0 || line >= n) return false;
  string cur = s.LineText(line);
  if (cur.size() > 100000 || !IsPipeLine(cur)) return false;
  std::map<sptr_t, string> text;
  text[line] = std::move(cur);
  auto get = [&](sptr_t l) -> const string& {
    auto it = text.find(l);
    if (it != text.end()) return it->second;
    return text[l] = s.LineText(l);
  };
  sptr_t up = line, down = line;
  while (up > 0 && line - up < 20000 && IsPipeLine(get(up - 1))) up--;
  sptr_t first = -1;
  for (sptr_t d = up + 1; d <= line + 1 && d < n; d++) {
    if (d > line && !IsPipeLine(get(d))) break;
    if (IsDelimRow(get(d))) {
      first = d - 1;
      break;
    }
  }
  if (first < 0 || line < first) return false;
  down = std::max(line, first + 1);
  while (down + 1 < n && down - line < 100000 && IsPipeLine(get(down + 1))) down++;
  if (InFence(s, first)) return false;
  tb.first = first;
  tb.lines.clear();
  for (sptr_t l = first; l <= down; l++) tb.lines.push_back(get(l));
  return true;
}

struct Layout {
  std::vector<string> out;                                   // the formatted lines
  std::vector<std::vector<std::pair<size_t, size_t>>> cells;  // per line: each cell's content (start, length)
  std::vector<size_t> widths;
  std::vector<char> align;
  string indent;
};

void RenderRow(Layout& L, const std::vector<string>& cells, bool delim) {
  string o = L.indent + "|";
  std::vector<std::pair<size_t, size_t>> spans;
  for (size_t c = 0; c < L.widths.size(); c++) {
    size_t w = L.widths[c];
    char al = c < L.align.size() ? L.align[c] : 0;
    o += ' ';
    if (delim) {
      string d = al == 'c' ? ":" + string(w - 2, '-') + ":" : al == 'l' ? ":" + string(w - 1, '-') : al == 'r' ? string(w - 1, '-') + ":" : string(w, '-');
      spans.push_back({o.size(), 0});
      o += d;
    } else {
      const string& t = c < cells.size() ? cells[c] : string();
      size_t pad = w - std::min(w, Width(t)), left = al == 'r' ? pad : al == 'c' ? pad / 2 : 0;
      o.append(left, ' ');
      spans.push_back({o.size(), t.size()});
      o += t;
      o.append(pad - left, ' ');
    }
    o += " |";
  }
  L.out.push_back(std::move(o));
  L.cells.push_back(std::move(spans));
}

// The table's lines aligned: "| a   | b |", the delimiter row from the columns' alignment, missing cells added
Layout Render(const std::vector<string>& lines) {
  Layout L;
  L.indent = lines[0].substr(0, LeadWs(lines[0]));
  std::vector<std::vector<string>> rows;
  for (size_t i = 0; i < lines.size(); i++) {
    RowSplit r = SplitRow(lines[i]);
    std::vector<string> cells;
    for (auto [a, n] : r.cells) cells.push_back(lines[i].substr(a, n));
    if (i == 1) IsDelimRow(lines[i], &L.align);
    rows.push_back(std::move(cells));
  }
  size_t cols = 1;
  for (auto& r : rows) cols = std::max(cols, r.size());
  L.widths.assign(cols, 3);
  for (size_t i = 0; i < rows.size(); i++)
    if (i != 1)
      for (size_t c = 0; c < rows[i].size(); c++) L.widths[c] = std::max(L.widths[c], Width(rows[i][c]));
  for (size_t i = 0; i < rows.size(); i++) RenderRow(L, rows[i], i == 1);
  return L;
}

// where the byte column `col` of a table line is: its cell and the offset in the cell's content
std::pair<int, size_t> Locate(const string& line, size_t col) {
  RowSplit r = SplitRow(line);
  if (r.raw.empty()) return {0, 0};
  for (size_t c = 0; c < r.raw.size(); c++) {
    if (col <= r.raw[c].second || c + 1 == r.raw.size()) {
      auto [a, n] = r.cells[c];
      if (col < r.raw[c].first) return {(int)c, 0};
      return {(int)c, std::min(n, col > a ? col - a : 0)};
    }
  }
  return {0, 0};
}

// replaces the lines that differ (one undo step is the caller's); true when something changed
bool ApplyLines(Sci& s, sptr_t first, const std::vector<string>& old, const std::vector<string>& out) {
  bool changed = false;
  for (size_t i = old.size(); i-- > 0;) {
    if (old[i] == out[i]) continue;
    sptr_t l = first + (sptr_t)i;
    s(SCI_SETTARGETRANGE, s(SCI_POSITIONFROMLINE, l), s(SCI_GETLINEENDPOSITION, l));
    s(SCI_REPLACETARGET, out[i].size(), (sptr_t)out[i].c_str());
    changed = true;
  }
  return changed;
}

// Formats the table at the main caret (the caret stays in its cell). 1 changed, 0 already aligned, -1 no table.
int FormatTableAtCaret(EditorGroup& g) {
  Sci& s = g.sci;
  sptr_t caret = s(SCI_GETCURRENTPOS), line = s(SCI_LINEFROMPOSITION, caret);
  Table tb;
  if (!FindTable(s, line, tb)) return -1;
  Layout L = Render(tb.lines);
  int row = (int)(line - tb.first);
  auto [cell, off] = Locate(tb.lines[row], (size_t)(caret - s(SCI_POSITIONFROMLINE, line)));
  s(SCI_BEGINUNDOACTION);
  bool changed = ApplyLines(s, tb.first, tb.lines, L.out);
  s(SCI_ENDUNDOACTION);
  if (changed) {
    auto [st, n] = L.cells[row][std::min<size_t>(cell, L.cells[row].size() - 1)];
    s(SCI_GOTOPOS, s(SCI_POSITIONFROMLINE, line) + st + std::min(off, n));
  }
  return changed ? 1 : 0;
}

// All the tables of the document (not in fenced code). Returns the number of tables; changed: how many moved.
int FormatAllTables(EditorGroup& g, int* changed) {
  Sci& s = g.sci;
  const char* p = (const char*)s(SCI_GETCHARACTERPOINTER);
  size_t n = (size_t)s(SCI_GETLENGTH);
  std::vector<Table> tables;
  if (p) {
    Fence f;
    string prev;
    bool prevPipe = false;
    Table* open = nullptr;  // the table being collected
    ForLines(p, n, [&](sptr_t l, std::string_view t) {
      bool code = f.Feed(t);
      if (open) {
        if (!code && IsPipeLine(t)) {
          open->lines.emplace_back(t);
          return true;
        }
        open = nullptr;
      }
      if (!code && prevPipe && IsDelimRow(t)) {
        Table tb;
        tb.first = l - 1;
        tb.lines.push_back(prev);
        tb.lines.emplace_back(t);
        tables.push_back(std::move(tb));
        open = &tables.back();
        prevPipe = false;
        return true;
      }
      prevPipe = !code && IsPipeLine(t);
      if (prevPipe) prev.assign(t);
      return true;
    });
  }
  int moved = 0;
  sptr_t caret = s(SCI_GETCURRENTPOS), cline = s(SCI_LINEFROMPOSITION, caret);
  sptr_t ccol = caret - s(SCI_POSITIONFROMLINE, cline);
  sptr_t newCaret = -1;
  s(SCI_BEGINUNDOACTION);
  for (size_t i = tables.size(); i-- > 0;) {
    Table& tb = tables[i];
    Layout L = Render(tb.lines);
    bool in = cline >= tb.first && cline < tb.first + (sptr_t)tb.lines.size();
    std::pair<int, size_t> at = in ? Locate(tb.lines[cline - tb.first], (size_t)ccol) : std::pair<int, size_t>{0, 0};
    if (ApplyLines(s, tb.first, tb.lines, L.out)) {
      moved++;
      if (in) {
        auto& row = L.cells[cline - tb.first];
        auto [st, len] = row[std::min<size_t>(at.first, row.size() - 1)];
        newCaret = (sptr_t)(st + std::min(at.second, len));
      }
    }
  }
  s(SCI_ENDUNDOACTION);
  if (newCaret >= 0) s(SCI_GOTOPOS, s(SCI_POSITIONFROMLINE, cline) + newCaret);
  if (changed) *changed = moved;
  return (int)tables.size();
}

// Tab / Shift+Tab in a table: formats it and selects the next / previous cell's content; Tab in the last cell
// adds a row. One undo step. False when the caret is not in a table.
bool TableTab(EditorGroup& g, bool back) {
  Sci& s = g.sci;
  if (s(SCI_GETSELECTIONS) > 1 || s(SCI_AUTOCACTIVE)) return false;
  sptr_t caret = s(SCI_GETCURRENTPOS), anchor = s(SCI_GETANCHOR), line = s(SCI_LINEFROMPOSITION, caret);
  if (s(SCI_LINEFROMPOSITION, anchor) != line) return false;
  Table tb;
  if (!FindTable(s, line, tb)) return false;
  Layout L = Render(tb.lines);
  int rows = (int)tb.lines.size(), cols = (int)L.widths.size();
  int r = (int)(line - tb.first);
  int c = Locate(tb.lines[r], (size_t)(std::min(caret, anchor) - s(SCI_POSITIONFROMLINE, line))).first;
  bool append = false;
  if (r == 1) {  // (on the delimiter row)
    if (back) r = 0, c = cols - 1;
    else if (rows > 2) r = 2, c = 0;
    else append = true;
  } else if (!back) {
    if (c + 1 < cols) c++;
    else if (r + 1 < rows) r = r == 0 ? 2 : r + 1, c = 0;
    else append = true;
  } else if (c > 0) {
    c--;
  } else if (r > 0) {
    r = r == 2 ? 0 : r - 1, c = cols - 1;
  }
  s(SCI_BEGINUNDOACTION);
  ApplyLines(s, tb.first, tb.lines, L.out);
  if (append) {
    RenderRow(L, {}, false);
    string add = string(EolOf(s)) + L.out.back();
    s.S(SCI_INSERTTEXT, s(SCI_GETLINEENDPOSITION, tb.first + rows - 1), add.c_str());
    r = rows, c = 0;
  }
  s(SCI_ENDUNDOACTION);
  auto [st, n] = L.cells[r][c];
  sptr_t base = s(SCI_POSITIONFROMLINE, tb.first + r) + (sptr_t)st;
  s(SCI_SETSELECTION, base + (sptr_t)n, base);
  s(SCI_SCROLLCARET);
  return true;
}

// ================================================================ lists and quotes on Enter
struct Item {
  bool list = false, quote = false;
  int depth = 0;              // quote levels
  size_t quoteEnd = 0;        // end of the "> > " prefix (0: none)
  size_t indent = 0;          // white space between the quote prefix and the marker
  size_t markStart = 0, markEnd = 0, contentStart = 0;
  bool ordered = false;
  long long num = 0;
  char delim = 0, bullet = 0;
  int task = -1;  // -1 none, 0 "[ ]", 1 "[x]"
  string spaces;  // after the marker
};

Item ParseItem(std::string_view t) {
  Item it;
  size_t q = LeadWs(t);
  if (q < t.size() && t[q] == '>') {
    while (q < t.size() && t[q] == '>') {
      it.quote = true;
      it.depth++;
      q++;
      if (q < t.size() && t[q] == ' ') q++;
      size_t k = q + LeadWs(t.substr(q));
      if (k < t.size() && t[k] == '>') q = k;
    }
    it.quoteEnd = q;
  }
  size_t m = it.quote ? q : 0, k = m + LeadWs(t.substr(m));
  it.indent = k - m;
  it.contentStart = it.quote ? q : 0;
  if (k >= t.size()) return it;
  size_t e = k;
  if (t[k] == '-' || t[k] == '*' || t[k] == '+') {
    e = k + 1;
    it.bullet = t[k];
  } else {
    while (e < t.size() && e - k < 10 && t[e] >= '0' && t[e] <= '9') e++;
    if (e == k || e - k > 9 || e >= t.size() || (t[e] != '.' && t[e] != ')')) return it;
    it.ordered = true;
    it.num = std::stoll(string(t.substr(k, e - k)));
    it.delim = t[e];
    e++;
  }
  if (e >= t.size() || !Ws(t[e])) return it;  // ("-" alone may underline a heading)
  if (it.bullet == '-' || it.bullet == '*') {  // "- - -", "***": a thematic break
    int marks = 0;
    bool only = true;
    for (char ch : t.substr(k)) {
      if (ch == it.bullet) marks++;
      else if (!Ws(ch)) only = false;
    }
    if (only && marks >= 3) return it;
  }
  it.list = true;
  it.markStart = k;
  it.markEnd = e;
  size_t sp = e + LeadWs(t.substr(e));
  it.spaces = sp == e || sp - e > 4 ? " " : string(t.substr(e, sp - e));
  if (sp + 3 <= t.size() && t[sp] == '[' && (t[sp + 1] == ' ' || t[sp + 1] == 'x' || t[sp + 1] == 'X') && t[sp + 2] == ']' &&
      (sp + 3 == t.size() || Ws(t[sp + 3]))) {
    it.task = t[sp + 1] == ' ' ? 0 : 1;
    sp += 3;
    sp += LeadWs(t.substr(sp));
  }
  it.contentStart = sp;
  return it;
}

string Marker(const Item& it, long long num) { return it.ordered ? std::to_string(num) + it.delim : string(1, it.bullet); }

// a blank line, or one with only the quote prefix of this depth
bool BlankIn(std::string_view t, int depth) {
  Item p = ParseItem(t);
  return Blank(t) || (p.quote && !p.list && p.depth == depth && Blank(t.substr(p.quoteEnd)));
}

// the list item above `line` at the same level (sibling: same indent) or the parent (indent < it.indent);
// -1 none. Scans at most 2000 lines.
sptr_t ItemAbove(const Sci& s, sptr_t line, const Item& it, bool parent, Item* out) {
  for (sptr_t l = line - 1; l >= 0 && line - l <= 2000; l--) {
    string t = s.LineText(l);
    if (BlankIn(t, it.depth)) continue;
    Item p = ParseItem(t);
    if (p.depth != it.depth) return -1;
    if (!p.list) {
      if (LeadWs(std::string_view(t).substr(p.quoteEnd)) > it.indent) continue;  // (an item's continuation line)
      return -1;
    }
    if (parent ? p.indent < it.indent : p.indent == it.indent) {
      if (out) *out = p;
      return l;
    }
    if (p.indent < it.indent) return -1;  // (looking for a sibling: left the list)
  }
  return -1;
}

// after an item numbered `from` was inserted at `line`: the following items of the list counted on by one
// (only when they were numbered in sequence)
void Renumber(Sci& s, sptr_t line, const Item& it, long long from) {
  sptr_t n = s(SCI_GETLINECOUNT);
  long long expect = from;  // a following sibling's number before the change
  for (sptr_t l = line + 1; l < n && l - line <= 10000; l++) {
    string t = s.LineText(l);
    if (BlankIn(t, it.depth)) continue;
    Item p = ParseItem(t);
    if (p.depth != it.depth) return;
    if (!p.list) {
      if (LeadWs(std::string_view(t).substr(p.quoteEnd)) > it.indent) continue;
      return;
    }
    if (p.indent > it.indent) continue;
    if (p.indent < it.indent || !p.ordered || p.delim != it.delim || p.num != expect) return;
    sptr_t ls = s(SCI_POSITIONFROMLINE, l);
    string num = std::to_string(expect + 1);
    s(SCI_SETTARGETRANGE, ls + (sptr_t)p.markStart, ls + (sptr_t)p.markEnd - 1);
    s(SCI_REPLACETARGET, num.size(), (sptr_t)num.c_str());
    expect++;
  }
}

// Enter in a list item or a quote: the next item (numbered on, unchecked box) or quote line; Enter on an empty
// one ends it (a nested item moves out one level). False: an ordinary Enter.
bool ListEnter(EditorGroup& g) {
  Sci& s = g.sci;
  if (s(SCI_GETSELECTIONS) > 1 || !s(SCI_GETSELECTIONEMPTY) || s(SCI_AUTOCACTIVE)) return false;
  sptr_t pos = s(SCI_GETCURRENTPOS), line = s(SCI_LINEFROMPOSITION, pos);
  sptr_t ls = s(SCI_POSITIONFROMLINE, line), le = s(SCI_GETLINEENDPOSITION, line);
  if (le - ls > 100000) return false;
  string t = s.LineText(line);
  size_t col = (size_t)(pos - ls);
  Item it = ParseItem(t);
  if (!it.list && !it.quote) return false;
  size_t prefixEnd = it.list ? it.contentStart : it.quoteEnd;
  size_t endText = t.size();
  while (endText > 0 && Ws(t[endText - 1])) endText--;
  bool empty = prefixEnd >= t.size() || Blank(std::string_view(t).substr(prefixEnd));
  if (empty ? col < endText : col < prefixEnd) return false;
  if (InFence(s, line)) return false;
  string repl;
  if (empty) {
    Item par;
    bool renumber = false;  // (out to an ordered parent: its following siblings counted on)
    if (it.list && it.indent > 0) {  // a nested item: one level out
      bool parLazy = false;
      string head = t.substr(0, it.list ? it.markStart - it.indent : 0);
      sptr_t pl = ItemAbove(s, line, it, true, &par);
      string box = it.task >= 0 ? "[ ] " : "";
      if (pl >= 0) {
        string pt = s.LineText(pl);
        Item sib;  // ("1. 1. 1.": stays 1)
        parLazy = par.ordered && ItemAbove(s, pl, par, false, &sib) >= 0 && sib.ordered && sib.delim == par.delim && sib.num == par.num;
        repl = pt.substr(0, par.markStart) + Marker(par, parLazy ? par.num : par.num + 1) + it.spaces + box;
        renumber = par.ordered && !parLazy;
      } else {
        repl = head + Marker(it, it.num) + it.spaces + box;
      }
    } else if (it.list) {  // the list ends (inside a quote: the quote goes on)
      repl = t.substr(0, it.quoteEnd);
    } else {  // an empty quote line: one quote level less
      size_t gt = t.rfind('>', it.quoteEnd);
      string rest = t.substr(0, gt == npos ? 0 : gt);
      while (!rest.empty() && Ws(rest.back())) rest.pop_back();
      repl = rest.empty() ? "" : rest + " ";
    }
    s(SCI_BEGINUNDOACTION);
    s(SCI_SETTARGETRANGE, ls, le);
    s(SCI_REPLACETARGET, repl.size(), (sptr_t)repl.c_str());
    if (renumber) Renumber(s, line, par, par.num + 1);
    s(SCI_ENDUNDOACTION);
    s(SCI_GOTOPOS, ls + (sptr_t)repl.size());
    return true;
  }
  long long num = it.num + 1;
  bool lazy = false;  // "1. 1. 1.": stays 1
  if (it.ordered) {
    Item sib;
    if (ItemAbove(s, line, it, false, &sib) >= 0 && sib.ordered && sib.delim == it.delim && sib.num == it.num) lazy = true;
    if (lazy) num = it.num;
  }
  string prefix = it.list ? t.substr(0, it.markStart) + Marker(it, num) + it.spaces + (it.task >= 0 ? "[ ] " : "")
                          : t.substr(0, it.quoteEnd);
  std::string_view rest = std::string_view(t).substr(col);
  rest.remove_prefix(LeadWs(rest));
  string ins = string(EolOf(s)) + prefix + string(rest);
  s(SCI_BEGINUNDOACTION);
  s(SCI_SETTARGETRANGE, pos, le);
  s(SCI_REPLACETARGET, ins.size(), (sptr_t)ins.c_str());
  if (it.ordered && !lazy) Renumber(s, line + 1, it, it.num + 1);
  s(SCI_ENDUNDOACTION);
  s(SCI_GOTOPOS, s(SCI_POSITIONFROMLINE, line + 1) + (sptr_t)prefix.size());
  s(SCI_SCROLLCARET);
  return true;
}

// ================================================================ emphasis, code, links
enum class Kind { Bold, Italic, Strike, Code };

bool WordByte(char c) { return isalnum((unsigned char)c) || (unsigned char)c >= 0x80; }

int RunBefore(const Sci& s, sptr_t p, char ch) {
  int n = 0;
  while (p - n > 0 && n < 8 && (char)s(SCI_GETCHARAT, p - n - 1) == ch) n++;
  return n;
}
int RunAfter(const Sci& s, sptr_t p, char ch) {
  int n = 0;
  sptr_t len = s(SCI_GETLENGTH);
  while (p + n < len && n < 8 && (char)s(SCI_GETCHARAT, p + n) == ch) n++;
  return n;
}

// the markers to take away for kind k when runs of nb / na marker characters are on each side (0: not marked)
int Marked(Kind k, int nb, int na) {
  switch (k) {
    case Kind::Bold: return nb >= 2 && na >= 2 ? 2 : 0;
    case Kind::Italic: return (nb == 1 && na == 1) || (nb >= 3 && na >= 3) ? 1 : 0;
    case Kind::Strike: return nb >= 2 && na >= 2 ? 2 : nb == 1 && na == 1 ? 1 : 0;
    case Kind::Code: return nb >= 1 && nb == na ? nb : 0;
  }
  return 0;
}
string MarkChars(Kind k) { return k == Kind::Strike ? "~" : k == Kind::Code ? "`" : "*_"; }

// marks right outside [a, b): their character and how many to take away on each side
int MarkedAround(const Sci& s, sptr_t a, sptr_t b, Kind k, char& ch) {
  for (char c : MarkChars(k)) {
    int nb = RunBefore(s, a, c), na = RunAfter(s, b, c);
    int m = Marked(k, nb, na);
    if (m && c == '_') {  // (snake_case is no emphasis: the underscores must not touch a word outside)
      char o1 = a - nb > 0 ? (char)s(SCI_GETCHARAT, a - nb - 1) : ' ', o2 = (char)s(SCI_GETCHARAT, b + na);
      if (WordByte(o1) || WordByte(o2)) m = 0;
    }
    if (m) return ch = c, m;
  }
  return 0;
}

// marks just inside the text t (a selection "**x**"): how many to take away on each side
int MarkedInside(std::string_view t, Kind k, char& ch) {
  for (char c : MarkChars(k)) {
    int nb = 0, na = 0;
    while (nb < (int)t.size() && nb < 8 && t[nb] == c) nb++;
    while (na < (int)t.size() - nb && na < 8 && t[t.size() - 1 - na] == c) na++;
    if (nb + na >= (int)t.size()) continue;  // (nothing between them)
    if (int m = Marked(k, nb, na)) return ch = c, m;
  }
  return 0;
}

const char* KindMark(Kind k) { return k == Kind::Bold ? "**" : k == Kind::Italic ? "*" : k == Kind::Strike ? "~~" : "`"; }

// Toggles the marks of one range. Returns the new range (anchor-side first, caret-side second, same direction).
std::pair<sptr_t, sptr_t> ToggleOne(Sci& s, sptr_t anchor, sptr_t caret, Kind k) {
  sptr_t a = std::min(anchor, caret), b = std::max(anchor, caret);
  bool fwd = caret >= anchor;
  auto ret = [&](sptr_t x, sptr_t y) { return fwd ? std::make_pair(x, y) : std::make_pair(y, x); };
  // (selected white space at the ends stays outside: "** x**" is no emphasis)
  while (a < b && strchr(" \t\r\n", (char)s(SCI_GETCHARAT, a))) a++;
  while (b > a && strchr(" \t\r\n", (char)s(SCI_GETCHARAT, b - 1))) b--;
  bool caretOnly = a == b;
  sptr_t at = caret;  // (an empty selection: where the caret is)
  if (caretOnly) {
    a = b = at = std::clamp(caret, a, b);
    // the word under the caret (not CJK text: no spaces delimit its words, so markers go in at the caret)
    sptr_t ws = s(SCI_WORDSTARTPOSITION, at, 1), we = s(SCI_WORDENDPOSITION, at, 1);
    char ch = 0;
    if (MarkedAround(s, at, at, k, ch) == 0 && we > ws && !HasWide(s.Text(ws, we))) a = ws, b = we;
  }
  char ch = 0;
  if (int m = MarkedAround(s, a, b, k, ch)) {  // marked already: unmark
    s(SCI_DELETERANGE, b, m);
    s(SCI_DELETERANGE, a - m, m);
    if (caretOnly) return ret(at - m, at - m);
    return ret(a - m, b - m);
  }
  if (k == Kind::Code && b > a && a > 0 && (char)s(SCI_GETCHARAT, a - 1) == ' ' && (char)s(SCI_GETCHARAT, b) == ' ') {
    // "`` a` ``": the code span this command makes when the code has a backtick at an end (spaced)
    string t = s.Text(a, b);
    size_t longest = 0, run = 0;
    for (char c : t) run = c == '`' ? run + 1 : 0, longest = std::max(longest, run);
    int nb = RunBefore(s, a - 1, '`'), na = RunAfter(s, b + 1, '`');
    if ((t.front() == '`' || t.back() == '`') && nb == na && (size_t)nb > longest) {
      s(SCI_DELETERANGE, b, na + 1);
      s(SCI_DELETERANGE, a - 1 - nb, nb + 1);
      return ret(a - 1 - nb, b - 1 - nb);
    }
  }
  if (b > a) {
    string t = s.Text(a, b);
    if (int m = MarkedInside(t, k, ch)) {  // the selection (or the word at the caret: "_word_") has the marks in it
      s(SCI_DELETERANGE, b - m, m);
      s(SCI_DELETERANGE, a, m);
      if (caretOnly) {
        sptr_t c = std::clamp(at - m, a, b - 2 * m);
        return ret(c, c);
      }
      return ret(a, b - 2 * m);
    }
  }
  string mk = KindMark(k), open, close;
  if (k == Kind::Code && b > a) {  // a backtick in the code: a longer run around it, spaced when at an end
    string t = s.Text(a, b);
    size_t longest = 0, run = 0;
    for (char c : t) run = c == '`' ? run + 1 : 0, longest = std::max(longest, run);
    mk.assign(longest + 1, '`');
    bool pad = !t.empty() && (t.front() == '`' || t.back() == '`');
    open = mk + (pad ? " " : ""), close = (pad ? " " : "") + mk;
  } else {
    open = close = mk;
  }
  s.S(SCI_INSERTTEXT, b, close.c_str());
  s.S(SCI_INSERTTEXT, a, open.c_str());
  sptr_t o = (sptr_t)open.size();
  if (caretOnly) return ret(at + o, at + o);
  return ret(a + o, b + o);
}

// applies fn to every selection (from the last to the first), one undo step; the selections follow
template <class F>
void EachSelection(Sci& s, F&& fn) {
  int n = (int)s(SCI_GETSELECTIONS), main = (int)s(SCI_GETMAINSELECTION);
  struct Sel {
    sptr_t an, ca;
    int idx;
  };
  std::vector<Sel> sels;
  for (int i = 0; i < n; i++)
    sels.push_back({s(SCI_GETSELECTIONNANCHOR, i), s(SCI_GETSELECTIONNCARET, i), i});
  std::sort(sels.begin(), sels.end(), [](const Sel& x, const Sel& y) { return std::min(x.an, x.ca) > std::min(y.an, y.ca); });
  std::vector<std::pair<sptr_t, sptr_t>> out(n);
  std::vector<bool> done(n, false);
  sptr_t lowest = PTRDIFF_MAX;
  s(SCI_BEGINUNDOACTION);
  for (auto& sel : sels) {
    sptr_t lo = std::min(sel.an, sel.ca), hi = std::max(sel.an, sel.ca);
    if (hi > lowest || (lo == hi && lo == lowest)) continue;  // (overlaps one done already)
    sptr_t before = s(SCI_GETLENGTH);
    out[sel.idx] = fn(sel.an, sel.ca);
    done[sel.idx] = true;
    sptr_t delta = s(SCI_GETLENGTH) - before;
    for (int j = 0; j < n; j++)  // (the ones after this one moved with the edit)
      if (done[j] && j != sel.idx) out[j].first += delta, out[j].second += delta;
    lowest = lo;
  }
  s(SCI_ENDUNDOACTION);
  bool first = true;
  for (int i = 0; i < n; i++) {
    if (!done[i]) continue;
    if (first) s(SCI_SETSELECTION, out[i].second, out[i].first), first = false;
    else s(SCI_ADDSELECTION, out[i].second, out[i].first);
  }
  if (n > 1 && done[main]) {
    for (int i = 0, k = 0; i < n; i++)
      if (done[i]) {
        if (i == main) s(SCI_SETMAINSELECTION, k);
        k++;
      }
  }
  s(SCI_SCROLLCARET);
}

void Toggle(EditorGroup& g, Kind k) {
  EachSelection(g.sci, [&](sptr_t an, sptr_t ca) { return ToggleOne(g.sci, an, ca, k); });
}

// ---- links
bool s_testMode = false;  // a test hook was used: the real clipboard is never read
wstring s_testUrl;

bool IsUrl(const wstring& u) {
  if (u.empty() || u.size() > 4096) return false;
  for (wchar_t c : u)
    if (c <= L' ' || c == 0x3000) return false;
  return IStarts(u, L"http://") || IStarts(u, L"https://") || IStarts(u, L"ftp://") || IStarts(u, L"mailto:") ||
         (IStarts(u, L"www.") && u.size() > 6);
}

wstring ClipboardUrl(HWND owner) {
  if (s_testMode) return IsUrl(s_testUrl) ? s_testUrl : L"";
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return {};
  wstring t = Trim(GetClipboardText(owner));
  return IsUrl(t) ? t : L"";
}

// [selection](url): the caret in the link text when there is none, else in the address (none on the
// clipboard) or after the link
void InsertLink(EditorGroup& g) {
  string url = Narrow(ClipboardUrl(g.hwnd));
  Sci& s = g.sci;
  EachSelection(s, [&](sptr_t an, sptr_t ca) -> std::pair<sptr_t, sptr_t> {
    sptr_t a = std::min(an, ca), b = std::max(an, ca);
    string t = s.Text(a, b), u = url;
    if (!t.empty() && u.empty() && IsUrl(Widen(t))) u = t, t.clear();  // (a selected address: the link's target)
    string ins = "[" + t + "](" + u + ")";
    s(SCI_SETTARGETRANGE, a, b);
    s(SCI_REPLACETARGET, ins.size(), (sptr_t)ins.c_str());
    sptr_t c = t.empty() ? a + 1 : u.empty() ? a + (sptr_t)ins.size() - 1 : a + (sptr_t)ins.size();
    return {c, c};
  });
}

// ================================================================ pasting an image
string s_testPng, s_testDib;     // test hook: the clipboard's image
std::vector<wstring> s_testFiles;  // test hook: the clipboard's file list

bool ImageExt(const wstring& p) {
  static const wchar_t* exts[] = {L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"svg", L"ico", L"tif", L"tiff", L"avif"};
  wstring e = PathExt(p);
  for (auto x : exts)
    if (e == x) return true;
  return false;
}

struct ClipImage {
  string png, dib;              // image bytes ("PNG" format, or a CF_DIB / CF_DIBV5)
  std::vector<wstring> files;   // image files copied in Explorer
  bool Any() const { return !png.empty() || !dib.empty() || !files.empty(); }
};

// What a paste would get: an image only when the clipboard has no text (text, e.g. a web page's selection with
// pictures in it, pastes as text). peek: only whether there is one (no data read).
bool ReadClipImage(HWND owner, ClipImage* out) {
  if (s_testMode) {
    if (out) out->png = s_testPng, out->dib = s_testDib, out->files = s_testFiles;
    return !s_testPng.empty() || !s_testDib.empty() || !s_testFiles.empty();
  }
  if (IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(CF_TEXT) || IsClipboardFormatAvailable(CF_OEMTEXT))
    return false;
  UINT pngFmt = RegisterClipboardFormatW(L"PNG");
  bool hdrop = IsClipboardFormatAvailable(CF_HDROP), img = IsClipboardFormatAvailable(pngFmt) ||
                                                                  IsClipboardFormatAvailable(CF_DIBV5) ||
                                                                  IsClipboardFormatAvailable(CF_DIB);
  if (!hdrop && !img) return false;
  bool opened = false;
  for (int i = 0; i < 5 && !(opened = OpenClipboard(owner)); i++) Sleep(20);
  if (!opened) return false;
  ScopeExit close{[] { CloseClipboard(); }};
  bool any = false;
  if (hdrop) {
    if (HANDLE h = GetClipboardData(CF_HDROP)) {
      UINT n = DragQueryFileW((HDROP)h, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < n && i < 100; i++) {
        wchar_t buf[MAX_PATH * 4];
        // (a file on a network path is not looked at here: a share gone offline would hold the UI for long)
        if (DragQueryFileW((HDROP)h, i, buf, (UINT)std::size(buf)) && ImageExt(buf) && (IsNetworkPath(buf) || IsFile(buf))) {
          any = true;
          if (out) out->files.push_back(buf);
        }
      }
    }
    if (any || !img) return any;
  }
  auto grab = [&](UINT fmt, string& dst) {
    HANDLE h = GetClipboardData(fmt);
    if (!h) return false;
    SIZE_T n = GlobalSize(h);
    const char* p = (const char*)GlobalLock(h);
    if (!p) return false;
    if (n > 0 && n < (SIZE_T)1 << 30) dst.assign(p, n);
    GlobalUnlock(h);
    return !dst.empty();
  };
  if (!out) return true;
  if (IsClipboardFormatAvailable(pngFmt) && grab(pngFmt, out->png)) return true;
  if (IsClipboardFormatAvailable(CF_DIBV5) && grab(CF_DIBV5, out->dib)) return true;
  return IsClipboardFormatAvailable(CF_DIB) && grab(CF_DIB, out->dib);
}

// a DIB (BITMAPINFOHEADER / V4 / V5, its masks and colour table, then the pixels) as a .bmp file's bytes
bool DibToBmp(const string& dib, string& bmp) {
  if (dib.size() < sizeof(BITMAPINFOHEADER)) return false;
  BITMAPINFOHEADER bi;
  memcpy(&bi, dib.data(), sizeof bi);
  if (bi.biSize < sizeof bi || bi.biSize > dib.size() || bi.biWidth <= 0 || bi.biHeight == 0) return false;
  size_t off = bi.biSize;
  if (bi.biSize == sizeof bi && bi.biCompression == BI_BITFIELDS) off += 12;
  if (bi.biSize == sizeof bi && bi.biCompression == 6 /* BI_ALPHABITFIELDS */) off += 16;
  size_t colors = bi.biClrUsed ? bi.biClrUsed : bi.biBitCount <= 8 ? (size_t)1 << bi.biBitCount : 0;
  off += colors * 4;
  if (off >= dib.size()) return false;
  BITMAPFILEHEADER fh{};
  fh.bfType = 0x4D42;
  fh.bfSize = (DWORD)(sizeof fh + dib.size());
  fh.bfOffBits = (DWORD)(sizeof fh + off);
  bmp.assign((const char*)&fh, sizeof fh);
  bmp += dib;
  return true;
}

ComPtr<IWICImagingFactory> Wic() {
  ComPtr<IWICImagingFactory> w;
  CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&w));
  return w;
}

// Decodes image bytes (a PNG, a .bmp from a DIB) and encodes them as PNG (keepPng: a PNG is checked and kept as
// it is). w, h: its size.
bool ToPng(const string& bytes, bool fromDib, bool keepPng, string& png, UINT& w, UINT& h, wstring& err) {
  ComPtr<IWICImagingFactory> wic = Wic();
  if (!wic) return err = L"WIC 不可用", false;
  ComPtr<IWICStream> stm;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  HRESULT hr = wic->CreateStream(&stm);
  if (SUCCEEDED(hr)) hr = stm->InitializeFromMemory((BYTE*)bytes.data(), (DWORD)bytes.size());
  if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stm.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
  if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &frame);
  if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
  if (FAILED(hr) || !w || !h) return err = L"剪贴板里的图片无法读取", false;
  if ((uint64_t)w * h > 100000000ull) return err = Format(L"图片太大（%u×%u）", w, h), false;
  if (keepPng) return png = bytes, true;
  WICPixelFormatGUID srcFmt{};
  frame->GetPixelFormat(&srcFmt);
  ComPtr<IWICFormatConverter> conv;
  hr = wic->CreateFormatConverter(&conv);
  if (SUCCEEDED(hr)) hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
  UINT stride = w * 4;
  std::vector<BYTE> px;
  try {
    px.resize((size_t)stride * h);
  } catch (const std::bad_alloc&) {
    return err = L"内存不足", false;
  }
  if (SUCCEEDED(hr)) hr = conv->CopyPixels(nullptr, stride, (UINT)px.size(), px.data());
  if (FAILED(hr)) return err = L"剪贴板里的图片无法读取", false;
  // a 32-bit DIB's fourth byte is often not alpha at all (all 0): opaque then
  bool allZero = true, opaque = true;
  for (size_t i = 3; i < px.size(); i += 4) {
    if (px[i]) allZero = false;
    if (px[i] != 255) opaque = false;
  }
  if (fromDib && allZero) {
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    opaque = true;
  }
  ComPtr<IWICBitmap> bmp;
  hr = wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, stride, (UINT)px.size(), px.data(), &bmp);
  ComPtr<IStream> out;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> fe;
  ComPtr<IWICFormatConverter> conv2;
  if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &out);
  if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
  if (SUCCEEDED(hr)) hr = enc->Initialize(out.Get(), WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fe, nullptr);
  if (SUCCEEDED(hr)) hr = fe->Initialize(nullptr);
  if (SUCCEEDED(hr)) hr = fe->SetSize(w, h);
  WICPixelFormatGUID fmt = opaque ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
  if (SUCCEEDED(hr)) hr = fe->SetPixelFormat(&fmt);
  if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv2);
  if (SUCCEEDED(hr)) hr = conv2->Initialize(bmp.Get(), fmt, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
  if (SUCCEEDED(hr)) hr = fe->WriteSource(conv2.Get(), nullptr);
  if (SUCCEEDED(hr)) hr = fe->Commit();
  if (SUCCEEDED(hr)) hr = enc->Commit();
  HGLOBAL hg = nullptr;
  if (SUCCEEDED(hr)) hr = GetHGlobalFromStream(out.Get(), &hg);
  STATSTG st{};
  if (SUCCEEDED(hr)) hr = out->Stat(&st, STATFLAG_NONAME);
  if (FAILED(hr)) return err = L"PNG 编码出错", false;
  const char* p = (const char*)GlobalLock(hg);
  if (!p) return err = L"内存不足", false;
  png.assign(p, (size_t)st.cbSize.QuadPart);
  GlobalUnlock(hg);
  return true;
}

wstring FolderSetting() { return Trim(settings::Get(L"markdown", L"pasteImageFolder", L"auto")); }

// where pasted images go (f: the setting [markdown] pasteImageFolder): auto (an assets / images / img / media folder
// beside the document, else a new "assets"), docname ("<name>.assets"), same (the document's folder), or a path
// relative to the document ("${name}": its name without the extension). Looks at the disk (a worker's job for a
// document on a network path).
wstring ImageFolder(const wstring& docPath, wstring f) {
  wstring dir = PathParent(docPath), stem = PathName(docPath);
  if (size_t dot = stem.rfind(L'.'); dot != wstring::npos && dot > 0) stem.resize(dot);
  if (f.empty() || IEq(f, L"auto")) {
    for (const wchar_t* n : {L"assets", L"images", L"img", L"media"})
      if (IsDir(PathJoin(dir, n))) return PathJoin(dir, n);
    return PathJoin(dir, L"assets");
  }
  if (IEq(f, L"docname")) return PathJoin(dir, stem + L".assets");
  if (IEq(f, L"same") || f == L"." || f == L"./") return dir;
  for (size_t p; (p = f.find(L"${name}")) != wstring::npos;) f.replace(p, 7, stem);
  std::replace(f.begin(), f.end(), L'/', L'\\');
  if ((f.size() > 1 && f[1] == L':') || IStarts(f, L"\\\\")) return FullPath(f);
  return FullPath(PathJoin(dir, f));
}

// the link from a document in fromDir to target: relative, '/' separated, percent-encoded where Markdown needs it
string LinkPath(const wstring& target, const wstring& fromDir) {
  auto parts = [](const wstring& p) {
    std::vector<wstring> v;
    for (auto& x : Split(p, L'\\'))
      if (!x.empty()) v.push_back(x);
    return v;
  };
  std::vector<wstring> t = parts(target), f = parts(fromDir);
  wstring rel;
  if (t.empty() || f.empty() || !IEq(t[0], f[0])) {  // (another drive: an absolute file URL)
    rel = L"file:///" + target;
    std::replace(rel.begin(), rel.end(), L'\\', L'/');
  } else {
    size_t c = 0;
    while (c < t.size() && c < f.size() && IEq(t[c], f[c])) c++;
    for (size_t i = c; i < f.size(); i++) rel += L"../";
    for (size_t i = c; i < t.size(); i++) rel += t[i] + (i + 1 < t.size() ? L"/" : L"");
  }
  string u = Narrow(rel), o;
  for (char ch : u) {
    switch (ch) {
      case ' ': o += "%20"; break;
      case '%': o += "%25"; break;
      case '#': o += "%23"; break;
      case '(': o += "%28"; break;
      case ')': o += "%29"; break;
      case '<': o += "%3C"; break;
      case '>': o += "%3E"; break;
      default: o += ch;
    }
  }
  return o;
}

// a name that is not taken in dir: name, name-2, name-3…
wstring FreeName(const wstring& dir, const wstring& name) {
  wstring stem = name, ext;
  if (size_t dot = name.rfind(L'.'); dot != wstring::npos && dot > 0) stem = name.substr(0, dot), ext = name.substr(dot);
  wstring p = PathJoin(dir, name);
  for (int i = 2; GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && i < 10000; i++)
    p = PathJoin(dir, stem + L"-" + std::to_wstring(i) + ext);
  return p;
}

wstring s_lastPaste;     // test hook: what the last image paste did
bool s_pasteBusy = false;  // an image paste is being written (a slow network share): the next one waits for it

// The file system part of a paste: the folder made, the files copied or the image written. Runs on a worker (an
// offline network share can take 20 s and more to fail); the result is applied on the UI thread.
struct PasteJob {
  wstring docPath, docDir, setting;  // in
  std::vector<wstring> files;        // in: image files copied in Explorer
  string png;                        // in: else the image, PNG encoded
  wstring pngName;                   // in: its name
  wstring folder, err;               // out
  std::vector<wstring> saved;        // out: the image files to link (written, copied, or already beside the document)
};

void WritePaste(PasteJob& j) {
  netio::TestDelay(j.docPath);  // (test hook: a slow share)
  j.folder = ImageFolder(j.docPath, j.setting);
  if (!IsDir(j.folder)) {
    int r = SHCreateDirectoryExW(nullptr, j.folder.c_str(), nullptr);
    if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) {
      j.err = L"无法创建文件夹 " + j.folder + L"（" + LastErrorText(r) + L"）";
      return;
    }
  }
  if (!j.files.empty()) {
    for (auto& f : j.files) {
      if (PathUnder(f, j.docDir)) {  // (already in the document's folder tree: linked where it is)
        j.saved.push_back(f);
        continue;
      }
      wstring dst = FreeName(j.folder, PathName(f));
      if (!CopyFileW(f.c_str(), dst.c_str(), TRUE)) {
        j.err = L"无法复制 " + PathName(f) + L"（" + LastErrorText() + L"）";
        return;
      }
      j.saved.push_back(dst);
    }
  } else {
    wstring dst = FreeName(j.folder, j.pngName), err;
    if (!WriteAtomic(dst, j.png, &err)) {
      j.err = L"无法保存 " + dst + (err.empty() ? L"" : L"（" + err + L"）");
      return;
    }
    j.saved.push_back(dst);
  }
}

// inserts ![](path) for the saved images at the selection (late: at the caret, the selection made meanwhile kept
// out of it); one undo step
wstring InsertPasted(EditorGroup& g, const PasteJob& j, const wstring& what, bool late) {
  // the main selection only; a selected line of text becomes the alt text
  Sci& s = g.sci;
  if (s(SCI_GETSELECTIONS) > 1 || s(SCI_SELECTIONISRECTANGLE)) {
    int m = (int)s(SCI_GETMAINSELECTION);
    s(SCI_SETSELECTION, s(SCI_GETSELECTIONNCARET, m), s(SCI_GETSELECTIONNANCHOR, m));
  }
  sptr_t a = s(SCI_GETSELECTIONSTART), b = s(SCI_GETSELECTIONEND);
  if (late) a = b = s(SCI_GETCURRENTPOS);
  string alt = s.Text(a, b);
  if (alt.find_first_of("\r\n[]") != npos || alt.size() > 200) alt.clear();
  string ins;
  wstring links;
  for (auto& f : j.saved) {
    string link = LinkPath(f, j.docDir);
    if (!ins.empty()) ins += EolOf(s);
    ins += "![" + (j.saved.size() == 1 ? alt : string()) + "](" + link + ")";
    links += (links.empty() ? L"" : L" ") + Widen(link);
  }
  s(SCI_BEGINUNDOACTION);
  s(SCI_SETTARGETRANGE, a, b);
  s(SCI_REPLACETARGET, ins.size(), (sptr_t)ins.c_str());
  s(SCI_ENDUNDOACTION);
  // (the caret after the link, not in its empty alt text: pasting the next screenshot must not nest it there)
  sptr_t caret = a + (sptr_t)ins.size();
  s(SCI_GOTOPOS, caret);
  s(SCI_SCROLLCARET);
  wstring shown = j.saved.size() == 1 ? Widen(LinkPath(j.saved[0], j.docDir)) : PathName(j.folder) + L"/";
  g_wb->Notify(L"已粘贴图片: " + shown + L"（" + what + L"）");
  return L"ok " + links;
}

// Saves the clipboard's image beside the document and inserts ![](path) for it (one undo step). Returns "ok …",
// "none" (no image: the caller pastes as usual), "pending" (written on a worker: inserted when done), or
// "error: …" / "cancelled".
wstring PasteImage(EditorGroup& g) {
  ClipImage ci;
  if (!ReadClipImage(g.hwnd, &ci)) return L"none";
  Doc* d = g.Current();
  if (!MdShown(g, true)) return L"error: no editable Markdown editor";
  if (s_pasteBusy) {
    g_wb->Notify(L"上一张粘贴的图片还在保存，请稍候再粘贴。", 1);
    return s_lastPaste = L"error: busy";
  }
  // the image goes beside the document: an untitled one is saved first (asked)
  if (d->path.empty()) {
    if (MessageBoxW(g_mainHwnd, L"粘贴的图片会保存在文档旁边，并以相对路径插入。\n这个文档还没有保存。\n\n现在保存文档吗？",
                    L"粘贴图片", MB_YESNO | MB_ICONQUESTION) != IDYES)
      return s_lastPaste = L"cancelled";
    DocPtr keep = g_wb->Share(d);
    g.Save(d, true);
    if (d->path.empty() || g.Current() != d || !MdShown(g, true)) return s_lastPaste = L"cancelled";
  }
  auto fail = [](const wstring& m) {
    g_wb->Notify(L"粘贴图片失败: " + m, 2);
    return s_lastPaste = L"error: " + m;
  };
  auto job = std::make_shared<PasteJob>();
  job->docPath = d->path, job->docDir = PathParent(d->path), job->setting = FolderSetting();
  wstring what;
  if (!ci.files.empty()) {
    job->files = ci.files;
    what = Format(L"%d 个图片文件", (int)ci.files.size());
  } else {
    string bmp;
    UINT w = 0, h = 0;
    wstring err;
    bool ok = !ci.png.empty() ? ToPng(ci.png, false, true, job->png, w, h, err)
                              : DibToBmp(ci.dib, bmp) ? ToPng(bmp, true, false, job->png, w, h, err) : (err = L"剪贴板里的图片无法读取", false);
    if (!ok) return fail(err);
    SYSTEMTIME t;
    GetLocalTime(&t);
    job->pngName = Format(L"image-%04d%02d%02d-%02d%02d%02d.png", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    what = Format(L"%u×%u，%s", w, h, FormatSize(job->png.size()).c_str());
  }
  std::weak_ptr<Doc> wd = g_wb->Share(d);
  EditorGroup* gp = &g;
  auto late = std::make_shared<bool>(false);
  s_pasteBusy = true;
  s_lastPaste = L"pending";
  *late = RunSoon([job] {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // (the shell's folder creation)
    ScopeExit end([co] {
      if (SUCCEEDED(co)) CoUninitialize();
    });
    WritePaste(*job);
  }, [job, wd, gp, late, what, fail] {
    s_pasteBusy = false;
    if (!job->err.empty()) return (void)fail(job->err);
    // written in time: inserted in the editor it was pasted in; late: in the one showing the document now, if any
    EditorGroup* in = nullptr;
    DocPtr dp = wd.lock();
    if (!*late) in = gp;
    else if (dp && g_wb)
      for (int i = -1; i < g_wb->GroupCount() && !in; i++) {
        EditorGroup* e = i < 0 ? g_wb->ActiveGroup() : g_wb->Group(i);
        if (e && e->Current() == dp.get() && MdShown(*e, true)) in = e;
      }
    if (!in) {
      g_wb->Notify(L"图片已保存到 " + job->folder + L"，但文档已关闭或不可编辑，没有插入链接。", 1);
      s_lastPaste = L"error: saved, not inserted";
      return;
    }
    s_lastPaste = InsertPasted(*in, *job, what, *late);
  }, NoMemResult([job] {
    if (job->err.empty()) job->err = kNoMemText;
  }));
  if (*late) g_wb->Notify(L"正在保存粘贴的图片…");
  return s_lastPaste;
}

// ================================================================ word count
struct Stats {
  uint64_t cjk = 0, words = 0, chars = 0, nonspace = 0, lines = 0;
};

bool Cjk(uint32_t c) {
  return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x20000 && c <= 0x3FFFD) ||
         (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x3040 && c <= 0x30FF && c != 0x30FB) || (c >= 0x31F0 && c <= 0x31FF) ||
         (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0x1100 && c <= 0x11FF) || c == 0x3005 || c == 0x3007;
}
// a letter or digit of a script written with spaces between words
bool Letter(uint32_t c) {
  if (c < 0x80) return isalnum((int)c) || c == '_';
  if (c < 0xC0 || c == 0xD7 || c == 0xF7) return c == 0xAA || c == 0xB5 || c == 0xBA;
  if ((c >= 0x2000 && c <= 0x2BFF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFE30 && c <= 0xFE4F) ||
      (c >= 0xFF00 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) ||
      (c >= 0xFF5B && c <= 0xFF65) || c >= 0x1F000 || (c >= 0xE000 && c <= 0xF8FF) || c == 0xFFFD)
    return false;
  return !Wide(c);
}

// characters (line ends not counted), CJK characters, words of other scripts; the addresses of links and
// images ("](…)") are left out
Stats CountText(std::string_view s) {
  Stats st;
  bool inWord = false;
  bool prevDigit = false;
  for (size_t i = 0; i < s.size();) {
    char c0 = s[i];
    if (c0 == ']' && i + 1 < s.size() && s[i + 1] == '(') {
      size_t j = i + 2;
      int depth = 1;
      while (j < s.size() && j - i < 2048 && s[j] != '\n' && s[j] != '\r') {
        if (s[j] == '(') depth++;
        else if (s[j] == ')' && --depth == 0) break;
        j++;
      }
      if (j < s.size() && s[j] == ')') {
        st.chars++, st.nonspace++;  // (the "]")
        i = j + 1;
        inWord = false;
        continue;
      }
    }
    uint32_t cp = NextCp(s, i);
    if (cp == '\n' || cp == '\r') {
      inWord = false;
      continue;
    }
    st.chars++;
    bool space = cp == ' ' || cp == '\t' || cp == 0x3000 || cp == 0xA0 || cp == 0xFEFF || (cp >= 0x2000 && cp <= 0x200B);
    if (!space) st.nonspace++;
    if (Cjk(cp)) {
      st.cjk++;
      inWord = false;
    } else if (Letter(cp)) {
      if (!inWord) st.words++;
      inWord = true;
      prevDigit = cp >= '0' && cp <= '9';
    } else if (inWord && i < s.size() &&
               (((cp == '\'' || cp == 0x2019) && isalpha((unsigned char)s[i])) ||
                ((cp == '.' || cp == ',') && prevDigit && isdigit((unsigned char)s[i])))) {
      // "don't", "3.14": one word
    } else {
      inWord = false;
    }
  }
  return st;
}

struct WcKey {
  Doc* doc = nullptr;
  intptr_t sdoc = 0;
  uint64_t version = 0;
  std::vector<std::pair<sptr_t, sptr_t>> sel;  // non-empty selections; none: the whole document
  bool operator==(const WcKey&) const = default;
};
struct WcResult {
  WcKey key;
  Stats st;
  bool valid = false;
};
WcResult s_wc;          // the last count
bool s_wcBusy = false;  // a count running on a worker
UINT_PTR s_wcTimer = 0;
constexpr uint64_t kWcSync = 512 << 10;  // counted at once up to this size; above, after a pause on a worker
constexpr uint64_t kWcMax = 16 << 20;    // not counted above this size

WcKey KeyOf(EditorGroup& g, Doc* d) {
  WcKey k{d, d->sdoc, d->version, {}};
  int n = (int)g.sci(SCI_GETSELECTIONS);
  for (int i = 0; i < n; i++) {
    sptr_t a = g.sci(SCI_GETSELECTIONNSTART, i), b = g.sci(SCI_GETSELECTIONNEND, i);
    if (b > a) k.sel.push_back({a, b});
  }
  std::sort(k.sel.begin(), k.sel.end());
  return k;
}

uint64_t KeyBytes(EditorGroup& g, const WcKey& k) {
  if (k.sel.empty()) return (uint64_t)g.sci(SCI_GETLENGTH);
  uint64_t t = 0;
  for (auto [a, b] : k.sel) t += (uint64_t)(b - a);
  return t;
}

uint64_t KeyLines(EditorGroup& g, const WcKey& k) {
  if (k.sel.empty()) return (uint64_t)g.sci(SCI_GETLINECOUNT);
  uint64_t t = 0;
  for (auto [a, b] : k.sel) {
    sptr_t la = g.sci(SCI_LINEFROMPOSITION, a), lb = g.sci(SCI_LINEFROMPOSITION, b);
    if (lb > la && b == g.sci(SCI_POSITIONFROMLINE, lb)) lb--;  // (up to a line's start: that line is not in it)
    t += (uint64_t)(lb - la + 1);
  }
  return t;
}

// the counted text: the selections (joined by line breaks) or the whole document
string KeyText(EditorGroup& g, const WcKey& k) {
  if (k.sel.empty()) {
    const char* p = (const char*)g.sci(SCI_GETCHARACTERPOINTER);
    return p ? string(p, (size_t)g.sci(SCI_GETLENGTH)) : string();
  }
  string t;
  for (auto [a, b] : k.sel) t += g.sci.Text(a, b) + "\n";
  return t;
}

wstring Minutes(const Stats& st) {
  double m = st.cjk / 400.0 + st.words / 200.0;
  if (m < 1) return L"不到 1 分钟";
  int mins = (int)std::ceil(m);
  return mins < 60 ? Format(L"约 %d 分钟", mins) : Format(L"约 %d 小时 %d 分钟", mins / 60, mins % 60);
}

wstring WcTip(const Stats& st, bool sel) {
  wstring t = sel ? L"选中的内容\n" : L"";
  t += L"字数: " + FormatCount(st.cjk + st.words) + L"（中日韩文字 " + FormatCount(st.cjk) + L"，其他文字的单词 " + FormatCount(st.words) + L"）\n";
  t += L"字符: " + FormatCount(st.chars) + L"（不含空格 " + FormatCount(st.nonspace) + L"）\n";
  t += L"行数: " + FormatCount(st.lines) + L"\n";
  t += L"阅读时间: " + Minutes(st) + L"\n";
  t += L"（按源文本统计，不含换行和链接地址）";
  return t;
}

void WcTimer(HWND, UINT, UINT_PTR id, DWORD);

WcKey s_wcPending;     // what the pending timer will count
int s_wcRuns = 0;      // counts done on a worker (test hook)
double s_wcMs = 0;     // the last one's time (test hook)

// a count after a pause (typing: restarted at each change, not at each status refresh)
void WcSchedule(const WcKey& k) {
  if (s_wcTimer && s_wcPending == k) return;
  if (s_wcTimer) KillTimer(nullptr, s_wcTimer);
  s_wcPending = k;
  s_wcTimer = SetTimer(nullptr, 0, 400, job::UiTimer<WcTimer>);
}

void WcTimer(HWND, UINT, UINT_PTR id, DWORD) {
  KillTimer(nullptr, id);
  if (id != s_wcTimer) return;
  s_wcTimer = 0;
  EditorGroup* g = MdGroup(false);
  if (!g) return;
  Doc* d = g->Current();
  WcKey k = KeyOf(*g, d);
  if (s_wc.valid && s_wc.key == k) return;
  if (s_wcBusy) return WcSchedule(k);  // (the one running ends first)
  if (KeyBytes(*g, k) > kWcMax) return;
  uint64_t lines = KeyLines(*g, k);
  auto text = std::make_shared<string>(KeyText(*g, k));
  s_wcBusy = true;
  StartJob([k, text, lines] {
    uint64_t t0 = NowMs();
    Stats st = CountText(*text);
    st.lines = lines;
    double ms = (double)(NowMs() - t0);
    RunOnUI([k, st, ms] {
      s_wcBusy = false;
      s_wc = {k, st, true};
      s_wcRuns++, s_wcMs = ms;
      if (g_wb) g_wb->UpdateStatus();
    });
  }, [] { s_wcBusy = false; });
}

// ================================================================ commands
WPARAM s_eat = 0;  // the WM_CHAR of the key KeyDown handled

void Run(Kind k) {
  if (EditorGroup* g = MdGroup(true)) Toggle(*g, k);
}

void RunFormatTable() {
  EditorGroup* g = MdGroup(true);
  if (!g) return;
  int r = FormatTableAtCaret(*g);
  if (r < 0) g_wb->Notify(L"光标不在 Markdown 表格中（表格需要有表头行和 |---| 分隔行）。", 1);
  else if (r == 0) g_wb->Notify(L"表格已经是对齐的。");
}

void RunFormatAll() {
  EditorGroup* g = MdGroup(true);
  if (!g) return;
  int changed = 0, n = FormatAllTables(*g, &changed);
  if (!n) g_wb->Notify(L"文档里没有 Markdown 表格。", 1);
  else if (!changed) g_wb->Notify(Format(L"%d 个表格都已经是对齐的。", n));
  else g_wb->Notify(Format(L"已对齐 %d 个表格（共 %d 个）。", changed, n));
}

void RunPasteImage() {
  EditorGroup* g = MdGroup(true);
  if (!g) return;
  if (PasteImage(*g) == L"none") g_wb->Notify(L"剪贴板里没有图片（有文字时按普通粘贴处理）。", 1);
}

UINT ParseStroke(const wstring& k, unsigned& mods) {
  mods = 0;
  wstring rest = k;
  for (size_t p; (p = rest.find(L'+', 1)) != wstring::npos; rest = rest.substr(p + 1)) {
    wstring m = Lower(rest.substr(0, p));
    if (m == L"ctrl") mods |= MOD_CTRL_;
    else if (m == L"shift") mods |= MOD_SHIFT_;
    else if (m == L"alt") mods |= MOD_ALT_;
  }
  wstring u = Lower(rest);
  if (u.size() == 1 && iswalnum(u[0])) return (UINT)towupper(u[0]);
  if (u == L"`") return VK_OEM_3;
  if (u == L"tab") return VK_TAB;
  if (u == L"enter") return VK_RETURN;
  if (u == L"insert") return VK_INSERT;
  return 0;
}
}  // namespace

// ================================================================ API
bool IsMarkdown(const Doc* d) { return MdDoc(d); }

void RegisterCommands() {
  auto active = [] { return MdGroup(true) != nullptr; };
  // keys: only while the Markdown editor has the focus (else Ctrl+B is the sidebar's, as everywhere). The palette
  // lists them while it is open (and runs them after putting the focus back in the editor); a Ctrl / Alt key typed
  // in the palette is not one of them.
  auto focused = [] {
    EditorGroup* g = MdGroup(true);
    if (!g) return false;
    if (GetFocus() == g->sci.hwnd) return true;
    return g_wb->quick && g_wb->quick->IsOpen() && !(CurrentMods() & (MOD_CTRL_ | MOD_ALT_));
  };
  cmds::Add(L"markdown.bold", L"Markdown: 加粗", L"Ctrl+B", [] { Run(Kind::Bold); }, focused);
  cmds::Add(L"markdown.italic", L"Markdown: 斜体", L"Ctrl+I", [] { Run(Kind::Italic); }, focused);
  cmds::Add(L"markdown.strikethrough", L"Markdown: 删除线", L"Alt+S", [] { Run(Kind::Strike); }, focused);
  cmds::Add(L"markdown.inlineCode", L"Markdown: 行内代码", L"Ctrl+E", [] { Run(Kind::Code); }, focused);
  cmds::Add(L"markdown.link", L"Markdown: 插入链接", L"Alt+L", [] {
    if (EditorGroup* g = MdGroup(true)) InsertLink(*g);
  }, focused);
  cmds::Add(L"markdown.formatTable", L"Markdown: 格式化表格", L"", [] { RunFormatTable(); }, active);
  cmds::Add(L"markdown.formatAllTables", L"Markdown: 格式化所有表格", L"", [] { RunFormatAll(); }, active);
  cmds::Add(L"markdown.pasteImage", L"Markdown: 粘贴图片", L"", [] { RunPasteImage(); }, active);
}

bool KeyDown(EditorGroup& g, UINT vk, unsigned mods) {
  s_eat = 0;
  if (vk != VK_RETURN && vk != VK_TAB && vk != 'V' && vk != VK_INSERT) return false;
  if (!MdShown(g, true)) return false;
  bool done = false;
  if (vk == VK_RETURN && mods == 0) done = ListEnter(g), s_eat = '\r';
  else if (vk == VK_TAB && (mods == 0 || mods == MOD_SHIFT_)) done = TableTab(g, mods == MOD_SHIFT_), s_eat = '\t';
  else if ((vk == 'V' && mods == MOD_CTRL_) || (vk == VK_INSERT && mods == MOD_SHIFT_)) {
    // (set first: the "save the document?" question pumps messages, the Ctrl+V character among them)
    if (ReadClipImage(g.hwnd, nullptr)) s_eat = vk == 'V' ? 0x16 : 0, done = PasteImage(g) != L"none";
  }
  if (!done) s_eat = 0;
  return done;
}

bool EatChar(WPARAM ch) {
  bool eat = s_eat && ch == s_eat;
  s_eat = 0;
  return eat;
}

void AppendMenu(HMENU m, EditorGroup& g, UINT id0) {
  if (!MdShown(g, false)) return;
  bool ro = !MdShown(g, true);
  AppendMenuW(m, MF_STRING | (ro || !ReadClipImage(g.hwnd, nullptr) ? MF_GRAYED : 0), id0 + 0, L"粘贴图片");
  Table tb;
  if (FindTable(g.sci, g.sci(SCI_LINEFROMPOSITION, g.sci(SCI_GETCURRENTPOS)), tb))
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), id0 + 1, L"格式化表格");
  HMENU sub = CreatePopupMenu();
  UINT f = MF_STRING | (ro ? MF_GRAYED : 0);
  AppendMenuW(sub, f, id0 + 3, L"加粗\tCtrl+B");
  AppendMenuW(sub, f, id0 + 4, L"斜体\tCtrl+I");
  AppendMenuW(sub, f, id0 + 5, L"删除线\tAlt+S");
  AppendMenuW(sub, f, id0 + 6, L"行内代码\tCtrl+E");
  AppendMenuW(sub, f, id0 + 7, L"插入链接\tAlt+L");
  AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(sub, f, id0 + 2, L"格式化所有表格");
  AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Markdown");
}

bool MenuCommand(EditorGroup& g, UINT id, UINT id0) {
  if (id < id0 || id >= id0 + 16) return false;
  if (!MdShown(g, true)) return true;
  // the editing items as their commands (a keyboard macro being recorded records them), else directly
  static const wchar_t* const ids[] = {nullptr, L"markdown.formatTable", L"markdown.formatAllTables", L"markdown.bold",
                                       L"markdown.italic", L"markdown.strikethrough", L"markdown.inlineCode", L"markdown.link"};
  if (UINT k = id - id0; k < 8 && ids[k] && MdGroup(true) == &g && cmds::Run(ids[k])) return true;
  switch (id - id0) {
    case 0: PasteImage(g); break;
    case 1:
      if (FormatTableAtCaret(g) == 0) g_wb->Notify(L"表格已经是对齐的。");
      break;
    case 2: RunFormatAll(); break;
    case 3: Toggle(g, Kind::Bold); break;
    case 4: Toggle(g, Kind::Italic); break;
    case 5: Toggle(g, Kind::Strike); break;
    case 6: Toggle(g, Kind::Code); break;
    case 7: InsertLink(g); break;
  }
  return true;
}

bool PasteImageIfAny(EditorGroup& g) {
  if (!MdShown(g, true) || !ReadClipImage(g.hwnd, nullptr)) return false;
  return PasteImage(g) != L"none";
}

bool FormatTablesInstead(Doc* d) {
  EditorGroup* g = MdGroup(true);
  if (!g || g->Current() != d) return false;
  int changed = 0, n = FormatAllTables(*g, &changed);
  if (!n) return false;
  g_wb->Notify(changed ? Format(L"没有找到 Markdown 的格式化工具（prettier 等）：已对齐 %d 个表格。", changed)
                       : L"没有找到 Markdown 的格式化工具（prettier 等）：表格都已经是对齐的。");
  return true;
}

void AddStatusItems(std::vector<StatusItem>& R, EditorGroup* g, Doc* d) {
  if (!g || !MdDoc(d) || g->Current() != d || !MdShown(*g, false)) return;
  WcKey k = KeyOf(*g, d);
  bool sel = !k.sel.empty();
  StatusItem it;
  auto show = [&](const Stats& st, bool stale) {
    it.text = (sel ? L"已选 " : L"") + FormatCount(st.cjk + st.words) + L" 字";
    it.tip = WcTip(st, sel) + (stale ? L"\n（正在更新…）" : L"");
  };
  if (s_wc.valid && s_wc.key == k) {
    show(s_wc.st, false);
  } else if (uint64_t bytes = KeyBytes(*g, k); bytes > kWcMax) {
    it.text = sel ? L"已选 — 字" : L"— 字";
    it.tip = sel ? L"选中的内容超过 16 MB，不统计字数" : L"文档超过 16 MB，不统计字数（选中一部分可以统计选区）";
  } else if (bytes <= kWcSync) {
    Stats st = CountText(KeyText(*g, k));
    st.lines = KeyLines(*g, k);
    s_wc = {k, st, true};
    show(st, false);
  } else {
    if (s_wc.valid && s_wc.key.doc == d && s_wc.key.sdoc == d->sdoc && s_wc.key.sel.empty() == !sel) show(s_wc.st, true);
    else it.text = sel ? L"已选 … 字" : L"… 字", it.tip = L"正在统计字数…";
    WcSchedule(k);
  }
  wstring tip = it.tip;
  it.onClick = [tip] {
    if (g_wb && g_wb->status) ShowTip(g_wb->status->hwnd, tip);
  };
  R.push_back(std::move(it));
}

wstring Remote(EditorGroup& g, const wstring& argIn) {
  wstring arg = Trim(argIn);
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), a = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  const wchar_t* usage =
      L"error: view editor md testimg <png|bmp file>|files <a>|<b>|off | testurl <url>|off | pasteimg | folder | table | tables | "
      L"bold|italic|strike|code|link | words | wordtip | key enter|tab|stab|ctrlv | stroke <keys> | lastpaste | dump <file> | "
      L"sel a:c[,a:c] | caret | undo | redo | focus";
  if (op == L"testimg") {  // the clipboard's image for the tests (the real clipboard is never read once set)
    s_testPng.clear(), s_testDib.clear(), s_testFiles.clear();
    if (a.empty() || a == L"off") return s_testMode = !s_testUrl.empty(), L"ok off";
    s_testMode = true;
    if (a.rfind(L"files ", 0) == 0) {
      for (auto& f : Split(a.substr(6), L'|'))
        if (!Trim(f).empty()) s_testFiles.push_back(FullPath(Trim(f)));
      return Format(L"ok %d files", (int)s_testFiles.size());
    }
    string bytes;
    if (!ReadAll(a, bytes)) return L"error: cannot read " + a;
    if (PathExt(a) == L"bmp" && bytes.size() > sizeof(BITMAPFILEHEADER)) s_testDib = bytes.substr(sizeof(BITMAPFILEHEADER));
    else s_testPng = bytes;
    return Format(L"ok %s %u bytes", s_testDib.empty() ? L"png" : L"dib", (unsigned)bytes.size());
  }
  if (op == L"testurl") {  // the clipboard's text for "insert link"
    s_testUrl = a == L"off" ? L"" : a;
    s_testMode = true;
    return L"ok";
  }
  if (op == L"lastpaste") return s_lastPaste;
  if (op == L"setfolder") {  // setfolder <auto|docname|same|path>: the pasted images' folder setting
    settings::Set(L"markdown", L"pasteImageFolder", a.empty() ? wstring(L"auto") : a);
    return L"ok";
  }
  bool md = MdShown(g, false);
  if (!md && (op == L"folder" || op == L"words" || op == L"wordtip")) return L"error: no Markdown editor";
  Sci& s = g.sci;
  if (op == L"folder") {
    Doc* d = g.Current();
    return d->path.empty() ? L"error: untitled" : ImageFolder(d->path, FolderSetting());
  }
  if (op == L"words") {
    Doc* d = g.Current();
    WcKey k = KeyOf(g, d);
    Stats st = CountText(KeyText(g, k));
    st.lines = KeyLines(g, k);
    std::vector<StatusItem> items;
    AddStatusItems(items, &g, d);
    wstring shown = items.empty() ? L"(none)" : items[0].text;
    return Format(L"words=%llu cjk=%llu latin=%llu chars=%llu nonspace=%llu lines=%llu sel=%d status=[%s] cached=%d busy=%d runs=%d lastMs=%.0f",
                  st.cjk + st.words, st.cjk, st.words, st.chars, st.nonspace, st.lines, (int)!k.sel.empty(),
                  shown.c_str(), (int)(s_wc.valid && s_wc.key == k), (int)s_wcBusy, s_wcRuns, s_wcMs);
  }
  if (op == L"wordtip") {
    std::vector<StatusItem> items;
    AddStatusItems(items, &g, g.Current());
    return items.empty() ? L"(none)" : items[0].text + L"\n" + items[0].tip;
  }
  if (op == L"dump") {  // dump <file>: the document's bytes as they are in the editor
    if (a.empty()) return L"error: dump <file>";
    wstring err;
    return WriteAtomic(a, s.All(), &err) ? Format(L"ok %llu bytes", (unsigned long long)s(SCI_GETLENGTH)) : L"error: " + err;
  }
  if (op == L"sel") {  // sel <anchor>:<caret>[,<anchor>:<caret>...] (byte positions; the first is the main one)
    auto parts = Split(a, L',');
    for (size_t i = 0; i < parts.size(); i++) {
      long long an = 0, ca = 0;
      if (swscanf_s(parts[i].c_str(), L"%lld:%lld", &an, &ca) != 2) ca = an = _wtoi64(parts[i].c_str());
      if (i == 0) s(SCI_SETSELECTION, (sptr_t)ca, (sptr_t)an);
      else s(SCI_ADDSELECTION, (sptr_t)ca, (sptr_t)an);
    }
    s(SCI_SETMAINSELECTION, 0);
    return L"ok";
  }
  if (op == L"caret") {  // the selections: anchor:caret, the main one first
    int n = (int)s(SCI_GETSELECTIONS), m = (int)s(SCI_GETMAINSELECTION);
    wstring r = Format(L"%lld:%lld", (long long)s(SCI_GETSELECTIONNANCHOR, m), (long long)s(SCI_GETSELECTIONNCARET, m));
    for (int i = 0; i < n; i++)
      if (i != m) r += Format(L",%lld:%lld", (long long)s(SCI_GETSELECTIONNANCHOR, i), (long long)s(SCI_GETSELECTIONNCARET, i));
    return r;
  }
  if (op == L"undo" || op == L"redo") {
    s(op == L"undo" ? SCI_UNDO : SCI_REDO);
    return L"ok";
  }
  if (op == L"focus") {
    SetFocus(s.hwnd);
    return GetFocus() == s.hwnd ? L"ok" : L"error: focus";
  }
  if (op == L"stroke") {  // a key through the command dispatch, as typed (focus matters: see RegisterCommands)
    unsigned mods = 0;
    UINT vk = ParseStroke(a, mods);
    if (!vk) return L"error: stroke <keys>";
    bool sb = g_wb->SidebarVisible();
    bool h = cmds::HandleKey(vk, mods, false);
    bool sb2 = g_wb->SidebarVisible();
    if (sb2 != sb) g_wb->ToggleSidebar();  // (put back: only the report matters)
    return Format(L"%s sidebarToggled=%d focus=%d", h ? L"handled" : L"passed", (int)(sb != sb2), (int)(GetFocus() == s.hwnd));
  }
  if (!md) return L"error: no Markdown editor";
  bool ro = !MdShown(g, true);
  if (ro && op != L"key") return L"error: read-only";
  if (op == L"pasteimg") {
    if (!s_testMode) return L"error: testimg first (the real clipboard is not read)";
    return PasteImage(g);
  }
  if (op == L"table") {
    int r = FormatTableAtCaret(g);
    return r < 0 ? L"none" : r ? L"ok changed" : L"ok unchanged";
  }
  if (op == L"tables") {
    int changed = 0, n = FormatAllTables(g, &changed);
    return Format(L"ok tables=%d changed=%d", n, changed);
  }
  if (op == L"bold" || op == L"italic" || op == L"strike" || op == L"code") {
    Toggle(g, op == L"bold" ? Kind::Bold : op == L"italic" ? Kind::Italic : op == L"strike" ? Kind::Strike : Kind::Code);
    return L"ok";
  }
  if (op == L"link") {
    if (!s_testMode) s_testMode = true, s_testUrl.clear();  // (never the real clipboard)
    InsertLink(g);
    return L"ok";
  }
  if (op == L"key") {  // key enter|tab|stab|ctrlv: the editor's key handling (unhandled Enter / Tab go to Scintilla)
    UINT vk = a == L"enter" ? VK_RETURN : a == L"tab" || a == L"stab" ? VK_TAB : a == L"ctrlv" ? 'V' : 0;
    unsigned mods = a == L"stab" ? MOD_SHIFT_ : a == L"ctrlv" ? MOD_CTRL_ : 0;
    if (!vk) return L"error: key enter|tab|stab|ctrlv";
    if (a == L"ctrlv" && !s_testMode) return L"error: testimg first (the real clipboard is not read)";
    if (KeyDown(g, vk, mods)) return s_eat = 0, L"handled";
    if (vk == 'V') return L"passed";  // (an ordinary paste would read the real clipboard: not done)
    if (mods) return L"passed";
    s(vk == VK_RETURN ? SCI_NEWLINE : SCI_TAB);
    return L"passed";
  }
  return usage;
}

int CharCols(uint32_t cp) { return Cols(cp); }
}  // namespace mdedit
