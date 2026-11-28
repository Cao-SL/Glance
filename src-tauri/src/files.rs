use crate::util::{blocking, hidden_command, slash};
use encoding_rs::Encoding;
use serde::Serialize;
use std::path::{Path, PathBuf};

const HARD_LIMIT: u64 = 256 * 1024 * 1024;
const ALWAYS_HIDDEN: &[&str] = &[".git", ".svn", ".hg", ".DS_Store", "Thumbs.db"];

#[derive(Serialize)]
pub struct DirEntry {
    name: String,
    path: String,
    is_dir: bool,
}

#[tauri::command]
pub async fn list_dir(path: String) -> Result<Vec<DirEntry>, String> {
    blocking(move || {
        let mut out = Vec::new();
        for entry in std::fs::read_dir(&path).map_err(|e| e.to_string())? {
            let Ok(entry) = entry else { continue };
            let name = entry.file_name().to_string_lossy().to_string();
            if ALWAYS_HIDDEN.contains(&name.as_str()) {
                continue;
            }
            let ft = entry.file_type().map_err(|e| e.to_string())?;
            let is_dir = if ft.is_symlink() {
                entry.path().is_dir()
            } else {
                ft.is_dir()
            };
            out.push(DirEntry {
                path: slash(&entry.path()),
                name,
                is_dir,
            });
        }
        out.sort_by(|a, b| {
            b.is_dir
                .cmp(&a.is_dir)
                .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
        });
        Ok(out)
    })
    .await
}

#[derive(Serialize)]
pub struct FileContent {
    text: String,
    encoding: String,
    bom: bool,
    eol: String,
    binary: bool,
    size: u64,
}

/// Decodes bytes, honouring a BOM, then UTF-8, then a statistical guess (GBK, Shift_JIS, ...).
pub fn decode(bytes: &[u8], forced: Option<&str>) -> (String, String, bool) {
    if let Some(label) = forced {
        let lower = label.to_ascii_lowercase();
        if lower == "utf-16le" || lower == "utf-16be" {
            let le = lower == "utf-16le";
            let (body, bom) = strip_utf16_bom(bytes, le);
            return (decode_utf16(body, le), label.to_string(), bom);
        }
        if let Some(enc) = Encoding::for_label(label.as_bytes()) {
            let (body, bom) = match Encoding::for_bom(bytes) {
                Some((b, len)) if b == enc => (&bytes[len..], true),
                _ => (bytes, false),
            };
            let (text, _) = enc.decode_without_bom_handling(body);
            return (text.into_owned(), enc.name().to_string(), bom);
        }
    }
    if let Some((enc, len)) = Encoding::for_bom(bytes) {
        let body = &bytes[len..];
        if enc == encoding_rs::UTF_16LE || enc == encoding_rs::UTF_16BE {
            return (decode_utf16(body, enc == encoding_rs::UTF_16LE), enc.name().into(), true);
        }
        let (text, _) = enc.decode_without_bom_handling(body);
        return (text.into_owned(), enc.name().to_string(), true);
    }
    if let Ok(s) = std::str::from_utf8(bytes) {
        return (s.to_string(), "UTF-8".into(), false);
    }
    let mut det = chardetng::EncodingDetector::new();
    det.feed(bytes, true);
    let enc = det.guess(None, true);
    let (text, _) = enc.decode_without_bom_handling(bytes);
    (text.into_owned(), enc.name().to_string(), false)
}

fn strip_utf16_bom(bytes: &[u8], le: bool) -> (&[u8], bool) {
    let bom: [u8; 2] = if le { [0xFF, 0xFE] } else { [0xFE, 0xFF] };
    if bytes.starts_with(&bom) {
        (&bytes[2..], true)
    } else {
        (bytes, false)
    }
}

fn decode_utf16(bytes: &[u8], le: bool) -> String {
    let units: Vec<u16> = bytes
        .chunks_exact(2)
        .map(|c| if le { u16::from_le_bytes([c[0], c[1]]) } else { u16::from_be_bytes([c[0], c[1]]) })
        .collect();
    String::from_utf16_lossy(&units)
}

fn looks_binary(bytes: &[u8]) -> bool {
    if bytes.starts_with(&[0xFF, 0xFE]) || bytes.starts_with(&[0xFE, 0xFF]) {
        return false;
    }
    bytes.iter().take(8192).any(|&b| b == 0)
}

#[tauri::command]
pub async fn read_file(path: String, encoding: Option<String>, force: Option<bool>) -> Result<FileContent, String> {
    blocking(move || {
        let meta = std::fs::metadata(&path).map_err(|e| e.to_string())?;
        let size = meta.len();
        if size > HARD_LIMIT {
            return Err(format!("文件过大（{} MB），超过 256 MB 上限", size / 1024 / 1024));
        }
        let bytes = std::fs::read(&path).map_err(|e| e.to_string())?;
        if !force.unwrap_or(false) && encoding.is_none() && looks_binary(&bytes) {
            return Ok(FileContent {
                text: String::new(),
                encoding: String::new(),
                bom: false,
                eol: "LF".into(),
                binary: true,
                size,
            });
        }
        let (text, enc, bom) = decode(&bytes, encoding.as_deref());
        let eol = if text.contains("\r\n") { "CRLF" } else { "LF" };
        Ok(FileContent {
            text,
            encoding: enc,
            bom,
            eol: eol.into(),
            binary: false,
            size,
        })
    })
    .await
}

