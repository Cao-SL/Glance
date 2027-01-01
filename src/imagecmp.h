// Two versions of an image compared in one tab (DocKind::ImageCmp): side by side, one over the other with a divider to
// drag, or the pixels that differ marked. Zoom and position are shared by both sides.
//
// The one way in is imgcmp::Open: two readers of a file's bytes, run on a worker, with labels and a key. The tab reads
// again when it is shown, when a file it watches changes and (git) when the repository changes; the bytes, the decoded
// pixels and the bitmaps are only kept while a view shows them.
#pragma once
#include "doc.h"
#include "pane.h"

struct StatusItem;
class EditorGroup;

namespace imgcmp {
struct Side {
  enum State { Data, Absent, Failed } state = Absent;  // Absent: the file is not in this version (added / deleted)
  string bytes;                                        // Data: the file as it is, byte for byte
  wstring note;                                        // Failed: why, as shown in the side's place
};
using Reader = std::function<Side()>;  // runs on a worker: file and git I/O only, no UI state

struct Spec {
  wstring title;                  // of the tab
  wstring leftLabel, rightLabel;  // which version each side is
  wstring key;                    // identifies the comparison: opening it again shows the same tab
  std::vector<wstring> watch;     // files on disk a side is read from: read again when one changes
  bool git = false;               // a side comes from git: read again when the repository's state changes
  Reader left, right;
  // Called on the UI thread before each further reading (labels and readers can change with git's state: a rename
  // staged, a conflict solved; or the bytes are another document's text). False: as it was.
  std::function<bool(Spec&)> renew;
  bool focus = false, preview = true;
};

bool Comparable(const wstring& path);  // by its name: a raster image or an SVG
DocPtr Open(Spec s);
wstring Key(const Doc* d);  // Spec::key of its tab ("": not one)
void Refresh(const wstring* path);  // a file changed (null: the state of a repository did): Workbench::RefreshCompares

// Readers. A Git LFS pointer is replaced by the object it stands for when that is in the local store.
Reader FileReader(const wstring& path);                      // the file on disk, also on a network path
Reader GitReader(const wstring& top, const wstring& object);  // "HEAD:a/b.png", ":a/b.png" (the index), "<commit>^:a/b.png"
Reader BytesReader(string bytes);
Reader NoReader();  // a side that is not there

// The comparisons Glance opens. False: not an image (or nothing known about it), the caller goes on.
bool OpenGitChange(const wstring& path, bool staged);  // index ↔ working tree, HEAD ↔ index; a conflict: ours ↔ theirs
bool OpenCommitFile(const wstring& top, const wstring& hash, const wstring& abbrev, const wstring& name, const wstring& orig,
                    bool focus);  // what a commit did to a file (against its first parent)
DocPtr OpenFiles(const wstring& left, const wstring& right, const wstring& leftLabel, const wstring& rightLabel,
                 const wstring& title);  // "": an empty side

struct State;  // of a tab (Doc::imgCmp)
class View;
View* Create(EditorGroup* g);  // the group's view, made when the first comparison is shown

class View : public Pane {
 public:
  virtual void SetDoc(DocPtr d) = 0;  // null: lets go of the pixels
  virtual Doc* Current() const = 0;
  virtual void StatusItems(std::vector<StatusItem>& R) = 0;
  virtual wstring Remote(const wstring& op, const wstring& arg) = 0;  // test hooks "imgcmp.*"
};

void AddCommands();
// Zoom and outcome of the comparison shown; for an SVG's text comparison: a switch to the pictures
void AddStatusItems(std::vector<StatusItem>& R, EditorGroup* g, Doc* d);
}  // namespace imgcmp
