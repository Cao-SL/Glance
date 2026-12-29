# Submodules (one checked out and changed, one not) and worktrees.
Make-Workspaces modules
Start-Glance modules "[layout]`nside=2"

Check 'both repositories in the list' {
  Wait 'view scm state' 'repo g\d+ libs\\one (.|\n)*lib\.c(.|\n)* commit '
  G 'view scm submodules'
}
Check 'check out the other submodule' {
  Do-It 'view scm submodule init libs/two'
  $r = Wait 'view scm submodules' 'libs/two \| init=1 .*\| clean'
  $r
  Show (Read-Text 'modules\libs\two\lib.c')
}
Check 'worktrees' {
  G 'worktree list'
  G "worktree addnew extra|$(Path 'modules-extra')"
  Wait 'worktree status' '^(started|busy)$' -not
  Ask 'worktree status' 7   # (open it in a new window?)
  G 'worktree list'
  (Git modules branch, '--format=%(refname:short) %(objectname:short)')
  if (Test-Path (Path 'modules-extra\app.c')) { 'the files are there' } else { 'NO FILES' }
}
Check 'open the other worktree here' {
  G "worktree open $(Path 'modules-side')"
  $r = Wait 'state' '(?m)^root=.*modules-side\r?\n(.|\n)*^git=side'
  $r -split "`n" | Where-Object { $_ -match '^(root|git|TIMEOUT)' }
}
Check 'ends' { Stop-Glance }
