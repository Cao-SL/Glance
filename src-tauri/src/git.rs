//! Git integration via the system `git` CLI (porcelain output), so the user's
//! credentials, hooks and config all apply exactly as on the command line.
use crate::files::decode;
use crate::util::{blocking, hidden_command};
use serde::Serialize;
use std::io::Write;
use std::process::Stdio;

fn git_raw(cwd: &str, args: &[&str], stdin: Option<&str>) -> Result<Vec<u8>, String> {
    let mut cmd = hidden_command("git");
    cmd.current_dir(cwd)
        .args(["-c", "core.quotepath=false", "-c", "color.ui=false"])
        .args(args)
        .env("GIT_TERMINAL_PROMPT", "0")
        .env("GIT_OPTIONAL_LOCKS", "0")
        .env("LC_ALL", "C.UTF-8")
        .stdin(if stdin.is_some() { Stdio::piped() } else { Stdio::null() })
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    let mut child = cmd.spawn().map_err(|e| format!("无法运行 git：{}（是否已安装 Git？）", e))?;
    if let (Some(input), Some(mut pipe)) = (stdin, child.stdin.take()) {
        pipe.write_all(input.as_bytes()).map_err(|e| e.to_string())?;
    }
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    if out.status.success() {
        Ok(out.stdout)
    } else {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        let msg = if err.is_empty() { String::from_utf8_lossy(&out.stdout).trim().to_string() } else { err };
        Err(msg)
    }
}

fn git(cwd: &str, args: &[&str]) -> Result<String, String> {
    git_raw(cwd, args, None).map(|b| String::from_utf8_lossy(&b).into_owned())
}

#[derive(Serialize, Default)]
pub struct StatusFile {
    path: String,
    orig_path: Option<String>,
    /// Index (staged) status letter: M A D R C U or '.'
    x: String,
    /// Worktree status letter: M D U ? or '.'
    y: String,
}

#[derive(Serialize, Default)]
pub struct GitStatus {
    is_repo: bool,
    root: String,
    branch: String,
    detached: bool,
    upstream: Option<String>,
    ahead: i64,
    behind: i64,
    files: Vec<StatusFile>,
}

#[tauri::command]
pub async fn git_status(cwd: String) -> Result<GitStatus, String> {
    blocking(move || {
        let root = match git(&cwd, &["rev-parse", "--show-toplevel"]) {
            Ok(r) => r.trim().to_string(),
            Err(_) => return Ok(GitStatus::default()),
        };
        let raw = git_raw(&root, &["status", "--porcelain=v2", "--branch", "-z", "--untracked-files=all"], None)?;
        let text = String::from_utf8_lossy(&raw);
        let mut st = GitStatus { is_repo: true, root, ..Default::default() };
        let mut it = text.split('\0').filter(|s| !s.is_empty());
        while let Some(rec) = it.next() {
            if let Some(h) = rec.strip_prefix("# ") {
                if let Some(v) = h.strip_prefix("branch.head ") {
                    st.detached = v == "(detached)";
                    st.branch = v.to_string();
                } else if let Some(v) = h.strip_prefix("branch.oid ") {
                    if st.detached || st.branch.is_empty() {
                        st.branch = v.chars().take(8).collect();
                    }
                } else if let Some(v) = h.strip_prefix("branch.upstream ") {
                    st.upstream = Some(v.to_string());
                } else if let Some(v) = h.strip_prefix("branch.ab ") {
                    let mut p = v.split(' ');
                    st.ahead = p.next().and_then(|s| s.trim_start_matches('+').parse().ok()).unwrap_or(0);
                    st.behind = p.next().and_then(|s| s.trim_start_matches('-').parse().ok()).unwrap_or(0);
                }
                continue;
            }
            let kind = rec.as_bytes()[0];
            match kind {
                b'1' | b'2' | b'u' => {
                    let fields_n = match kind { b'1' => 8, b'2' => 9, _ => 10 };
                    let parts: Vec<&str> = rec.splitn(fields_n + 1, ' ').collect();
                    if parts.len() <= fields_n {
                        continue;
                    }
                    let xy = parts[1].as_bytes();
                    let mut f = StatusFile {
                        x: (xy[0] as char).to_string(),
                        y: (xy[1] as char).to_string(),
                        path: parts[fields_n].to_string(),
                        orig_path: None,
                    };
                    if kind == b'2' {
                        f.orig_path = it.next().map(str::to_string);
                    }
                    if kind == b'u' {
                        f.x = "U".into();
                        f.y = "U".into();
                    }
                    st.files.push(f);
                }
                b'?' => st.files.push(StatusFile {
                    path: rec[2..].to_string(),
                    x: ".".into(),
                    y: "?".into(),
                    orig_path: None,
                }),
                _ => {}
            }
        }
        Ok(st)
    })
    .await
}

