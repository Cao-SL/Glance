// File tree side view (lazy directory loading, git decorations, file operations).
#pragma once
#include "pane.h"

class ExplorerView : public Pane {
 public:
  ExplorerView();
  ~ExplorerView();
  void SetRoot(const wstring& root);
  void Reveal(const wstring& path, bool select = true);  // expands ancestors
  void OnFsChanged(const std::vector<wstring>& paths);
  void Refresh();
  void CollapseAll();
  void NewEntry(bool folder);
  void SetActiveFile(const wstring& path);

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override { Invalidate(); }

 private:
  struct Node {
    wstring name, path;
    bool dir = false, expanded = false, loaded = false;
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> kids;
  };
  std::unique_ptr<Node> root_;
  std::vector<Node*> rows_;
  int hover_ = -1, sel_ = -1, hoverAction_ = -1;
  float scroll_ = 0;
  ScrollBar vbar_;
  wstring active_;
  std::vector<wstring> recent_;
  int hoverRecent_ = -1;

  float RowH() const { return 22; }
  float ListTop() const { return 35; }
  void Load(Node* n);
  void Reload(Node* n);
  void Flatten();
  void FlattenInto(Node* n, int depth);
  int DepthOf(Node* n) const;
  int HitRow(float y) const;
  int HitAction(float x, float y) const;
  void Activate(int row, bool pin);
  void Toggle(Node* n);
  void EnsureVisible(int row);
  void ContextMenu(int row);
  void Rename(Node* n);
  void Delete(Node* n);
  Node* Find(const wstring& path, bool load);
  Node* TargetDir();
};
