// Hex view (DocKind::Hex): the bytes of a file. A row is the offset, 16 bytes in hex (8 + 8) and the same bytes
// as ASCII ('.' for the rest); narrow views show 8 bytes a row. Binary files open here; any file can, with
// 以十六进制打开 (editor.openAsHex), in a tab of its own.
// The file is never read whole: the rows on screen are read in 64 KB blocks (a small cache, the file opened only
// while reading, shared for writing and deleting), so a 4 GB file opens at once and other programs can keep
// writing it. When it changes on disk the view re-reads it, keeping the scroll position and the selection.
// Bytes are selected with the mouse (click, Shift+click, drag) and the keys (arrows, PageUp/PageDown, Home/End,
// with Ctrl: the whole file, with Shift: extend); Ctrl+C copies them as hex text ("4D 5A 90 00"), Ctrl+G goes to
// an offset ("0x1F40", "1F40h", "8000"). The status bar shows the offset, the selection and the byte's value.
// Editing overwrites bytes, never inserts or deletes: hex digits in the hex column (two a byte, the caret moves on
// after the second) or characters in the text column (Tab switches); changed bytes are coloured, Ctrl+Z / Ctrl+Y
// undo and redo (a byte a step). The changes live in the document (Doc::hexEdits), not in the file, until Ctrl+S
// writes just the changed bytes in place (a 4 GB file is never read or copied): first asking 覆盖 / 取消 if the file
// changed on disk since, and keeping the file's content in local history when it is a text file within its size
// limit. Read-only files refuse edits.
// On a network path (a share that may be slow or not answer) the UI thread never touches the file: blocks are read
// on a worker (one read at a time per view; rows not read yet stay blank, 正在读取… over them once it takes long),
// the size comes from the document (looked at on a worker when it was opened or changed), copying reads the
// selection on a worker, and Ctrl+S looks at the file and writes the bytes on a worker (netio: 正在保存…, closing
// waits for it; 覆盖 / 取消 is asked when it comes back).
#pragma once
#include "doc.h"
#include "pane.h"

struct StatusItem;

namespace hexview {
bool SniffBinary(const wstring& path);   // the start of the file looks binary (as the text loader decides)
void InitDoc(Doc* d, bool binary);       // makes d (path set) a Hex doc: kind, read-only, size, time stamp
void OpenAsHex(const wstring& path);     // a hex tab for the file (the open one if there is)
// "0x1F40", "1F40h", "$1F40", "1f40" (hex digits with a letter) or "8000" (decimal); false: not an offset
bool ParseOffset(const wstring& text, uint64_t& off);
// Ctrl+S on a Hex doc: writes the changed bytes in place. True: saved (or nothing to save); false: not saved
// (cancelled, or failed and said why).
bool Save(Doc* d);
}  // namespace hexview

class HexView : public Pane {
 public:
  HexView();
  ~HexView();
  void SetDoc(DocPtr d);
  Doc* Current() const { return doc_.get(); }
  void Reload();               // the file changed on disk: read again (scroll position and selection kept)
  void ApplyZoom(int zoom);    // follows the editor zoom
  void GotoOffset(uint64_t off);
  void PromptGoto();           // asks for an offset (Ctrl+G)
  void SelectAll();
  wstring SelectionHex();      // the selected bytes as hex text (what Ctrl+C copies); "" if unreadable
  void Copy(bool asText);      // to the clipboard: hex text, or the bytes as ASCII text
  void SaveView(uint64_t& top, uint64_t& caret, uint64_t& anchor) const;
  void RestoreView(uint64_t top, uint64_t caret, uint64_t anchor);
  void StatusItems(std::vector<StatusItem>& out);
  // test hook (view editor hex.<op>): state | goto <off> | select <a> <b> | scroll <rows> | key <name> |
  // row <n> | copytext | click <x> <y> [shift] | status | reload | col hex|text | type <chars> (as typed) |
  // undo | redo | value <off> (the byte as shown, "-" unreadable)
  wstring Remote(const wstring& op, const wstring& arg);
  void Undo(bool redo);
  std::function<void()> onState;  // caret / selection / size changed
  std::function<void()> onFocus;

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void Char(wchar_t ch) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;