/// File content at a revision. `rev` = "HEAD", "" (index) or a commit hash. Missing → empty.
#[tauri::command]
pub async fn git_show(root: String, path: String, rev: String) -> Result<String, String> {
    blocking(move || {
        let spec = format!("{}:{}", rev, path);
        match git_raw(&root, &["show", &spec], None) {
            Ok(bytes) => Ok(decode(&bytes, None).0),
            Err(_) => Ok(String::new()),
        }
    })
    .await
}

fn with_paths<'a>(base: &[&'a str], paths: &'a [String]) -> Vec<&'a str> {
    let mut v: Vec<&str> = base.to_vec();
    v.push("--");
    v.extend(paths.iter().map(String::as_str));
    v
}

#[tauri::command]
pub async fn git_stage(root: String, paths: Vec<String>) -> Result<(), String> {
    blocking(move || git(&root, &with_paths(&["add", "-A"], &paths)).map(|_| ())).await
}

#[tauri::command]
pub async fn git_unstage(root: String, paths: Vec<String>) -> Result<(), String> {
    blocking(move || {
        git(&root, &with_paths(&["restore", "--staged"], &paths))
            // A repo without any commit has no HEAD to restore from.
            .or_else(|_| git(&root, &with_paths(&["rm", "--cached", "-r", "-q"], &paths)))
            .map(|_| ())
    })
    .await
}

/// Reverts tracked files to the index; untracked files go to the recycle bin.
#[tauri::command]
pub async fn git_discard(root: String, tracked: Vec<String>, untracked: Vec<String>) -> Result<(), String> {
    blocking(move || {
        if !tracked.is_empty() {
            git(&root, &with_paths(&["restore", "--worktree"], &tracked))?;
        }
        if !untracked.is_empty() {
            let abs: Vec<std::path::PathBuf> =
                untracked.iter().map(|p| std::path::Path::new(&root).join(p)).collect();
            trash::delete_all(&abs).map_err(|e| e.to_string())?;
        }
        Ok(())
    })
    .await
}

#[tauri::command]
pub async fn git_commit(root: String, message: String, amend: bool, all: bool) -> Result<String, String> {
    blocking(move || {
        let mut args = vec!["commit", "-F", "-"];
        if amend {
            args.push("--amend");
        }
        if all {
            args.push("-a");
        }
        git_raw(&root, &args, Some(&message)).map(|b| String::from_utf8_lossy(&b).into_owned())
    })
    .await
}

#[derive(Serialize)]
pub struct Commit {
    hash: String,
    short: String,
    author: String,
    email: String,
    time: i64,
    subject: String,
    refs: String,
}

#[tauri::command]
pub async fn git_log(root: String, limit: u32, path: Option<String>) -> Result<Vec<Commit>, String> {
    blocking(move || {
        let n = format!("-n{}", limit);
        let mut args = vec!["log", &n, "--pretty=format:%H%x1f%h%x1f%an%x1f%ae%x1f%at%x1f%s%x1f%D%x1e"];
        if let Some(p) = path.as_deref() {
            args.push("--follow");
            args.push("--");
            args.push(p);
        }
        let out = match git(&root, &args) {
            Ok(o) => o,
            Err(e) if e.contains("does not have any commits") => return Ok(vec![]),
            Err(e) => return Err(e),
        };
        Ok(out
            .split('\x1e')
            .filter_map(|rec| {
                let f: Vec<&str> = rec.trim_start_matches('\n').split('\x1f').collect();
                if f.len() < 7 {
                    return None;
                }
                Some(Commit {
                    hash: f[0].into(),
                    short: f[1].into(),
                    author: f[2].into(),
                    email: f[3].into(),
                    time: f[4].parse().unwrap_or(0),
                    subject: f[5].into(),
                    refs: f[6].into(),
                })
            })
            .collect())
    })
    .await
}

