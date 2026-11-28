//! Workspace file index and full-text search, built on ripgrep's own crates.
use crate::util::{blocking, slash};
use grep_matcher::Matcher;
use grep_regex::RegexMatcherBuilder;
use grep_searcher::{sinks::UTF8, BinaryDetection, SearcherBuilder};
use ignore::{overrides::OverrideBuilder, WalkBuilder, WalkState};
use serde::Serialize;
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

static SEARCH_GEN: AtomicU64 = AtomicU64::new(0);

fn walker(root: &str, include: &str, exclude: &str) -> Result<WalkBuilder, String> {
    let mut b = WalkBuilder::new(root);
    b.hidden(false)
        .git_ignore(true)
        .git_global(true)
        .git_exclude(true)
        .require_git(false)
        .follow_links(false)
        .threads(std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4).min(8));
    let mut ov = OverrideBuilder::new(root);
    let mut any = false;
    for g in include.split(',').map(str::trim).filter(|s| !s.is_empty()) {
        ov.add(&normalize_glob(g)).map_err(|e| e.to_string())?;
        any = true;
    }
    for g in exclude.split(',').map(str::trim).filter(|s| !s.is_empty()) {
        ov.add(&format!("!{}", normalize_glob(g))).map_err(|e| e.to_string())?;
        any = true;
    }
    if any {
        b.overrides(ov.build().map_err(|e| e.to_string())?);
    }
    b.filter_entry(|e| e.file_name() != ".git");
    Ok(b)
}

/// `src` → `**/src/**`, `*.ts` → `**/*.ts`, so short globs behave like VSCode's.
fn normalize_glob(g: &str) -> String {
    let g = g.trim_start_matches("./");
    if g.contains('/') || g.starts_with("**") {
        g.to_string()
    } else if g.contains('*') || g.contains('.') {
        format!("**/{}", g)
    } else {
        format!("**/{}/**", g)
    }
}

fn rel(root: &Path, p: &Path) -> String {
    slash(p.strip_prefix(root).unwrap_or(p))
}

/// Relative paths of every non-ignored file (for Ctrl+P).
#[tauri::command]
pub async fn list_files(root: String, max: Option<usize>) -> Result<Vec<String>, String> {
    blocking(move || {
        let max = max.unwrap_or(200_000);
        let out = Arc::new(Mutex::new(Vec::with_capacity(4096)));
        let count = Arc::new(AtomicUsize::new(0));
        let root_path = Path::new(&root).to_path_buf();
        walker(&root, "", "")?.build_parallel().run(|| {
            let out = out.clone();
            let count = count.clone();
            let root_path = root_path.clone();
            Box::new(move |res| {
                let Ok(entry) = res else { return WalkState::Continue };
                if entry.file_type().map(|t| t.is_file()).unwrap_or(false) {
                    if count.fetch_add(1, Ordering::Relaxed) >= max {
                        return WalkState::Quit;
                    }
                    out.lock().unwrap().push(rel(&root_path, entry.path()));
                }
                WalkState::Continue
            })
        });
        let mut v = Arc::try_unwrap(out).map(|m| m.into_inner().unwrap()).unwrap_or_default();
        v.sort_unstable();
        Ok(v)
    })
    .await
}

#[derive(Serialize, Clone)]
pub struct LineMatch {
    line: u64,
    text: String,
    /// UTF-16 offsets into `text`, ready for JS string slicing.
    ranges: Vec<(usize, usize)>,
    /// UTF-16 column range of the first hit in the full (untrimmed) line.
    col: (usize, usize),
}

#[derive(Serialize)]
pub struct FileMatches {
    path: String,
    matches: Vec<LineMatch>,
}

#[derive(Serialize)]
pub struct SearchResult {
    files: Vec<FileMatches>,
    total: usize,
    truncated: bool,
    cancelled: bool,
}

fn utf16_len(s: &str) -> usize {
    s.encode_utf16().count()
}

fn floor_char(s: &str, mut i: usize) -> usize {
    while i > 0 && !s.is_char_boundary(i) {
        i -= 1;
    }
    i
}

