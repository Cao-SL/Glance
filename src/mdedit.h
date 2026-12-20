// Writing helpers for Markdown documents in the text editor (lang id "markdown" only; elsewhere the keys keep their
// meaning): emphasis / code / link toggles, GFM table formatting and Tab between cells, list and quote continuation
// on Enter, pasting a clipboard image as a PNG next to the document, and a word count in the status bar.
// Every edit is one undo step.
#pragma once
#include "base.h"

class EditorGroup;
struct Doc;
struct StatusItem;

namespace mdedit {
bool IsMarkdown(const Doc* d);  // a Markdown text document (not binary, not a preview)
// The commands (Markdown: 加粗 Ctrl+B, 斜体 Ctrl+I, 删除线 Alt+S, 行内代码 Ctrl+E, 插入链接 Alt+L, 格式化表格,
// 格式化所有表格, 粘贴图片). Registered before the global bindings they share keys with (Ctrl+B: the sidebar), so
// they win while a Markdown editor has the focus (or the palette runs them).
void RegisterCommands();
// Keys in the Scintilla view (its subclass, before Scintilla): Enter (lists / quotes), Tab / Shift+Tab (table
// cells), Ctrl+V / Shift+Insert (an image-only clipboard). True when handled; the key's WM_CHAR is then eaten.
bool KeyDown(EditorGroup& g, UINT vk, unsigned mods);
bool EatChar(WPARAM ch);  // the WM_CHAR that follows a handled key: true = swallow it
// The editor's context menu: Markdown items (ids firstId..firstId+15), and running one. Paste (any menu) goes
// through PasteImageIfAny first.
void AppendMenu(HMENU m, EditorGroup& g, UINT firstId);
bool MenuCommand(EditorGroup& g, UINT id, UINT firstId);
bool PasteImageIfAny(EditorGroup& g);  // the clipboard holds only an image (or image files): pasted as one
// Format Document found no formatter for a Markdown file: its tables are aligned instead. False when d is not the
// Markdown document of the active editor or has no table (the caller then says why it did nothing).
bool FormatTablesInstead(Doc* d);
// The word count ("N 字", details in the tip) of a Markdown text document, or of its selection.
void AddStatusItems(std::vector<StatusItem>& R, EditorGroup* g, Doc* d);
// Test hook (remote "view editor md <op> [arg]")
wstring Remote(EditorGroup& g, const wstring& arg);
// Columns a code point takes in a monospaced font: 2 for East Asian wide / full-width, 0 for combining marks
// and zero-width characters, else 1 (table alignment; 按字符对齐 in texttools.cpp).
int CharCols(uint32_t cp);
}  // namespace mdedit
