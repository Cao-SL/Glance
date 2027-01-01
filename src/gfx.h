// Theme colors, Direct2D/DirectWrite factories, a small drawing helper and Codicon glyphs.
#pragma once
#include "base.h"

inline D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.f) {
  return {((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a};
}
inline COLORREF CR(uint32_t rgb) { return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }
inline COLORREF CR(D2D1_COLOR_F c) { return RGB(int(c.r * 255), int(c.g * 255), int(c.b * 255)); }
inline D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { return {c.r, c.g, c.b, a}; }

struct Theme {
  bool dark = true;
  // workbench (D2D colors)
  D2D1_COLOR_F editorBg, sideBg, actBg, panelBg, tabBg, tabActiveBg, statusBg, statusFg, statusItemHover;
  D2D1_COLOR_F fg, fgMuted, fgDisabled, border, accent, focusBorder, hover, selected, selectedInactive;
  D2D1_COLOR_F inputBg, inputBorder, buttonBg, buttonHover, buttonFg, badgeBg, badgeFg, scrollThumb,
      scrollThumbHover, shadow, menuBg, link, codeBg, quoteBar, matchFg;
  D2D1_COLOR_F gitModified, gitAdded, gitDeleted, gitUntracked, gitConflict, gitIgnored, gitRenamed;
  // syntax (RGB)
  uint32_t synFg, synComment, synKeyword, synControl, synType, synString, synNumber, synPreproc, synOperator,
      synFunction, synVariable, synRegex, synEscape, synTag, synAttr, synHeading, synLink, synError, synProperty,
      synDiffAdd, synDiffDel, synDiffHeader, synConstant;
  // editor (RGB)
  uint32_t edBg, edFg, edLineNo, edLineNoActive, edCaretLine, edSelection, edSelectionInactive, edWhitespace,
      edIndentGuide, edFindMatch, edWordHighlight, edCaret, edAddedBg, edDeletedBg;
  // terminal
  uint32_t ansi[16];
  uint32_t termBg, termFg;
};
extern Theme g_theme;
void LoadTheme(bool dark);

// Codicon glyphs (font embedded as resource).
namespace ic {
constexpr wchar_t Files = 0xEAF0, Search = 0xEA6D, Scm = 0xEA68, Settings = 0xEB51, ChevronRight = 0xEAB6,
                  ChevronDown = 0xEAB4, ChevronUp = 0xEAB7, Close = 0xEA76, Dot = 0xEA71, NewFile = 0xEA7F,
                  NewFolder = 0xEA80, Refresh = 0xEB37, CollapseAll = 0xEAC5, File = 0xEA7B, Folder = 0xEA83,
                  FolderOpen = 0xEAF7, FileCode = 0xEAE9, FileMedia = 0xEAEA, Markdown = 0xEB1D, Terminal = 0xEA85,
                  Split = 0xEB56, Add = 0xEA60, Trash = 0xEA81, Check = 0xEAB2, Discard = 0xEAE2, ArrowUp = 0xEAA1,
                  ArrowDown = 0xEA9A, Sync = 0xEA77, Ellipsis = 0xEA7C, CaseSensitive = 0xEAB1, WholeWord = 0xEB7E,
                  Regex = 0xEB38, Replace = 0xEB3D, ReplaceAll = 0xEB3C, OpenPreview = 0xEB28, Error = 0xEA87,
                  Warning = 0xEA6C, Info = 0xEA74, FileBinary = 0xEAE8, FileZip = 0xEAEF, FilePdf = 0xEAEB,
                  History = 0xEA82, GitCommit = 0xEAFC, Diff = 0xEAE1, Remove = 0xEB3B, GoToFile = 0xEA94,
                  Method = 0xEA8C, Class = 0xEB5B, Variable = 0xEA88, ClearAll = 0xEABF, ArrowRight = 0xEA9C,
                  CloudDown = 0xEAC2, CloudUp = 0xEAC3, Repo = 0xEA62, LayoutPanel = 0xEBF2, Book = 0xEAA4,
                  Gear = 0xEAF8, LinkExternal = 0xEB14, Copy = 0xEBCC, Save = 0xEB4B, ListFlat = 0xEB84,
                  Filter = 0xEAF1, WordWrap = 0xEB80, TextSize = 0xEB69, Key = 0xEB11, Database = 0xEACE,
                  Text = 0xEC5E, Code = 0xEAC4, Color = 0xEB5C, Json = 0xEA8B, Kebab = 0xEB10, Maximize = 0xEB4C,
                  Dash = 0xEACC, Branch = 0xEA68, Merge = 0xEAFE, Pin = 0xEB2B, Edit = 0xEA73, Output = 0xEB9D,
                  Checklist = 0xEAB3, Lock = 0xEA75, Unlock = 0xEB74;
}

namespace gfx {
void Init();
ID2D1Factory1* D2D();
IDWriteFactory5* DW();
IDWriteFontCollection1* IconCollection();
const wstring& UiFont();
const wstring& MonoFont();

enum class Role { UI, UISmall, UIBold, Header, Icon, IconSmall, IconLarge, Mono, Count };
IDWriteTextFormat* Fmt(Role r);
// Custom format; centered vertically, single line with ellipsis unless wrap is true.
ComPtr<IDWriteTextFormat> MakeFormat(const wstring& family, float sizeDip, DWRITE_FONT_WEIGHT w = DWRITE_FONT_WEIGHT_NORMAL,
                                     DWRITE_FONT_STYLE s = DWRITE_FONT_STYLE_NORMAL, bool wrap = false,
                                     IDWriteFontCollection* coll = nullptr);
float TextWidth(std::wstring_view s, IDWriteTextFormat* f);
}  // namespace gfx

// Thin wrapper over a render target with one reusable brush.
struct CanvasRec;  // (uia.h)

class Canvas {
 public:
  static CanvasRec* rec;  // set while a view is asked what it shows (uia.h)
  ID2D1RenderTarget* rt;
  explicit Canvas(ID2D1RenderTarget* t);
  ID2D1SolidColorBrush* B(D2D1_COLOR_F c) {
    brush_->SetColor(c);
    return brush_.Get();
  }
  void Fill(float x, float y, float w, float h, D2D1_COLOR_F c);
  void FillRound(float x, float y, float w, float h, float r, D2D1_COLOR_F c);
  void Stroke(float x, float y, float w, float h, D2D1_COLOR_F c, float width = 1.f);
  void StrokeRound(float x, float y, float w, float h, float r, D2D1_COLOR_F c, float width = 1.f);
  void Line(float x1, float y1, float x2, float y2, D2D1_COLOR_F c, float width = 1.f);
  void Text(std::wstring_view s, float x, float y, float w, float h, D2D1_COLOR_F c,
            IDWriteTextFormat* f = nullptr, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING);
  // Draws text with some characters (positions) in a highlight color/bold.
  void TextHighlighted(std::wstring_view s, const std::vector<int>& hl, float x, float y, float w, float h,
                       D2D1_COLOR_F c, D2D1_COLOR_F hc, IDWriteTextFormat* f = nullptr);
  void Said(std::wstring_view s, float x, float y, float w, float h);  // text drawn some other way: for `rec` only
  void Icon(wchar_t glyph, float cx, float cy, D2D1_COLOR_F c, gfx::Role role = gfx::Role::Icon);
  void PushClip(float x, float y, float w, float h);
  void PopClip();

 private:
  ComPtr<ID2D1SolidColorBrush> brush_;
  float s_ = 1.f;  // device pixels per DIP
  void SnapSpan(float a, float len, float& o0, float& o1) const;
  float SnapWidth(float width) const;
  D2D1_RECT_F StrokeRect(float x, float y, float w, float h, float width, float& sw) const;
};
