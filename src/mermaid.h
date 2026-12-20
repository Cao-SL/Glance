// Native Mermaid diagrams for the Markdown preview: flowchart / graph, sequenceDiagram, classDiagram, stateDiagram,
// erDiagram, pie and gantt. No script engine: a small parser per diagram type, a layered (Sugiyama-style) layout for
// flowcharts (shared by class, state and ER diagrams), a row / column layout for sequence diagrams, simple geometry
// for the charts, and Direct2D drawing. Other diagram types and syntax errors are reported, not drawn.
#pragma once
#include "gfx.h"

class Canvas;

namespace mermaid {
struct Diagram;  // parsed + laid out; immutable after Build (built on any thread, drawn on the UI thread)

// Colour roles of the drawing; ThemePalette fills them from the app theme (light / dark).
enum Role : uint8_t {
  NodeFill, NodeStroke, NodeText, EdgeLine, EdgeText, LabelBg, ClusterFill, ClusterStroke, ClusterText, NoteFill,
  NoteStroke, NoteText, ActorFill, ActorStroke, ActorText, Lifeline, FrameStroke, FrameTabFill, FrameText, ActFill,
  ActStroke, NumFill, NumText,
  // class / state / ER diagrams and charts (pie, gantt)
  Bg, Grid, Series0, Series1, Series2, Series3, Series4, Series5, Series6, Series7, Series8, Series9, Series10,
  Series11, SeriesText, TaskFill, TaskStroke, TaskText, DoneFill, DoneStroke, ActiveFill, ActiveStroke, CritFill,
  CritStroke, SectionFill0, SectionFill1, Today,
  // mindmap, timeline, journey, gitGraph: the categorical colours as light fills (text on them in NodeText)
  Tint0, Tint1, Tint2, Tint3, Tint4, Tint5, Tint6, Tint7, Tint8, Tint9, Tint10, Tint11, RoleCount
};
struct Palette {
  D2D1_COLOR_F c[RoleCount];
};
Palette ThemePalette(const Theme& t);

// Parses and lays out the fence content (UTF-8), text measured with dw at fontSize DIPs. nullptr and *error set when
// it cannot be drawn: "不支持的 Mermaid 图类型: X", "Mermaid 语法错误: 行 N: ...", "图太大 ...".
std::shared_ptr<Diagram> Build(const std::string& utf8, float fontSize, IDWriteFactory* dw, std::wstring* error);
D2D1_SIZE_F Size(const Diagram&);  // DIPs at scale 1 (may be wider than the column: the caller scales down)
// Draws with the diagram's top-left corner at origin (DIPs of rt), scaled by scale.
void Draw(const Diagram&, ID2D1RenderTarget* rt, D2D1_POINT_2F origin, float scale, const Palette& pal);
// Test helpers: the geometry as text (node boxes, layers, edge points, clusters / messages, notes, frames), and a
// layout check (overlapping nodes or texts, edges through nodes, members outside their subgraph box): "ok" or problems.
std::wstring Dump(const Diagram&);
std::wstring Check(const Diagram&);

bool IsMermaidInfo(std::string_view info);      // a code fence info string naming mermaid ("mermaid", "Mermaid {...}")
bool IsMermaidPath(const std::wstring& path);   // .mmd / .mermaid files: previewed as one diagram
std::string AsMarkdown(const std::string& text);  // such a file's text as a Markdown document of one mermaid fence

// A ```mermaid fence in the Markdown preview. Builds are cached (text + font size) and run on a worker thread when
// they take more than a few ms (a placeholder meanwhile; the host is invalidated when done: then Stale() is true and
// the host lays out again). Diagrams wider than the column are scaled down to fit, never up. When the diagram cannot
// be drawn, the source is shown as a code block with a muted note under it.
class Block {
 public:
  Block();
  ~Block();
  // The block's height for a column of width w (DIPs). bodyFs / codeFs: the preview's font sizes; s: its zoom scale.
  float Layout(const std::wstring& code, float w, float bodyFs, float codeFs, float s, HWND host);
  void Paint(Canvas& c, float x, float y, float w) const;
  bool Stale() const;  // a build finished after the last Layout
  bool Drawn() const;  // built and drawn as a diagram (not pending, not an error)
  bool Pending() const;  // a build is running (or finished after the last Layout)
  std::shared_ptr<Diagram> Shown() const;  // the diagram when Drawn(), else null (the zoom viewer draws it at any scale)
  std::wstring Error() const;  // why it cannot be drawn ("" when it can, or while pending)
  std::wstring Describe() const;  // state for tests: "ok WxH scale" | "pending" | "error <message>"
  struct Entry;  // a cached build

 private:
  std::shared_ptr<Entry> e_;
  bool pendingAtLayout_ = false;
  float h_ = 0, scale_ = 1, s_ = 1, pad_ = 0;
  ComPtr<IDWriteTextLayout> code_, note_;  // error: the source and the note
  ComPtr<IDWriteTextLayout> wait_;         // pending: "正在绘制图表…"
};

// ---- export: a diagram as an image for documents, slides and chats (mermaid_export.cpp)
// Built again from its source at a fixed font size (the same image whatever the preview's zoom), drawn offscreen at
// kExportScale pixels per DIP (crisp on high-DPI screens and in print) with the light colours on white (what
// documents, slides and chats are; dark: the dark theme's). Too large: the scale is lowered to fit 16384 pixels a
// side and 48 M pixels, and below 0.5 it fails ("图太大…").
constexpr float kExportScale = 2;
enum ExportAction { ExCopyImage = 1, ExSavePng, ExSaveSvg, ExCopySource };
// Runs an action on a diagram's source: the clipboard (CF_DIB + "PNG"; text for the source) or a file (path empty: a
// save dialog in dir, the name from the diagram's title, else nameHint). Returns the message to show ("" when the
// dialog was cancelled); *ok tells success. In tests (`mermaid testclip 1`, `view markdown testclip 1`) nothing goes
// to the real clipboard: `mermaid clip` describes what would have.
std::wstring Export(int action, const std::wstring& code, const std::wstring& nameHint, const std::wstring& dir, HWND owner,
                    const std::wstring& path = L"", float scale = kExportScale, bool* ok = nullptr, bool dark = false);
// The four actions as menu items (ids firstId .. firstId + 3, in ExportAction order).
void AppendExportItems(HMENU m, UINT firstId);
// A standalone SVG of the diagram (shapes, lines and text; the text in the UI font).
std::string Svg(const Diagram& d, bool dark);
// A diagram's source as image bytes for documents (mdhtml.h): PNG (light, at scale pixels per DIP; w / h: its size
// in CSS px) or SVG. false and *err set when it cannot be drawn.
bool ImagePng(const std::string& utf8, float scale, std::string& png, float& w, float& h, std::wstring* err);
bool ImageSvg(const std::string& utf8, std::string& svg, float& w, float& h, std::wstring* err);
// Tests: on, copies never reach the clipboard; TestClipboard() describes the last one (formats, size, pixels).
void SetTestClipboard(bool on);
std::wstring TestClipboard();

// Remote op (tests): mermaid dump <file> | check <file> | fuzz <file> [iterations] [seed] | blocks | state |
// export <file> <out.png|.svg> [scale] [dark] | copyimage <file> [scale] [dark] | testclip 1|0 | clip.
// A .md file's first mermaid fence is used; other files are taken whole.
std::wstring Remote(const std::wstring& arg);
}  // namespace mermaid