 private:
  DocPtr doc_;
  uint64_t size_ = 0;
  wstring readError_;  // the last read failed: why (shown over the rows)
  int bpr_ = 16;       // bytes per row
  uint64_t top_ = 0;   // offset of the first row shown (a multiple of bpr_)
  uint64_t caret_ = 0, anchor_ = 0;
  bool selecting_ = false;
  bool text_ = false;  // typing goes to the text column (else the hex column)
  int nibble_ = 0;     // hex column: 1 after the caret byte's high digit was typed
  ScrollBar vbar_;
  ComPtr<IDWriteTextFormat> fmt_;
  float fontSize_ = 14, rowH_ = 19, charW_ = 8;
  // read cache: 64 KB blocks
  struct Block {
    uint64_t index = 0, used = 0;
    std::vector<uint8_t> data;  // (shorter at the end of the file; empty when unreadable)
    bool ok = false;
  };
  std::vector<Block> cache_;
  uint64_t clock_ = 0;
  // network path: blocks read on a worker
  bool net_ = false;
  bool reading_ = false;      // a worker reads blocks for this view
  bool readLate_ = false;     // ... and it is taking long (正在读取… over the rows)
  bool netSlow_ = false;      // the last read was late: the next one does not wait for it either
  uint64_t gen_ = 0;          // SetDoc / Reload: what a worker read for an earlier one is dropped
  uint64_t retryAt_ = 0;      // a failed open of the file is tried again from then (NowMs)
  int readOnlyAttr_ = -1;     // the file's read-only attribute as the worker saw it (-1 not known yet)
  std::shared_ptr<char> alive_ = std::make_shared<char>(0);  // (workers hold it weakly: the view went away)

  void Load(uint64_t from, uint64_t to);  // the blocks covering [from, to)
  void LoadNet(const std::vector<uint64_t>& missing);  // on a worker; the view is repainted when they come
  void CopyNet(uint64_t lo, uint64_t n, bool asText);  // Copy on a network path: read on a worker
  int ByteAt(uint64_t off);               // -1: not read / unreadable (the file's byte: Value adds the edits)
  int Value(uint64_t off);                // the byte as shown: typed over, or the file's (loaded if need be)
  bool Edited(uint64_t off) const;        // typed over, not saved
  bool CanEdit();                         // false: said why (read-only file, unreadable, empty)
  void Put(uint64_t off, uint8_t v, bool joinNibble);  // types v over the byte at off (an undo step)
  void Apply(uint64_t off, uint8_t v);    // the byte at off shows v from now on (the document's edits)
  void Edit(uint64_t off);                // after an edit: changed flag, the other views, the caret
  bool ReadRange(uint64_t off, size_t n, string& out, wstring* err) const;  // straight from the file
  // geometry (DIPs)
  int Digits() const;  // offset digits: 8, more for files over 4 GB
  float HeaderH() const { return rowH_ + 6; }
  float XOff() const { return 14; }
  float XHex() const { return XOff() + (Digits() + 3) * charW_; }
  float HexX(int i) const { return XHex() + (3 * i + (bpr_ == 16 && i >= 8 ? 1 : 0)) * charW_; }
  float XAsc() const { return HexX(bpr_ - 1) + 5 * charW_; }
  float WidthFor(int bpr) const;
  int VisibleRows() const;
  uint64_t Rows() const { return (size_ + bpr_ - 1) / bpr_; }
  void Relayout();  // bytes per row for the width; keeps the top row's offset
  void ClampTop();
  void EnsureVisible(uint64_t off);
  void MoveCaret(uint64_t off, bool extend);
  bool HitTest(float x, float y, uint64_t& off) const;
  void ShowMenu();
  void Changed();  // caret / selection moved: repaint, status
  wstring RowText(uint64_t row);  // as drawn (test hook)
};