/// Builds the preview line: trims very long lines to a window around the first hit.
fn make_line(line_no: u64, line: &str, byte_ranges: &[(usize, usize)]) -> LineMatch {
    let line = line.trim_end_matches(['\r', '\n']);
    let (start, end) = if line.len() > 400 {
        let first = byte_ranges.first().map(|r| r.0).unwrap_or(0);
        let s = floor_char(line, first.saturating_sub(60));
        let e = floor_char(line, (s + 320).min(line.len()));
        (s, e)
    } else {
        (0, line.len())
    };
    let text = &line[start..end];
    let ranges = byte_ranges
        .iter()
        .filter(|(s, e)| *s >= start && *e <= end)
        .map(|(s, e)| (utf16_len(&line[start..*s]), utf16_len(&line[start..*e])))
        .collect();
    let prefix = if start > 0 { "…" } else { "" };
    let mut t = String::from(prefix);
    t.push_str(text);
    let shift = utf16_len(prefix);
    let col = byte_ranges
        .first()
        .filter(|(_, e)| *e <= line.len())
        .map(|(s, e)| (utf16_len(&line[..*s]), utf16_len(&line[..*e])))
        .unwrap_or((0, 0));
    LineMatch {
        line: line_no,
        text: t,
        ranges: ranges_shift(ranges, shift),
        col,
    }
}

fn ranges_shift(r: Vec<(usize, usize)>, by: usize) -> Vec<(usize, usize)> {
    r.into_iter().map(|(a, b)| (a + by, b + by)).collect()
}

#[allow(clippy::too_many_arguments)]
#[tauri::command]
pub async fn search_text(
    root: String,
    query: String,
    regex: bool,
    case_sensitive: bool,
    whole_word: bool,
    include: Option<String>,
    exclude: Option<String>,
    max_results: Option<usize>,
) -> Result<SearchResult, String> {
    let gen = SEARCH_GEN.fetch_add(1, Ordering::SeqCst) + 1;
    blocking(move || {
        if query.is_empty() {
            return Ok(SearchResult { files: vec![], total: 0, truncated: false, cancelled: false });
        }
        let max = max_results.unwrap_or(5000);
        let matcher = RegexMatcherBuilder::new()
            .case_insensitive(!case_sensitive)
            .case_smart(false)
            .word(whole_word)
            .fixed_strings(!regex)
            .build(&query)
            .map_err(|e| format!("正则表达式无效：{}", e))?;
        let root_path = Path::new(&root).to_path_buf();
        let files = Arc::new(Mutex::new(Vec::<FileMatches>::new()));
        let total = Arc::new(AtomicUsize::new(0));
        let truncated = Arc::new(AtomicBool::new(false));
        let cancelled = Arc::new(AtomicBool::new(false));

        walker(&root, include.as_deref().unwrap_or(""), exclude.as_deref().unwrap_or(""))?
            .build_parallel()
            .run(|| {
                let matcher = matcher.clone();
                let files = files.clone();
                let total = total.clone();
                let truncated = truncated.clone();
                let cancelled = cancelled.clone();
                let root_path = root_path.clone();
                let mut searcher = SearcherBuilder::new()
                    .binary_detection(BinaryDetection::quit(b'\x00'))
                    .line_number(true)
                    .build();
                Box::new(move |res| {
                    if SEARCH_GEN.load(Ordering::Relaxed) != gen {
                        cancelled.store(true, Ordering::Relaxed);
                        return WalkState::Quit;
                    }
                    if total.load(Ordering::Relaxed) >= max {
                        truncated.store(true, Ordering::Relaxed);
                        return WalkState::Quit;
                    }
                    let Ok(entry) = res else { return WalkState::Continue };
                    if !entry.file_type().map(|t| t.is_file()).unwrap_or(false) {
                        return WalkState::Continue;
                    }
                    let mut found = Vec::new();
                    let _ = searcher.search_path(
                        &matcher,
                        entry.path(),
                        UTF8(|lnum, line| {
                            let mut ranges = Vec::new();
                            let _ = matcher.find_iter(line.as_bytes(), |m| {
                                ranges.push((m.start(), m.end()));
                                ranges.len() < 50
                            });
                            if !ranges.is_empty() {
                                found.push(make_line(lnum, line, &ranges));
                            }
                            Ok(found.len() < 1000)
                        }),
                    );
                    if !found.is_empty() {
                        total.fetch_add(found.len(), Ordering::Relaxed);
                        files.lock().unwrap().push(FileMatches {
                            path: rel(&root_path, entry.path()),
                            matches: found,
                        });
                    }
                    WalkState::Continue
                })
            });

        let mut files = Arc::try_unwrap(files).map(|m| m.into_inner().unwrap()).unwrap_or_default();
        files.sort_by(|a, b| a.path.cmp(&b.path));
        Ok(SearchResult {
            files,
            total: total.load(Ordering::Relaxed),
            truncated: truncated.load(Ordering::Relaxed),
            cancelled: cancelled.load(Ordering::Relaxed),
        })
    })
    .await
}
