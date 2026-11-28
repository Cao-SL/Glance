mod files;
mod git;
mod preview;
mod pty;
mod search;
mod util;
mod watch;

pub fn run() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(pty::PtyState::default())
        .manage(watch::WatchState::default())
        .manage(preview::PreviewState::default())
        .register_uri_scheme_protocol("preview", preview::handle)
        .invoke_handler(tauri::generate_handler![
            files::list_dir,
            files::read_file,
            files::write_file,
            files::create_file,
            files::create_dir,
            files::rename_path,
            files::delete_path,
            files::path_info,
            files::reveal_in_explorer,
            files::open_external,
            files::startup_args,
            search::list_files,
            search::search_text,
            git::git_status,
            git::git_show,
            git::git_stage,
            git::git_unstage,
            git::git_discard,
            git::git_commit,
            git::git_log,
            git::git_commit_files,
            git::git_branches,
            git::git_checkout,
            git::git_create_branch,
            git::git_init,
            git::git_remote_op,
            pty::pty_shells,
            pty::pty_spawn,
            pty::pty_write,
            pty::pty_resize,
            pty::pty_kill,
            watch::watch_root,
            preview::preview_allow,
        ])
        .run(tauri::generate_context!())
        .expect("error while running Glance");
}
