//! `preview://` protocol: serves local files to the HTML / Markdown preview so that
//! relative CSS, JS and images resolve exactly like on a web server.
//! Only files under explicitly allowed roots (workspace, previewed file's folder) are served.
use std::borrow::Cow;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use tauri::http::{Request, Response};
use tauri::{Manager, Runtime, State, UriSchemeContext};

#[derive(Default)]
pub struct PreviewState(Mutex<Vec<PathBuf>>);

fn canon(p: &Path) -> Option<PathBuf> {
    std::fs::canonicalize(p).ok()
}

#[tauri::command]
pub fn preview_allow(state: State<'_, PreviewState>, path: String) -> Result<(), String> {
    let p = Path::new(&path);
    let dir = if p.is_dir() { p.to_path_buf() } else { p.parent().unwrap_or(p).to_path_buf() };
    let c = canon(&dir).ok_or("path not found")?;
    let mut roots = state.0.lock().unwrap();
    if !roots.contains(&c) {
        roots.push(c);
    }
    Ok(())
}

fn percent_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' && i + 2 < b.len() {
            if let Ok(v) = u8::from_str_radix(&s[i + 1..i + 3], 16) {
                out.push(v);
                i += 3;
                continue;
            }
        }
        out.push(b[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn mime(path: &Path) -> &'static str {
    match path.extension().and_then(|e| e.to_str()).map(|e| e.to_ascii_lowercase()).as_deref() {
        Some("html" | "htm") => "text/html; charset=utf-8",
        Some("css") => "text/css; charset=utf-8",
        Some("js" | "mjs" | "cjs") => "text/javascript; charset=utf-8",
        Some("json" | "map") => "application/json",
        Some("svg") => "image/svg+xml",
        Some("png") => "image/png",
        Some("jpg" | "jpeg") => "image/jpeg",
        Some("gif") => "image/gif",
        Some("webp") => "image/webp",
        Some("avif") => "image/avif",
        Some("bmp") => "image/bmp",
        Some("ico") => "image/x-icon",
        Some("woff") => "font/woff",
        Some("woff2") => "font/woff2",
        Some("ttf") => "font/ttf",
        Some("otf") => "font/otf",
        Some("mp4") => "video/mp4",
        Some("webm") => "video/webm",
        Some("mp3") => "audio/mpeg",
        Some("wav") => "audio/wav",
        Some("ogg") => "audio/ogg",
        Some("wasm") => "application/wasm",
        Some("pdf") => "application/pdf",
        Some("xml") => "application/xml",
        Some("txt" | "md" | "log") => "text/plain; charset=utf-8",
        _ => "application/octet-stream",
    }
}

fn respond(status: u16, ctype: &str, body: Vec<u8>) -> Response<Cow<'static, [u8]>> {
    Response::builder()
        .status(status)
        .header("Content-Type", ctype)
        .header("Cache-Control", "no-store")
        .header("Access-Control-Allow-Origin", "*")
        .body(Cow::Owned(body))
        .unwrap()
}

pub fn handle<R: Runtime>(ctx: UriSchemeContext<'_, R>, req: Request<Vec<u8>>) -> Response<Cow<'static, [u8]>> {
    let state = ctx.app_handle().state::<PreviewState>();
    let roots = state.0.lock().unwrap().clone();
    let raw = percent_decode(req.uri().path());
    let rel = raw.trim_start_matches('/');
    // "E:/dir/file.html" is absolute; "/css/site.css" is root-relative → resolve against workspace.
    let is_abs = rel.len() > 2 && rel.as_bytes()[1] == b':' || rel.starts_with("//");
    let mut path = if is_abs {
        PathBuf::from(rel)
    } else if let Some(root) = roots.first() {
        // Roots are canonical (`\\?\` verbatim on Windows), where '/' is not a separator.
        root.join(rel.replace('/', std::path::MAIN_SEPARATOR_STR))
    } else {
        return respond(404, "text/plain", b"no preview root".to_vec());
    };
    if path.is_dir() {
        path = path.join("index.html");
    }
    let Some(c) = canon(&path) else {
        return respond(404, "text/plain; charset=utf-8", format!("Not found: {}", path.display()).into_bytes());
    };
    if !roots.iter().any(|r| c.starts_with(r)) {
        return respond(403, "text/plain", b"outside of allowed preview roots".to_vec());
    }
    match std::fs::read(&c) {
        Ok(bytes) => respond(200, mime(&c), bytes),
        Err(e) => respond(500, "text/plain", e.to_string().into_bytes()),
    }
}