fn encode(text: &str, encoding: &str, bom: bool) -> Result<Vec<u8>, String> {
    let lower = encoding.to_ascii_lowercase();
    if lower == "utf-16le" || lower == "utf-16be" {
        let le = lower == "utf-16le";
        let mut out = Vec::with_capacity(text.len() * 2 + 2);
        if bom {
            out.extend_from_slice(if le { &[0xFF, 0xFE] } else { &[0xFE, 0xFF] });
        }
        for u in text.encode_utf16() {
            out.extend_from_slice(&if le { u.to_le_bytes() } else { u.to_be_bytes() });
        }
        return Ok(out);
    }
    let enc = Encoding::for_label(encoding.as_bytes()).unwrap_or(encoding_rs::UTF_8);
    let mut out = Vec::new();
    if bom && enc == encoding_rs::UTF_8 {
        out.extend_from_slice(&[0xEF, 0xBB, 0xBF]);
    }
    let (bytes, _, unmappable) = enc.encode(text);
    if unmappable {
        return Err(format!("部分字符无法用 {} 编码保存，请改用 UTF-8", enc.name()));
    }
    out.extend_from_slice(&bytes);
    Ok(out)
}

#[tauri::command]
pub async fn write_file(
    path: String,
    text: String,
    encoding: Option<String>,
    bom: Option<bool>,
    eol: Option<String>,
) -> Result<(), String> {
    blocking(move || {
        let text = if eol.as_deref() == Some("CRLF") {
            text.replace("\r\n", "\n").replace('\n', "\r\n")
        } else {
            text
        };
        let bytes = encode(&text, encoding.as_deref().unwrap_or("UTF-8"), bom.unwrap_or(false))?;
        if let Some(parent) = Path::new(&path).parent() {
            std::fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
        std::fs::write(&path, bytes).map_err(|e| e.to_string())
    })
    .await
}

#[tauri::command]
pub async fn create_file(path: String) -> Result<(), String> {
    blocking(move || {
        if Path::new(&path).exists() {
            return Err("文件已存在".into());
        }
        if let Some(parent) = Path::new(&path).parent() {
            std::fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
        std::fs::write(&path, b"").map_err(|e| e.to_string())
    })
    .await
}

#[tauri::command]
pub async fn create_dir(path: String) -> Result<(), String> {
    blocking(move || std::fs::create_dir_all(&path).map_err(|e| e.to_string())).await
}

#[tauri::command]
pub async fn rename_path(from: String, to: String) -> Result<(), String> {
    blocking(move || {
        if Path::new(&to).exists() && from.to_lowercase() != to.to_lowercase() {
            return Err("目标已存在".into());
        }
        std::fs::rename(&from, &to).map_err(|e| e.to_string())
    })
    .await
}

/// Moves to the recycle bin (recoverable) rather than deleting permanently.
#[tauri::command]
pub async fn delete_path(paths: Vec<String>) -> Result<(), String> {
    blocking(move || {
        let list: Vec<PathBuf> = paths.iter().map(PathBuf::from).collect();
        trash::delete_all(&list).map_err(|e| e.to_string())
    })
    .await
}

#[derive(Serialize)]
pub struct PathInfo {
    exists: bool,
    is_dir: bool,
    path: String,
}

#[tauri::command]
pub async fn path_info(path: String) -> Result<PathInfo, String> {
    blocking(move || {
        let p = Path::new(&path);
        let abs = std::fs::canonicalize(p).unwrap_or_else(|_| p.to_path_buf());
        let s = slash(&abs);
        let s = s.strip_prefix("//?/").map(str::to_string).unwrap_or(s);
        Ok(PathInfo {
            exists: p.exists(),
            is_dir: p.is_dir(),
            path: s,
        })
    })
    .await
}

#[tauri::command]
pub fn reveal_in_explorer(path: String) -> Result<(), String> {
    let win = path.replace('/', "\\");
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        // `explorer /select,` needs the raw argument; it does not accept quoted "/select,path".
        std::process::Command::new("explorer.exe")
            .raw_arg(format!("/select,\"{}\"", win))
            .spawn()
            .map_err(|e| e.to_string())?;
    }
    #[cfg(not(windows))]
    {
        let _ = win;
    }
    Ok(())
}

/// Opens http(s) links in the default browser. Other schemes are refused.
#[tauri::command]
pub fn open_external(url: String) -> Result<(), String> {
    if !(url.starts_with("http://") || url.starts_with("https://") || url.starts_with("mailto:")) {
        return Err("只允许打开 http/https/mailto 链接".into());
    }
    hidden_command("rundll32.exe")
        .args(["url.dll,FileProtocolHandler", &url])
        .spawn()
        .map_err(|e| e.to_string())?;
    Ok(())
}

/// Command-line arguments (e.g. `glance.exe D:\repo`), used to open a folder/file at startup.
#[tauri::command]
pub fn startup_args() -> Vec<String> {
    std::env::args().skip(1).filter(|a| !a.starts_with('-')).collect()
}