#[derive(Serialize)]
pub struct CommitFile {
    status: String,
    path: String,
    orig_path: Option<String>,
}

#[tauri::command]
pub async fn git_commit_files(root: String, hash: String) -> Result<Vec<CommitFile>, String> {
    blocking(move || {
        let out = git(&root, &["show", "--name-status", "--format=", "-z", "-M", &hash])?;
        let mut it = out.split('\0').filter(|s| !s.is_empty());
        let mut v = Vec::new();
        while let Some(status) = it.next() {
            let status = status.trim().to_string();
            if status.starts_with('R') || status.starts_with('C') {
                let orig = it.next().map(str::to_string);
                let path = it.next().unwrap_or_default().to_string();
                v.push(CommitFile { status: status[..1].into(), path, orig_path: orig });
            } else {
                let path = it.next().unwrap_or_default().to_string();
                v.push(CommitFile { status, path, orig_path: None });
            }
        }
        Ok(v)
    })
    .await
}

#[derive(Serialize)]
pub struct Branch {
    name: String,
    current: bool,
    remote: bool,
}

#[tauri::command]
pub async fn git_branches(root: String) -> Result<Vec<Branch>, String> {
    blocking(move || {
        let out = git(
            &root,
            &["for-each-ref", "--sort=-committerdate", "--format=%(HEAD)%1f%(refname)", "refs/heads", "refs/remotes"],
        )?;
        Ok(out
            .lines()
            .filter_map(|l| {
                let (head, refname) = l.split_once('\x1f')?;
                if refname.ends_with("/HEAD") {
                    return None;
                }
                let (name, remote) = if let Some(n) = refname.strip_prefix("refs/heads/") {
                    (n, false)
                } else {
                    (refname.strip_prefix("refs/remotes/")?, true)
                };
                Some(Branch { name: name.into(), current: head == "*", remote })
            })
            .collect())
    })
    .await
}

#[tauri::command]
pub async fn git_checkout(root: String, branch: String, remote: bool) -> Result<(), String> {
    blocking(move || {
        if remote {
            // origin/feature → local tracking branch "feature"
            let local = branch.split_once('/').map(|(_, b)| b).unwrap_or(&branch).to_string();
            git(&root, &["switch", "--track", "-c", &local, &branch])
                .or_else(|_| git(&root, &["switch", &local]))
                .map(|_| ())
        } else {
            git(&root, &["switch", &branch]).map(|_| ())
        }
    })
    .await
}

#[tauri::command]
pub async fn git_create_branch(root: String, name: String) -> Result<(), String> {
    blocking(move || git(&root, &["switch", "-c", &name]).map(|_| ())).await
}

#[tauri::command]
pub async fn git_init(cwd: String) -> Result<(), String> {
    blocking(move || git(&cwd, &["init"]).map(|_| ())).await
}

/// pull / push / fetch. Returns combined output for display.
#[tauri::command]
pub async fn git_remote_op(root: String, op: String) -> Result<String, String> {
    blocking(move || {
        let args: &[&str] = match op.as_str() {
            "pull" => &["pull", "--ff-only"],
            "push" => &["push"],
            "fetch" => &["fetch", "--all", "--prune"],
            _ => return Err("unknown op".into()),
        };
        let res = git(&root, args);
        if op == "push" {
            if let Err(e) = &res {
                if e.contains("has no upstream branch") {
                    let branch = git(&root, &["rev-parse", "--abbrev-ref", "HEAD"])?;
                    return git(&root, &["push", "-u", "origin", branch.trim()]);
                }
            }
        }
        res
    })
    .await
}
