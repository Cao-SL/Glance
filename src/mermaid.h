// Native Mermaid diagrams for the Markdown preview: flowchart / graph and sequenceDiagram.
// No script engine: a small parser per diagram type, a layered (Sugiyama-style) layout for flowcharts, a row / column
// layout for sequence diagrams, and Direct2D drawing. Other diagram types and syntax errors are reported, not drawn.
#pragma once
#include "gfx.h"

class Canvas;

namespace mermaid {
struct Diagram;  // parsed + laid out; immutable after Build (built on any thread, drawn on the UI thread)

// Colour roles of the drawing; ThemePalette fills them from the app theme (light / dark).
enum Role : uint8_t {
  NodeFill, NodeStroke, NodeText, EdgeLine, EdgeText, LabelBg, ClusterFill, ClusterStroke, ClusterText, NoteFill,
  NoteStroke, NoteText, ActorFill, ActorStroke, ActorText, Lifeline, FrameStroke, FrameTabFill, FrameText, ActFill,
  ActStroke, NumFill, NumText, RoleCount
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
  std::wstring Describe() const;  // state for tests: "ok WxH scale" | "pending" | "error <message>"
  struct Entry;  // a cached build

 private:
  std::shared_ptr<Entry> e_;
  bool pendingAtLayout_ = false;
  float h_ = 0, scale_ = 1, s_ = 1, pad_ = 0;
  ComPtr<IDWriteTextLayout> code_, note_;  // error: the source and the note
  ComPtr<IDWriteTextLayout> wait_;         // pending: "正在绘制图表…"
};

// Remote op (tests): mermaid dump <file> | check <file> | fuzz <file> [iterations] [seed] | blocks | state.
// A .md file's first mermaid fence is used; other files are taken whole.
std::wstring Remote(const std::wstring& arg);
}  // namespace mermaid
