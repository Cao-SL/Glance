// Change review side view: the files other programs (command-line tools, scripts) changed since the
// baseline or a checkpoint, with per-file diff, accept and revert, and the checkpoints to compare with.
#pragma once
#include "pane.h"
#include "review.h"

class ReviewView : public Pane {
 public:
  void Update();  // review::Entries() changed
  void AcceptAll();
  void RevertAll();
  void NewCheckpoint();     // asks for a name (optional) and records the state
  void PickCheckpoint();    // the list of checkpoints
  bool Reverting() const { return reverting_; }  // files are being written: the window must not close now
  void DeleteCheckpoint(uint64_t id = review::kCompared);  // asks first
  // A listed file that has no text diff (binary, too large): opens the file instead, an image in the image view, or says
  // that it is gone. False: not such a file.
  bool OpenWithoutDiff(const wstring& path);
  static wstring Line(const review::Entry& e);  // "M name +1 -2", for the remote command `state`
  // test hook "review diff|revert|accept|base <file> | checkpoint | new [name] | list | use <n> | drop <n> | state": <n> is a
  // row of `list` (0 the baseline); base writes the content before the change to <file>.base
  wstring Remote(const wstring& arg);

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override { Invalidate(); }
  HCURSOR CursorAt(float x, float y) override;

 private:
  enum Head { kNone = -1, kNew, kAcceptAll, kRevertAll, kPick, kBack };  // kPick: the line that names the checkpoint
  int hover_ = -1, sel_ = -1;
  int hoverAction_ = -1;  // row action under the mouse (0 open file, 1 revert, 2 accept)
  int hoverHead_ = kNone;
  bool hoverMore_ = false;  // the line about files that are not listed
  bool reverting_ = false;
  float scroll_ = 0;
  ScrollBar vbar_;
  ComPtr<IDWriteTextFormat> wrap_;
  std::unordered_set<wstring> pending_;  // comparing with a checkpoint: the files not accepted yet (lower case)

  float RowH() const { return 22; }
  bool Banner() const { return review::Compared() != 0; }  // what accepting does while a checkpoint is compared with
  float ListTop() const { return Banner() ? 85.f : 61.f; }
  int Rows() const;  // of the list, with the line about unlisted files
  bool Accepted(const review::Entry& e) const;
  int HitRow(float y) const;
  bool HitMore(float y) const;
  int HitAction(float x, float y) const;
  int HitHead(float x, float y) const;
  void ClampScroll();
  void EnsureVisible(int row);
  void OpenDiff(int row);
  void OpenFile(int row);
  void Revert(int row);
  void RevertFiles(const std::vector<wstring>& paths, uint64_t against);
  void Accept(int row);
  void ContextMenu(int row, bool keyboard = false);
};
