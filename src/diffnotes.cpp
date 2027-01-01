// Review notes in the comparison view (notes.h): where the caret or the selection is as a place for one, and the notes
// there are, shown in the line number column: an icon on the first line, a tint on all of them.
#include "chrome.h"
#include "diffview.h"
#include "notes.h"

namespace {
constexpr wchar_t kNoteIcon = 0xEA6B;  // codicon "comment"
D2D1_COLOR_F NoteColor(bool sent) { return sent ? g_theme.fgMuted : Hex(g_theme.dark ? 0xE2B34Bu : 0xA86A00u); }
}  // namespace

// A comparison of two files: each side is the current version of its own.
int DiffView::NoteSide(int ver) const { return ver == 1 || (doc_ && !doc_->diffLeftPath.empty()) ? 1 : 0; }

bool DiffView::NoteSpot(wstring& path, int& side, int& first, int& last, std::vector<string>& lines) const {
  if (!doc_ || rows_.empty()) return false;
  Pos a, b;
  SelRange(a, b);
  if (b.row > a.row && b.col == 0) b.row--;  // (ends at the start of a row)
  // The new version's lines, unless only removed ones are meant; side by side: those of the side selected in, where an
  // unchanged line stands for the new version's too.
  int lo[2] = {-1, -1}, hi[2] = {-1, -1};
  bool changed = false;
  for (int i = a.row; i <= b.row && i < (int)rows_.size(); i++) {
    const Row& r = rows_[i];
    changed = changed || r.kind != Same;
    for (int v = 0; v < 2; v++) {
      int l = v ? r.r : r.l;
      if (l < 0) continue;
      if (lo[v] < 0) lo[v] = l;
      hi[v] = l;
    }
  }
  int ver = hi[1] >= 0 ? 1 : 0;
  if (!inline_ && selSide_ == 0 && hi[0] >= 0 && (changed || NoteSide(0) == 1)) ver = 0;
  if (hi[ver] < 0) return false;
  path = SidePath(ver);
  side = NoteSide(ver);
  first = lo[ver], last = hi[ver];
  const auto& src = ver ? R_ : L_;
  lines.assign(src.begin(), src.end());
  for (auto& l : lines)
    if (!l.empty() && l.back() == '\r') l.pop_back();
  return true;
}

void DiffView::PlaceNotes() {
  if (noteStamp_ == notes::Stamp() && noteDoc_ == doc_.get() && noteVersion_ == version_) return;
  noteDoc_ = doc_.get(), noteVersion_ = version_;
  noteAt_.clear();
  if (doc_ && !doc_->diffPath.empty())
    for (int v = 0; v < 2; v++)
      for (auto& p : notes::Place(SidePath(v), NoteSide(v), v ? R_ : L_))
        for (int l = p.line; l <= p.end; l++) {
          auto& n = noteAt_[(uint64_t)v << 32 | (uint32_t)l];
          n.sent = n.ids.empty() ? p.sent : n.sent && p.sent;
          if (l == p.line) n.ids.push_back(p.id);
          else n.more = true;
        }
  noteStamp_ = notes::Stamp();  // (Place may have read the store again)
}

const DiffView::NoteMark* DiffView::NoteOf(int ver, int line) const {
  auto it = noteAt_.find((uint64_t)ver << 32 | (uint32_t)line);
  return it == noteAt_.end() ? nullptr : &it->second;
}

// Over the line number of a line with a note. True: the number is not drawn.
bool DiffView::PaintNote(Canvas& c, int ver, int line, float x, float y, float w, float h) {
  const NoteMark* n = line < 0 ? nullptr : NoteOf(ver, line);
  if (!n) return false;
  D2D1_COLOR_F col = NoteColor(n->sent);
  c.Fill(x, y, w - 4, h, Alpha(col, g_theme.dark ? 0.20f : 0.16f));
  if (n->ids.empty()) return false;
  c.Icon(kNoteIcon, x + (w - 4) / 2, y + lineH_ / 2, col, gfx::Role::IconSmall);
  return true;
}

// The notes that start on the line whose number is under the point
const DiffView::NoteMark* DiffView::NoteUnder(float x, float y, int* rowOut) {
  PlaceNotes();
  if (noteAt_.empty() || x < 0 || x >= ContentW()) return nullptr;
  int side = inline_ || x < ColW() ? 0 : 1, row = -1;
  if (!RowUnder(y, row)) return nullptr;
  float x0 = (inline_ ? 0 : side * ColW()) + StripW(side), numW = (NumGutterW() - charW_ * 2 - 4) / (inline_ ? 2 : 1);
  if (x < x0 || x >= x0 + numW * (inline_ ? 2 : 1)) return nullptr;
  const Row& r = rows_[row];
  int ver = inline_ ? (x < x0 + numW ? 0 : 1) : side, line = ver ? r.r : r.l;
  const NoteMark* n = line < 0 ? nullptr : NoteOf(ver, line);
  if (rowOut) *rowOut = row;
  return n && !n->ids.empty() ? n : nullptr;
}

bool DiffView::NoteClick(float x, float y) {
  const NoteMark* n = NoteUnder(x, y);
  if (!n) return false;
  RunOnUI([id = n->ids[0]] { notes::EditOne(id); });  // (a dialog: not inside the mouse message)
  return true;
}

void DiffView::NoteHover(float x, float y) {
  int row = -1;
  const NoteMark* n = selecting_ ? nullptr : NoteUnder(x, y, &row);
  if (!n) row = -1;
  if (row == noteHover_) return;
  noteHover_ = row;
  if (n) ShowTip(hwnd, notes::Tip(n->ids));
  else HideTip();
}

wstring DiffView::NotesText() {  // test hook
  PlaceNotes();
  wstring s;
  for (int i = 0; i < (int)rows_.size(); i++)
    for (int v = 0; v < 2; v++) {
      int l = v ? rows_[i].r : rows_[i].l;
      const NoteMark* n = l < 0 ? nullptr : NoteOf(v, l);
      if (n) s += Format(L"row %d %s %d%s%s\n", i, v ? L"new" : L"old", l + 1, n->ids.empty() ? L" more" : L" note", n->sent ? L" sent" : L"");
    }
  return s.empty() ? L"none" : s;
}
