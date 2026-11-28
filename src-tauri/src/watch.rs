//! Watches the workspace so external changes (git checkout, builds, other editors) show up live.
use crate::util::slash;
use notify::{EventKind, RecommendedWatcher, RecursiveMode, Watcher};
use serde::Serialize;
use std::collections::BTreeSet;
use std::path::Path;
use std::sync::{mpsc, Mutex};
use std::time::{Duration, Instant};
use tauri::{AppHandle, Emitter, State};

#[derive(Default)]
pub struct WatchState(Mutex<Option<RecommendedWatcher>>);

#[derive(Serialize, Clone)]
struct FsChange {
    paths: Vec<String>,
    git: bool,
    overflow: bool,
}

const MAX_PATHS: usize = 400;

#[tauri::command]
pub fn watch_root(app: AppHandle, state: State<'_, WatchState>, path: String) -> Result<(), String> {
    let (tx, rx) = mpsc::channel::<notify::Result<notify::Event>>();
    let mut watcher = notify::recommended_watcher(tx).map_err(|e| e.to_string())?;
    watcher
        .watch(Path::new(&path), RecursiveMode::Recursive)
        .map_err(|e| e.to_string())?;
    // Replacing the old watcher drops its sender, which ends the old debounce thread.
    *state.0.lock().unwrap() = Some(watcher);

    std::thread::spawn(move || {
        while let Ok(first) = rx.recv() {
            let mut paths = BTreeSet::new();
            let mut git = false;
            let mut overflow = false;
            let mut take = |res: notify::Result<notify::Event>| {
                let Ok(ev) = res else { return };
                if matches!(ev.kind, EventKind::Access(_)) {
                    return;
                }
                for p in ev.paths {
                    let s = slash(&p);
                    if let Some(idx) = s.find("/.git/") {
                        let inner = &s[idx + 6..];
                        if inner == "HEAD" || inner == "index" || inner.starts_with("refs/") || inner == "MERGE_HEAD" {
                            git = true;
                        }
                        continue;
                    }
                    if s.ends_with("/.git") {
                        continue;
                    }
                    if paths.len() >= MAX_PATHS {
                        overflow = true;
                    } else {
                        paths.insert(s);
                    }
                }
            };
            take(first);
            let deadline = Instant::now() + Duration::from_millis(150);
            loop {
                let left = deadline.saturating_duration_since(Instant::now());
                match rx.recv_timeout(left) {
                    Ok(ev) => take(ev),
                    Err(_) => break,
                }
            }
            if paths.is_empty() && !git && !overflow {
                continue;
            }
            let _ = app.emit(
                "fs-change",
                FsChange { paths: paths.into_iter().collect(), git, overflow },
            );
        }
    });
    Ok(())
}
