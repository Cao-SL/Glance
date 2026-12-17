// Find / replace widget shown at the top-right of an editor.
#pragma once
#include "pane.h"

void HideTip();  // chrome.h

struct FindOpts {
  wstring text;
  bool matchCase = false, word = false, regex = false;
};

class FindBar : public Pane {
 public:
  FindBar();
  ~FindBar();
  bool CreateBar(HWND parent);
  void Open(bool replace, const wstring& seed);
  void Close();
  bool IsOpen() const { return open_; }
  bool ReplaceMode() const { return replace_; }
  FindOpts Opts() const;
  wstring ReplaceText() const;
  void SetCount(int cur, int total, bool capped = false);
  void SetCanReplace(bool on);                      // false: find only (no replace toggle), e.g. in a diff
  void SetOptions(bool matchCase, bool word, bool regex);  // as clicking the toggles (test hooks)
  float Height() const { return replace_ ? 66.f : 36.f; }
  float Width() const { return 460.f; }
  bool HasFocusWithin() const;

  std::function<void(int dir)> onFind;      // 0 = incremental (text/options changed), 1 next, -1 previous
  std::function<void(bool all)> onReplace;  // replace current / all
  std::function<void()> onClose;
  std::function<void()> onLayout;  // height changed

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override {
    hover_ = -1;
    HideTip();
    Invalidate();
  }

 private:
  std::unique_ptr<TextInput> find_, repl_;
  bool open_ = false, replace_ = false, canReplace_ = true;
  bool matchCase_ = false, word_ = false, regex_ = false;
  int cur_ = 0, total_ = 0;
  bool capped_ = false;
  int hover_ = -1;
  struct Btn {
    int id;
    float x, y, w, h;
    wchar_t icon;
    const wchar_t* tip;
  };
  std::vector<Btn> btns_;
  void LayoutButtons();
  int HitBtn(float x, float y);
  void Click(int id);
  bool OnKey(UINT vk, unsigned mods, bool inReplace);
};
