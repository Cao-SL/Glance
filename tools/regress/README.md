# Release regression suite

Drives a `glance.exe` through its remote commands (`WM_COPYDATA`) and compares what it answers with
`expected\<group>.txt`. Needs PowerShell 7, git and a screen of at least 1280 x 820; nothing is downloaded.

    pwsh tools\regress\run.ps1 -exe dist\glance.exe             # everything
    pwsh tools\regress\run.ps1 -exe dist\glance.exe -only search,docs
    pwsh tools\regress\run.ps1 -exe build\Release\glance.exe -accept

Exit code: 0 all passed, 1 something differs (`-` expected, `+` now), 2 cannot run.

**Test a build made in an empty folder.** Object files older than a header they include give answers that belong to no
source, and crashes. This happened to the 0.7.0 release: ninja had recorded no header dependencies for 139 of the 198
files in `build\Release`, and comparing with a branch crashed.

| option | |
|---|---|
| `-only <group>,...` | these groups |
| `-accept` | writes the output as the new expected output. Read `git diff tools\regress\expected` before committing it: a wrong answer is a bug to fix, not something to accept |
| `-slow <n>` | factor for every timeout (default 2), for a very busy machine |
| `-jobs 1..3` | groups at a time (default 3) |
| `-visible` | the windows appear on the screen; with `-jobs 1`, to look on |
| `-keep` | leaves the run's folder (the next run removes it) |
| `-expected <dir>` | compare with another folder |

About a minute on a machine that is not busy, two or more beside builds. When Windows runs out of memory for new
processes, git cannot start and checks fail that have nothing wrong: run again with the builds finished.

`$env:REGRESS_TIMES = 1` also prints how long each check took.

## How it works

Each group has an instance of its own: a copy of the exe with its own settings, session and backups in
`build\regress\run\<pid>\<group>`, on a desktop of its own, so no window appears, no focus is taken and the user's own
Glance is not touched. The clipboard is not used. The folder is removed at the end; what an interrupted run left behind
is closed and removed by the next one. States are waited for through the test hooks, there are no fixed sleeps.

`make-workspaces.ps1` builds the git workspaces with `git fast-import`, fixed authors and dates and a git configuration
of its own, so commit hashes never change. On its own it writes them to `build\regress\ws`, to try things by hand
(`-out <dir>`, `-only merge,changes,history,modules,gitdetails`).

## Groups

| group | what it checks |
|---|---|
| conflict | a merge in progress: two conflicts, accept / undo / redo, blame beside them, continuing the merge |
| changes | the list of changes as tree and list, diffs, find in a diff, staging / unstaging / discarding files, change blocks and lines, CRLF and GBK, commit |
| diffopts | what the diff view makes of a big file with 1500 separate edits; white space ignored: what is shown, staging / unstaging / discarding compared in bytes; word wrap: clicks, selection, find, scrolling, zoom and DPI; both remembered |
| review | the change review: binary and large files changed / added / deleted and reverted to the byte (CRLF, a folder without git, text that becomes binary), after a restart, an index of an older version, checkpoints (new, choose, diff and revert against one, delete, the oldest goes), files over the limit |
| history | commit graph, all branches, a commit's files as tree and list, commit menu, branch comparison, stashes |
| gitdetails | renamed files in the index, the working tree and commits; staging and reverting while the file's version in the index is read; lines ended by a lone CR in markers, blame and staging |
| notes | F7 on to the next file and back, review notes in a diff and in the editor, their lines after a change, Markdown, the list, sending once, a restart; viewed marks in a branch comparison; what a screen reader is told |
| commitsearch | search of the commits by message, author, path, code, hash and date, words and regular expressions, refused input, stopping; results opened as in the history; the commit that brought in the selected code |
| images | two versions of an image: working tree, index, commits, a branch, a conflict, two files; added, deleted, renamed, damaged ones, a Git LFS pointer, SVG; which pixels differ, modes and zoom, following the file. The images are made by the script |
| modules | submodules (check out), worktrees (add, open) |
| search | search and replace across files, bytes compared in UTF-8, BOM, UTF-16 LE / BE, GBK and mixed line ends; find, fold, split |
| update | the answer about the latest release, the daily look, a download that is wrong, cancelled or changed afterwards; the real installer replacing the exe while two windows are open, and both coming back. Asks a server it runs itself; the registry entries are under a key of their own, removed at the end |
| session | file tree, quick open, terminal, unsaved text after a shutdown and after a crash, the question on closing |
| terminal | bells, notifications and ended tasks (marks, flashing, what is no message), find in the scrollback and the screen while output goes on, the mouse for programs (needs node), marked links (OSC 8) and what they open |
| docs | outline, Markdown preview, mathematics, links, every kind of Mermaid diagram, SVG, Markdown to HTML and back |
| data | CSV and JSONL tables, hexadecimal view, a file of about 100 MB (made and deleted by the run) |
| pdf | PDF files: text, Chinese, turned and cropped pages, selection and copying, find, outline, links, zoom, a password, scans, damaged files, a file that changes while it is open, the session. The files are made by `files\pdf\make.js` |
| lang-ts-py, lang-cs-cpp, lang-go-java-rust | parsing, index, definitions, references, implementations, types, hover, completion, and the definition of every name in the samples |
| rename | F2 by meaning in all seven languages: what is written, what is only listed or warned about, what is refused; Lombok, cgo, Rust macros; the references view afterwards |
| rename-files | F2 and the files it writes: encodings and line ends, all or nothing when a file is in the way, several groups, folder links, names that change the meaning, the keyboard |
| memory | work that is refused its memory (`mem fail`): search, replace, references, rename, staging, history say so and leave the files alone, and work again afterwards; the window itself, with unsaved text |

The sources asked about are in `samples\`. Go and Java read the small libraries in `sdk\`. C# reads the installed .NET
reference assemblies, C++ the installed Visual C++ and Windows SDK, Rust the toolchain's `rust-src`: where one is missing
those checks are skipped, and after updating one the wording of a library line can change.

## Adding a check

In `groups\<group>.ps1`: `Check 'name' { ... }`; every line it outputs is compared. The helpers (`G` sends commands,
`Wait` waits for a state, `Ask` answers a dialog) are in `lib.ps1`. Keep out what depends on the machine or on timing:
pixel sizes, durations, row numbers. Then run with `-only <group> -accept` and read the diff.
