//! Integrated terminal: ConPTY sessions (via WezTerm's portable-pty) streamed to xterm.js.
use crate::util::utf8_split;
use portable_pty::{native_pty_system, Child, CommandBuilder, MasterPty, PtySize};
use serde::Serialize;
use std::collections::HashMap;
use std::io::{Read, Write};
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{mpsc, Mutex};
use std::time::{Duration, Instant};
use tauri::ipc::Channel;
use tauri::State;

struct Session {
    master: Box<dyn MasterPty + Send>,
    writer: Box<dyn Write + Send>,
    child: Box<dyn Child + Send + Sync>,
}

#[derive(Default)]
pub struct PtyState {
    sessions: Mutex<HashMap<u32, Session>>,
    next: AtomicU32,
}

#[derive(Serialize, Clone)]
pub struct Shell {
    id: String,
    name: String,
    path: String,
    args: Vec<String>,
}

fn which(exe: &str) -> Option<String> {
    let path = std::env::var_os("PATH")?;
    std::env::split_paths(&path)
        .map(|d| d.join(exe))
        .find(|p| p.is_file())
        .map(|p| p.to_string_lossy().into_owned())
}

#[tauri::command]
pub fn pty_shells() -> Vec<Shell> {
    let mut v = Vec::new();
    if cfg!(windows) {
        if let Some(p) = which("pwsh.exe") {
            v.push(Shell { id: "pwsh".into(), name: "PowerShell 7".into(), path: p, args: vec!["-NoLogo".into()] });
        }
        if let Some(p) = which("powershell.exe") {
            v.push(Shell { id: "powershell".into(), name: "Windows PowerShell".into(), path: p, args: vec!["-NoLogo".into()] });
        }
        v.push(Shell { id: "cmd".into(), name: "Command Prompt".into(), path: "cmd.exe".into(), args: vec![] });
        let git_bash = [
            r"C:\Program Files\Git\bin\bash.exe",
            r"D:\Program Files\Git\bin\bash.exe",
            r"E:\Program Files\Git\bin\bash.exe",
        ]
        .iter()
        .map(|s| s.to_string())
        .chain(which("git.exe").map(|g| {
            // ...\Git\cmd\git.exe → ...\Git\bin\bash.exe
            std::path::Path::new(&g)
                .parent()
                .and_then(|p| p.parent())
                .map(|p| p.join("bin").join("bash.exe").to_string_lossy().into_owned())
                .unwrap_or_default()
        }))
        .find(|p| std::path::Path::new(p).is_file());
        if let Some(p) = git_bash {
            v.push(Shell { id: "gitbash".into(), name: "Git Bash".into(), path: p, args: vec!["--login".into(), "-i".into()] });
        }
    } else {
        let sh = std::env::var("SHELL").unwrap_or_else(|_| "/bin/bash".into());
        v.push(Shell { id: "default".into(), name: sh.clone(), path: sh, args: vec!["-l".into()] });
    }
    v
}

#[derive(Serialize, Clone)]
#[serde(tag = "type", content = "data", rename_all = "camelCase")]
pub enum PtyEvent {
    Data(String),
    Exit(Option<u32>),
}

#[tauri::command]
pub fn pty_spawn(
    state: State<'_, PtyState>,
    shell: String,
    args: Vec<String>,
    cwd: Option<String>,
    cols: u16,
    rows: u16,
    on_event: Channel<PtyEvent>,
) -> Result<u32, String> {
    let system = native_pty_system();
    let pair = system
        .openpty(PtySize { rows: rows.max(2), cols: cols.max(10), pixel_width: 0, pixel_height: 0 })
        .map_err(|e| e.to_string())?;
    let mut cmd = CommandBuilder::new(&shell);
    cmd.args(&args);
    if let Some(dir) = cwd.filter(|d| std::path::Path::new(d).is_dir()) {
        cmd.cwd(dir);
    }
    cmd.env("TERM", "xterm-256color");
    cmd.env("COLORTERM", "truecolor");
    cmd.env("TERM_PROGRAM", "Glance");
    let child = pair.slave.spawn_command(cmd).map_err(|e| e.to_string())?;
    drop(pair.slave);
    let mut reader = pair.master.try_clone_reader().map_err(|e| e.to_string())?;
    let writer = pair.master.take_writer().map_err(|e| e.to_string())?;

    let id = state.next.fetch_add(1, Ordering::SeqCst) + 1;

    // Reader thread: blocking reads from the PTY.
    let (tx, rx) = mpsc::channel::<Vec<u8>>();
    std::thread::spawn(move || {
        let mut buf = vec![0u8; 64 * 1024];
        loop {
            match reader.read(&mut buf) {
                Ok(0) | Err(_) => break,
                Ok(n) => {
                    if tx.send(buf[..n].to_vec()).is_err() {
                        break;
                    }
                }
            }
        }
    });

    // Emitter thread: coalesces bursts (~8ms) so heavy output doesn't flood IPC.
    std::thread::spawn(move || {
        let mut carry: Vec<u8> = Vec::new();
        while let Ok(first) = rx.recv() {
            let mut pending = std::mem::take(&mut carry);
            pending.extend_from_slice(&first);
            let deadline = Instant::now() + Duration::from_millis(8);
            while pending.len() < 512 * 1024 {
                let left = deadline.saturating_duration_since(Instant::now());
                match rx.recv_timeout(left) {
                    Ok(more) => pending.extend_from_slice(&more),
                    Err(_) => break,
                }
            }
            let (text, rest) = utf8_split(&pending);
            carry = rest;
            if !text.is_empty() && on_event.send(PtyEvent::Data(text)).is_err() {
                return;
            }
        }
        let _ = on_event.send(PtyEvent::Exit(None));
    });

    state
        .sessions
        .lock()
        .unwrap()
        .insert(id, Session { master: pair.master, writer, child });
    Ok(id)
}

#[tauri::command]
pub fn pty_write(state: State<'_, PtyState>, id: u32, data: String) -> Result<(), String> {
    let mut map = state.sessions.lock().unwrap();
    let s = map.get_mut(&id).ok_or("terminal closed")?;
    s.writer.write_all(data.as_bytes()).map_err(|e| e.to_string())?;
    s.writer.flush().map_err(|e| e.to_string())
}

#[tauri::command]
pub fn pty_resize(state: State<'_, PtyState>, id: u32, cols: u16, rows: u16) -> Result<(), String> {
    let map = state.sessions.lock().unwrap();
    let s = map.get(&id).ok_or("terminal closed")?;
    s.master
        .resize(PtySize { rows: rows.max(2), cols: cols.max(10), pixel_width: 0, pixel_height: 0 })
        .map_err(|e| e.to_string())
}

#[tauri::command]
pub fn pty_kill(state: State<'_, PtyState>, id: u32) -> Result<(), String> {
    if let Some(mut s) = state.sessions.lock().unwrap().remove(&id) {
        let _ = s.child.kill();
    }
    Ok(())
}
