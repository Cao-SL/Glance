// The editor's actions that compare with the version in git's index (stage, revert, go to a change) while that version
// is being read: see EditorGroup::GitBaseReady.
#include "editor.h"
#include "scm.h"
#include "settings.h"
#include "workbench.h"

// Why a document has no index version
static wstring NoGitBase(const Doc* d) {
  if (!settings::GetBool(L"scm", L"diffDecorations", true))
    return L"设置里关闭了“在编辑器边栏标出未提交的更改”，没有可比较的 Git 版本。";
  auto st = git::RepoFor(d->path);
  if (d->path.empty() || !st->repo) return L"此文件不在 Git 仓库中，没有可比较的版本。";
  for (auto& c : st->changes)
    if (c.Conflict() && IEq(c.path, d->path)) return L"此文件有未解决的合并冲突，请先解决冲突。";
  return L"此文件未被 Git 跟踪，没有可比较的版本。";
}

bool EditorGroup::GitBaseReady(GitAct a) {
  Doc* d = attached_;
  if (!d) return false;
  if (d->gitBaseState == 0) RefreshGitBase(d);
  if (d->gitBaseState == 2) return true;
  if (d->gitBaseState == 3 || d->path.empty() || d->binary) {
    g_wb->Notify(NoGitBase(d));
    return false;
  }
  // being read (0: git's state of the folder is, the file's version after it)
  gitWait_ = {a, g_wb->Share(d), d->version, sci(SCI_GETANCHOR), sci(SCI_GETCURRENTPOS), false};
  SetTimer(hwnd, 9 /* TIMER_GITWAIT */, 400, nullptr);  // (mostly it is there before anything needs to be said)
  return false;
}

void EditorGroup::GitBaseArrived(Doc* d) {
  if (gitWait_.act == GitAct::None) return;
  DocPtr doc = gitWait_.doc.lock();
  if (doc && doc.get() != d) return;
  auto w = std::exchange(gitWait_, {});
  KillTimer(hwnd, 9 /* TIMER_GITWAIT */);
  if (!doc) return;
  if (w.told) g_wb->Notify(L"");
  if (attached_ != d || Current() != d || d->version != w.version)
    return g_wb->Notify(L"“" + d->title + L"”在读取 Git 版本时已更改或已切换到其他文件，未执行任何操作，请重试。", 1);
  // where it was asked for: the caret may have moved on
  const sptr_t anchor = sci(SCI_GETANCHOR), caret = sci(SCI_GETCURRENTPOS);
  const bool moved = anchor != w.anchor || caret != w.caret;
  if (moved) sci(SCI_SETSELECTION, w.caret, w.anchor);
  RunGitAct(w.act);
  if (moved && (w.act == GitAct::StageLines || w.act == GitAct::StageChange)) sci(SCI_SETSELECTION, caret, anchor);
}

void EditorGroup::RunGitAct(GitAct a) {
  switch (a) {
    case GitAct::None: break;
    case GitAct::StageLines: return StageChangeLines(false);
    case GitAct::StageChange: return StageChangeLines(true);
    case GitAct::RevertLines: return RevertChangeLines();
    case GitAct::RevertChange: return RevertChange();
    case GitAct::NextChange: return GoToChange(1);
    case GitAct::PrevChange: return GoToChange(-1);
  }
}
