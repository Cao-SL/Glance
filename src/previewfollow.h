// The preview beside the editor (侧边预览, Ctrl+K V: a table, Markdown, SVG or Mermaid preview in the other group)
// follows the editor: another previewable document shown there is what the preview's tab shows too, a moment later (so
// that going through tabs quickly does not read every file). A document without a preview leaves it as it is. Locked
// (the button on its tab bar), it stays with its document, and the next Ctrl+K V opens another one that follows.
//
// Following replaces the preview document in its tab: the views and the data of the one before go, only how it was
// looked at is remembered (scroll position, sort, filter, column widths, zoom) for when its document is shown again.
#pragma once
#include "doc.h"

class EditorGroup;

namespace preview {
bool CanShow(const Doc* d);            // has a preview: a table, Markdown, SVG or Mermaid
void OpenBeside(const DocPtr& src);    // the other group's following preview (made when there is none) shows src
void Poke();                           // what a group shows changed: the previews follow shortly
void SetNames(Doc* pv, const Doc* src);  // a preview's title and tooltip (its kind is set)
bool IsSide(const Doc* d);             // a preview made by OpenBeside (following or locked)
bool Locked(const Doc* d);
void SetLocked(EditorGroup* g, Doc* d, bool lock);
wstring LockTip(const Doc* d);         // the button's tooltip
void RegisterCommands();
}  // namespace preview
