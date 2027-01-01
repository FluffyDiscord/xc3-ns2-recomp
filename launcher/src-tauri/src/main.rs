// SPDX-License-Identifier: GPL-3.0-or-later
//! Launcher for the Xenoblade Chronicles 3 recomp (xc3_boot.exe). It reads the player's own .nup, runs the
//! package's setup engine on this PC (recompiles the game code, translates the shaders), writes nxrt.ini in the install folder and
//! starts the game. It ships no game files and never contacts a server except to download the upscaler DLLs the player asks for.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod cpu;
mod dump;
mod fsr;
mod ini;
mod locale;
mod play;
mod settings;
mod setup;
mod streamline;
mod payload;
mod update;

use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::sync::Arc;
use tauri::Emitter;
use tauri::{AppHandle, Manager, State};
use tauri_plugin_dialog::DialogExt;

/// The launcher's own options, in the user's app config folder.
#[derive(Serialize, Deserialize, Clone, Default)]
#[serde(default)]
struct Config {
    /// The repository checkout. Empty: found from the launcher's own location.
    repo_dir: String,
    /// The folder the player's .nup was unpacked into (exefs/, romfs/ and dlc/<title id>/romfs), or a dump folder laid out the same way.
    dump_dir: String,
    /// Where nxrt.ini, controls.ini, the log and the saves live. Empty: the launcher's own folder (package) or <repo>/work/play.
    game_dir: String,
    /// Build processes. 0: one fewer than the CPU threads.
    jobs: u32,
    minimize_on_play: bool,
    /// do not ask GitHub for a newer release when the launcher starts
    skip_update_check: bool,
    /// Linux: the command that starts xc3_boot.exe (Wine or Proton, e.g. `umu-run` or `wine`). Empty: Steam's own Proton if it is
    /// installed, else umu-run, else wine. Unused on Windows.
    runner: String,
    /// The launcher's own interface language ("en", or the code of a language pack in locales/). Empty: English.
    lang: String,
}

fn config_path(app: &AppHandle) -> Result<PathBuf, String> {
    let dir = app.path().app_config_dir().map_err(|e| e.to_string())?;
    fs::create_dir_all(&dir).map_err(|e| format!("cannot create {}: {}", dir.display(), e))?;
    Ok(dir.join("launcher.json"))
}

fn load_config(app: &AppHandle) -> Config {
    config_path(app).ok().and_then(|p| fs::read_to_string(p).ok()).and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
}

pub(crate) fn exe_dir() -> PathBuf {
    // an AppImage runs from a temporary mount: the package is the folder the .AppImage file is in
    #[cfg(target_os = "linux")]
    if let Some(d) = std::env::var_os("APPIMAGE").map(PathBuf::from).and_then(|p| p.parent().map(|d| d.to_path_buf())) {
        return d;
    }
    std::env::current_exe().ok().and_then(|p| p.parent().map(|d| d.to_path_buf())).unwrap_or_else(|| PathBuf::from("."))
}

/// The folder a migrated package install keeps its program files in: <install root>/app (#92 phase 2). The root itself
/// stays the player's: xc3_boot.exe, its DLLs, fonts/, upscalers/, shader_cache/, save/, build/ and nxrt.ini never move.
pub fn app_dir(root: &Path) -> PathBuf {
    root.join("app")
}

/// The package's own version marker, at the package root: one ASCII line such as `0.3.1`, written by
/// tools/build/make-package.ps1 (#92 phase 2). It is what tells a copy a player unpacked by hand apart from the copy
/// already in app/: a zip unpacked over an install replaces nothing in app/, so the launcher has to compare the two.
pub(crate) const PAYLOAD_VERSION: &str = "PAYLOAD-VERSION";

/// The install's record of the payload that is in app/: JSON `{"version": "0.3.1", "written": "<ISO8601>", "from":
/// "flat"|"update"}`. The engine's migration writes it with `from: "flat"`, a package install with `from: "update"`.
/// Missing means the payload predates the marker, which the layout check treats as the older side.
pub(crate) const APP_VERSION_MARKER: &str = ".payload";

/// The engine's migration-in-flight marker inside app/ (xc3_setup.py `LAYOUT_MARKER`): a move was interrupted between
/// two renames. Nothing may judge the two layouts while it is there - app/ holds neither the old nor the new payload.
const LAYOUT_MARKER: &str = ".migrating";

/// The package's own interpreter under `tools/`, when the payload carries one: tools/python/python.exe (Windows) or
/// tools/python/bin/python3 (Linux), the same two paths `setup::package_python` picks from. A payload without one is a
/// checkout, or a package that is not complete.
fn payload_python(payload: &Path) -> Option<PathBuf> {
    let python = payload.join("tools").join("python");
    let exe = python.join("python.exe");
    if exe.is_file() {
        return Some(exe);
    }
    let linux = python.join("bin").join("python3");
    linux.is_file().then_some(linux)
}

/// The folder holding the package's payload (tools/python, runtime/, engine/, xc3/, third_party/): <install root>/app once
/// the install has been migrated, the install root itself for an install from before that, and the checkout in a checkout.
pub(crate) fn payload_root(root: &Path) -> PathBuf {
    let app = app_dir(root);
    if payload_python(&app).is_some() {
        app
    } else {
        root.to_path_buf()
    }
}

/// The release package's folder, when the launcher runs in one: the tools it carries are what makes the package
/// portable. A checkout has no tools/python next to the exe, so this stays None there and everything below takes the
/// build-it-here path instead. Two probes: the payload root first (a migrated install), then the install root (an install
/// from before #92 phase 2, or a zip unpacked by hand).
fn package_tools() -> Option<PathBuf> {
    let root = exe_dir();
    for dir in [payload_root(&root), root] {
        if payload_python(&dir).is_some() {
            return Some(dir.join("tools"));
        }
    }
    None
}

/// The package's version, as make-package writes it at the package root: one line, trimmed; empty or unreadable counts
/// as missing, and a missing marker means "older than this feature" (see two_layouts).
fn read_package_version(root: &Path) -> Option<String> {
    let text = fs::read_to_string(root.join(PAYLOAD_VERSION)).ok()?;
    let v = text.trim();
    (!v.is_empty()).then(|| v.to_string())
}

/// The version of the payload installed in app/, from its `.payload` marker. A missing, empty or unparsable marker is None,
/// i.e. an install from before the marker existed: the layout check then treats app/ as the older side.
fn read_app_version(app: &Path) -> Option<String> {
    #[derive(Deserialize, Default)]
    struct Marker {
        #[serde(default)]
        version: String,
    }
    let text = fs::read_to_string(app.join(APP_VERSION_MARKER)).ok()?;
    let m: Marker = serde_json::from_str(text.trim()).ok()?;
    let v = m.version.trim();
    (!v.is_empty()).then(|| v.to_string())
}

/// Compares two package versions the way the markers mean them: split on `.`, take each segment's leading digits as a u32
/// (so `1.2.3-beta` reads as 1.2.3), a segment the other side does not have counts as 0, and a segment with no leading
/// digit - or one too large for a u32 - makes the whole version incomparable. `None` therefore means "do not trust either
/// side", and the caller keeps the install as it is rather than replacing anything with it.
fn version_cmp(a: &str, b: &str) -> Option<std::cmp::Ordering> {
    fn segments(v: &str) -> Option<Vec<u32>> {
        let v = v.trim();
        if v.is_empty() {
            return None;
        }
        // collect() over Option: one unusable segment makes the whole version unusable
        v.split('.').map(|seg| seg.chars().take_while(char::is_ascii_digit).collect::<String>().parse::<u32>().ok()).collect()
    }
    let (pa, pb) = (segments(a)?, segments(b)?);
    for i in 0..pa.len().max(pb.len()) {
        match pa.get(i).copied().unwrap_or(0).cmp(&pb.get(i).copied().unwrap_or(0)) {
            std::cmp::Ordering::Equal => continue,
            other => return Some(other),
        }
    }
    Some(std::cmp::Ordering::Equal)
}

/// What the one-time layout migration at startup found (#92 phase 2).
struct Layout {
    /// the folder the payload is in now: <install>/app, or the install root when nothing was migrated
    payload: PathBuf,
    /// the engine moved the 5 payload folders into app/
    migrated: bool,
    /// what to log; empty when there was nothing to do
    note: String,
}

/// The engine's `--migrate-layout` answer: `{"repo": ..., "app": ..., "moved": [...], "ok": bool}`, with a `reason`
/// when `ok` is false. `repo` is the value that was passed in, `app` the payload root that is in effect afterwards.
#[derive(Deserialize, Debug)]
struct MigrateReport {
    #[serde(default)]
    moved: Vec<String>,
    #[serde(default)]
    ok: bool,
    /// why it stayed flat (only with ok = false)
    #[serde(default)]
    reason: String,
}

fn parse_migrate_report(text: &str) -> Option<MigrateReport> {
    serde_json::from_str(text.trim()).ok()
}

/// Runs the package's own `<root>/engine/xc3_setup.py --migrate-layout --repo <root>` with the package's own interpreter.
/// The engine does the moving (it owns the payload layout); this only starts it and reads its answer.
fn migrate_layout(root: &Path, python: &Path) -> Result<MigrateReport, String> {
    let engine = root.join("engine").join("xc3_setup.py");
    if !engine.is_file() {
        return Err(format!("there is no setup engine at {}", engine.display()));
    }
    let mut c = std::process::Command::new(python);
    c.arg("-u").arg(&engine).arg("--migrate-layout").arg("--repo").arg(root).current_dir(root).stdin(std::process::Stdio::null());
    setup::quiet(&mut c);
    let out = c.output().map_err(|e| format!("cannot run {}: {e}", python.display()))?;
    let text = String::from_utf8_lossy(&out.stdout);
    // a failed migration still prints its answer (exit 2): read that first, so the log says why it stayed flat
    if let Some(report) = parse_migrate_report(&text) {
        return Ok(report);
    }
    if !out.status.success() {
        return Err(format!("the migration failed ({}) {}", out.status, String::from_utf8_lossy(&out.stderr).trim()));
    }
    Err("the migration printed no usable answer".to_string())
}

/// The decision when both layouts hold a complete payload. Two outcomes only: the root copy goes, or app/ goes and is
/// migrated again. Keeping both is not an outcome - that is the state that runs old code without saying so.
#[derive(Debug, PartialEq, Eq)]
enum TwoLayouts {
    /// the root copy is the older one (or the same, or not comparable): delete it, keep running from app/
    DropFlat,
    /// the root copy is the newer one: take app/ down and migrate the flat payload in
    ReplaceApp,
}

/// Which of two complete payloads wins when a player unpacked a zip by hand over a migrated install (#92 phase 2, L1):
/// the flat copy at the install root, or the one already in app/. The version markers decide, and nothing else:
/// - the root copy carries no PAYLOAD-VERSION: it was built before this marker existed, so it is the older one;
/// - app/ carries no .payload: same reasoning the other way round, so the root copy is the newer one;
/// - both carry one: the root copy wins only when it is strictly greater. Equal, older and incomparable all lose, so a
///   version the launcher cannot order never replaces a payload that is already installed.
fn two_layouts(root_version: Option<&str>, app_version: Option<&str>) -> TwoLayouts {
    match (root_version, app_version) {
        (None, _) => TwoLayouts::DropFlat,
        (Some(_), None) => TwoLayouts::ReplaceApp,
        (Some(r), Some(a)) => match version_cmp(r, a) {
            Some(std::cmp::Ordering::Greater) => TwoLayouts::ReplaceApp,
            _ => TwoLayouts::DropFlat,
        },
    }
}

/// A version as it goes into the log: the marker's text, or a word for "there is no usable marker".
fn version_text(v: Option<&str>) -> &str {
    v.unwrap_or("<no marker>")
}

/// The engine's --migrate-layout, as ensure_layout takes it: migrate_layout in a real run, a stand-in in a test.
type MigrateFn = fn(&Path, &Path) -> Result<MigrateReport, String>;

/// Moves a package install from before #92 phase 2 into the app/ layout, once, before anything reads a path: the engine
/// moves the 5 payload folders (runtime, tools, engine, xc3, third_party) into <install>/app and leaves every player file
/// where it is. Nothing is deleted here, and a failure only logs: the launcher then runs in the old flat layout, which still
/// works, because package_tools() and payload_root() probe both.
fn ensure_layout(root: &Path) -> Layout {
    ensure_layout_with(root, migrate_layout)
}

/// ensure_layout with the engine's migration as a parameter, so a test can drive both layout branches without an
/// interpreter to run.
fn ensure_layout_with(root: &Path, migrate: MigrateFn) -> Layout {
    let app = app_dir(root);
    // Two complete payloads at once is what a zip unpacked by hand over a migrated install leaves behind: app/ is not
    // replaced by an unzip, so the old payload would keep running while the newer copy sat unused at the root. That is the
    // silent-old-code hole this closes. A migration in flight is not that question, though - app/ is half moved then and
    // its marker describes neither copy - so .migrating wins and the resume below runs instead.
    let resuming = app.join(LAYOUT_MARKER).exists();
    if !resuming && payload_python(&app).is_some() && payload_python(root).is_some() {
        let root_v = read_package_version(root);
        let app_v = read_app_version(&app);
        let (rv, av) = (root_v.as_deref(), app_v.as_deref());
        match two_layouts(rv, av) {
            TwoLayouts::ReplaceApp => {
                // Only a flat copy the engine can actually move in may take a working app/ down: a hand-unpacked tree with
                // tools/python but no engine script is not a package that can be migrated, and deleting app/ for it would
                // leave the player with neither payload.
                if !root.join("engine").join("xc3_setup.py").is_file() {
                    eprintln!(
                        "layout: the root copy is {}, app/ is {}: the root copy cannot be migrated (no engine/xc3_setup.py), keeping app/",
                        version_text(rv),
                        version_text(av)
                    );
                } else {
                    eprintln!("layout: the root copy is {}, app/ is {}: replacing app/", version_text(rv), version_text(av));
                    return replace_app_with_flat(root, &app, migrate);
                }
            }
            TwoLayouts::DropFlat => {
                eprintln!("layout: the root copy is {}, app/ is {}: dropping the root copy", version_text(rv), version_text(av));
                // best effort by contract: the 5 fixed names only, junctions skipped, a failure is one log line
                payload::drop_flat_payload(root);
            }
        }
    }
    if payload_python(&app).is_some() {
        return Layout { payload: app, migrated: false, note: String::new() }; // already migrated: no work, no noise
    }
    let Some(python) = payload_python(root) else {
        // a checkout, or a package whose payload is broken: nothing to migrate, and nothing to say about it here
        return Layout { payload: root.to_path_buf(), migrated: false, note: String::new() };
    };
    match migrate(root, &python) {
        Ok(r) if r.ok && payload_python(&app).is_some() => {
            Layout { payload: app, migrated: true, note: format!("moved {}", r.moved.join(", ")) }
        }
        // not a package that can be migrated (a checkout, or a broken one): the flat layout is a legal way to run, so this
        // is a log line and nothing else
        Ok(r) => Layout {
            payload: root.to_path_buf(),
            migrated: false,
            note: if r.reason.is_empty() {
                format!("the engine did not put the payload in {} ({} folders moved)", app.display(), r.moved.len())
            } else {
                r.reason
            },
        },
        Err(e) => Layout { payload: root.to_path_buf(), migrated: false, note: e },
    }
}

/// The root copy is the newer one: take app/ down and let the engine move the flat payload in, exactly as it does for an
/// install from before #92 phase 2. A failure is a log line and the old flat layout, never a panic and never a dialog: the
/// flat copy is still at the root and still runs. Rollback is the same as for any other failed migration - the engine puts
/// back what it moved and keeps .migrating, so the next start resumes instead of guessing.
fn replace_app_with_flat(root: &Path, app: &Path, migrate: MigrateFn) -> Layout {
    if let Err(e) = fs::remove_dir_all(app) {
        // a file held open under app/ (the game, a scanner): the flat copy stays where it is and app/ stays as it was
        eprintln!("layout: cannot remove {} ({e}); the flat copy stays at the root", app.display());
        return Layout { payload: root.to_path_buf(), migrated: false, note: format!("cannot replace {}: {e}", app.display()) };
    }
    let Some(python) = payload_python(root) else {
        // the caller saw the interpreter a moment ago; a payload that lost it in between must not panic here
        return Layout { payload: root.to_path_buf(), migrated: false, note: String::new() };
    };
    match migrate(root, &python) {
        Ok(r) if r.ok && payload_python(app).is_some() => Layout {
            payload: app.to_path_buf(),
            migrated: true,
            note: format!("replaced app/ with the newer root copy (moved {})", r.moved.join(", ")),
        },
        Ok(r) => Layout {
            payload: root.to_path_buf(),
            migrated: false,
            note: if r.reason.is_empty() {
                format!("the engine did not put the payload in {} ({} folders moved)", app.display(), r.moved.len())
            } else {
                r.reason
            },
        },
        Err(e) => Layout { payload: root.to_path_buf(), migrated: false, note: e },
    }
}

fn is_repo(dir: &Path) -> bool {
    dir.join("xc3").join("recomp").join("xc3").join("config.py").is_file()
        && dir.join("third_party").join("fefw-recomp").join("runtime").join("CMakeLists.txt").is_file()
}

/// The checkout the launcher runs in: the configured one, else the first parent of the launcher's exe that is one.
fn repo_of(cfg: &Config) -> Option<PathBuf> {
    if package_tools().is_some() {
        // the release package: the payload root holds tools/, runtime/xc3_rt.lib and xc3/sites even when the player
        // installs game data into a separate folder (cfg.game_dir); passing cfg.game_dir as --repo would send
        // xc3_setup.py into checkout mode instead of package mode (#58). Since #92 phase 2 that root is <install>/app.
        return Some(payload_root(&exe_dir()));
    }
    if !cfg.repo_dir.trim().is_empty() {
        let p = PathBuf::from(cfg.repo_dir.trim());
        return is_repo(&p).then_some(p);
    }
    let exe = std::env::current_exe().ok()?;
    exe.ancestors().skip(1).take(8).find(|d| is_repo(d)).map(|d| d.to_path_buf())
}

fn game_dir_of(cfg: &Config, repo: &Path) -> PathBuf {
    if cfg.game_dir.trim().is_empty() {
        if package_tools().is_some() {
            return exe_dir();
        }
        repo.join("work").join("play")
    } else {
        PathBuf::from(cfg.game_dir.trim())
    }
}

fn need_repo(cfg: &Config) -> Result<PathBuf, String> {
    repo_of(cfg).ok_or_else(|| "The repository was not found. Build the launcher inside a checkout of this project, or set the repository folder in Settings.".to_string())
}

/// Setup's paths from the configuration, when the dump is usable.
fn paths(cfg: &Config) -> Result<setup::Paths, String> {
    let repo = need_repo(cfg)?;
    let report = dump::scan(&cfg.dump_dir, &builds_of(&repo));
    let chosen = report.chosen.ok_or_else(|| {
        if cfg.dump_dir.trim().is_empty() { "Choose your game files first.".to_string() } else { format!("The game files at {} are not usable: {}", cfg.dump_dir, report.errors.join(" ")) }
    })?;
    let game_dir = game_dir_of(cfg, &repo);
    // the payload root: <install>/app in a package install, the install root before its first migration, the checkout in a
    // checkout. repo and app hold the same value; game_dir is always the install root (#92 phase 2).
    let app = if package_tools().is_some() { payload_root(&exe_dir()) } else { repo.clone() };
    Ok(setup::Paths {
        repo,
        app,
        exefs: PathBuf::from(chosen.exefs),
        romfs: PathBuf::from(chosen.romfs),
        dlc: report.dlc_dir.map(PathBuf::from),
        game_dir,
        package: package_tools(),
    })
}

/// The supported build of main: the checkout's xc3/recomp/xc3/config.py.
fn builds_of(repo: &Path) -> Vec<(String, String)> {
    dump::supported_builds(repo)
}

fn jobs_of(cfg: &Config) -> usize {
    if cfg.jobs > 0 {
        return cfg.jobs as usize;
    }
    std::thread::available_parallelism().map(|n| n.get().saturating_sub(1)).unwrap_or(2).max(1)
}

#[derive(Serialize)]
struct Overview {
    repo_dir: String,
    repo_ok: bool,
    game_dir: String,
    exe: String,
    exe_exists: bool,
}

#[tauri::command]
fn get_config(app: AppHandle) -> Config {
    load_config(&app)
}

#[tauri::command]
fn save_config(app: AppHandle, config: Config) -> Result<(), String> {
    let text = serde_json::to_string_pretty(&config).map_err(|e| e.to_string())?;
    settings::write_atomic(&config_path(&app)?, &text).map_err(|e| format!("cannot save launcher settings: {e}"))
}

#[tauri::command]
fn get_overview(app: AppHandle) -> Overview {
    let cfg = load_config(&app);
    match repo_of(&cfg) {
        Some(repo) => {
            let exe = if package_tools().is_some() { game_dir_of(&cfg, &repo).join("xc3_boot.exe") } else { setup::exe_path(&repo) };
            Overview {
                repo_dir: dump::fwd(&repo),
                repo_ok: true,
                game_dir: dump::fwd(&game_dir_of(&cfg, &repo)),
                exe_exists: exe.is_file(),
                exe: dump::fwd(&exe),
            }
        }
        None => Overview { repo_dir: cfg.repo_dir.clone(), repo_ok: false, game_dir: String::new(), exe: String::new(), exe_exists: false },
    }
}

#[tauri::command]
async fn pick_folder(app: AppHandle, title: String, start: Option<String>) -> Option<String> {
    let mut dlg = app.dialog().file().set_title(title);
    if let Some(s) = start.filter(|s| PathBuf::from(s).is_dir()) {
        dlg = dlg.set_directory(s);
    }
    dlg.blocking_pick_folder().and_then(|p| p.into_path().ok()).map(|p| dump::fwd(&p))
}

#[tauri::command]
async fn pick_nup(app: AppHandle, start: Option<String>) -> Option<String> {
    let mut dlg = app.dialog().file().set_title("Choose your .nup package").add_filter("NUP package", &["nup"]);
    if let Some(s) = start.filter(|s| PathBuf::from(s).is_dir()) {
        dlg = dlg.set_directory(s);
    }
    dlg.blocking_pick_file().and_then(|p| p.into_path().ok()).map(|p| dump::fwd(&p))
}

#[derive(Serialize, Clone)]
struct NupProgress {
    done: u64,
    total: u64,
    file: String,
}

/// The packages the game needs and where each goes under `<install>/nup_dump` (the layout of a dump folder):
/// (title id, part, folder, sentinel that shows the part was unpacked). The program's ExeFS and its placeholder RomFS, then the
/// add-on contents: index 9 is the game's data, 1 to 4 the DLC packs (id = application id + 0x1000 + index).
const NUP_PARTS: [(&str, &str, &str, &str); 7] = [
    ("040074F013262001", "exefs", "exefs", "main"),
    ("040074F013262001", "romfs", "romfs", ""),
    ("010074F013263009", "romfs", "dlc/010074f013263009/romfs", "bf3.ard"),
    ("010074F013263001", "romfs", "dlc/010074f013263001/romfs", ""),
    ("010074F013263002", "romfs", "dlc/010074f013263002/romfs", ""),
    ("010074F013263003", "romfs", "dlc/010074f013263003/romfs", ""),
    ("010074F013263004", "romfs", "dlc/010074f013263004/romfs", ""),
];

/// A part that is already unpacked: its sentinel is there (an empty sentinel: the folder is not empty) and a previous run
/// did not stop in the middle of it (`.nup_partial`).
fn nup_part_done(dir: &Path, sentinel: &str) -> bool {
    if dir.join(".nup_partial").exists() {
        return false;
    }
    if sentinel.is_empty() {
        fs::read_dir(dir).map(|mut d| d.next().is_some()).unwrap_or(false)
    } else {
        dir.join(sentinel).exists()
    }
}

/// Unpacks a Xenoblade Chronicles 3 .nup into `<install>/nup_dump` (exefs/, romfs/ and dlc/<add-on id>/romfs for each add-on) by running
/// tools/analysis/nup_extract.py once per package with the setup engine's own Python, and returns that folder. Emits
/// "nup-progress" (done and total in packages, `file` names the part). A part that is already there is skipped.
#[tauri::command]
async fn import_nup(app: AppHandle, state: State<'_, Arc<setup::Shared>>, path: String) -> Result<String, String> {
    if state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Pause it first.".into());
    }
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let out = game_dir_of(&cfg, &repo).join("nup_dump");
    let src = PathBuf::from(path.trim());
    if !src.is_file() {
        return Err(format!("{} is not a file.", src.display()));
    }
    let package = package_tools();
    let script = package.clone().unwrap_or_else(|| repo.join("tools")).join("analysis").join("nup_extract.py");
    if !script.is_file() {
        return Err(format!("{} is missing.", script.display()));
    }
    let paths = setup::Paths {
        repo: repo.clone(),
        app: repo,
        exefs: PathBuf::new(),
        romfs: PathBuf::new(),
        dlc: None,
        game_dir: out.clone(),
        package,
    };
    let py = paths.python();
    let emitter = app.clone();
    tauri::async_runtime::spawn_blocking(move || -> Result<String, String> {
        let total = NUP_PARTS.len() as u64;
        for (n, (tid, part, rel, sentinel)) in NUP_PARTS.iter().enumerate() {
            let dir = rel.split('/').fold(out.clone(), |p, r| p.join(r));
            let _ = emitter.emit("nup-progress", NupProgress { done: n as u64, total, file: (*rel).to_string() });
            if nup_part_done(&dir, sentinel) {
                continue;
            }
            fs::create_dir_all(&dir).map_err(|e| format!("cannot create {}: {e}", dir.display()))?;
            let marker = dir.join(".nup_partial");
            fs::write(&marker, b"").map_err(|e| e.to_string())?;
            let mut c = std::process::Command::new(&py);
            c.arg(&script)
                .args(["--nup"])
                .arg(&src)
                .args(["--tid", tid, "--part", part, "--out"])
                .arg(&dir)
                .env("PYTHONUNBUFFERED", "1")
                .env("PYTHONIOENCODING", "utf-8")
                .stdin(std::process::Stdio::null());
            setup::host_env(&mut c);
            #[cfg(windows)]
            {
                use std::os::windows::process::CommandExt;
                c.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
            }
            let o = c.output().map_err(|e| format!("cannot start {}: {e}", py.display()))?;
            if !o.status.success() {
                let err = String::from_utf8_lossy(&o.stderr);
                let outp = String::from_utf8_lossy(&o.stdout);
                let tail: Vec<&str> = err.lines().chain(outp.lines()).filter(|l| !l.trim().is_empty()).collect();
                let tail = tail.iter().rev().take(3).rev().cloned().collect::<Vec<_>>().join(" | ");
                return Err(format!("Unpacking {rel} from the .nup failed (exit {}): {tail}", o.status.code().unwrap_or(-1)));
            }
            let _ = fs::remove_file(&marker);
        }
        let _ = emitter.emit("nup-progress", NupProgress { done: total, total, file: String::new() });
        Ok(dump::fwd(&out))
    })
    .await
    .map_err(|e| e.to_string())?
}

#[tauri::command]
fn validate_dump(app: AppHandle, path: String) -> Result<dump::DumpReport, String> {
    Ok(dump::scan(&path, &builds_of(&need_repo(&load_config(&app))?)))
}

#[tauri::command]
fn save_dump(app: AppHandle, path: String) -> Result<dump::DumpReport, String> {
    let mut cfg = load_config(&app);
    let report = dump::scan(&path, &builds_of(&need_repo(&cfg)?));
    if report.chosen.is_none() {
        return Err(report.errors.join(" "));
    }
    cfg.dump_dir = report.path.clone();
    save_config(app, cfg)?;
    Ok(report)
}

#[tauri::command]
fn read_settings(app: AppHandle) -> Result<settings::SettingsDump, String> {
    let cfg = load_config(&app);
    Ok(settings::read(&game_dir_of(&cfg, &need_repo(&cfg)?)))
}

#[tauri::command]
fn write_settings(app: AppHandle, edits: Vec<settings::Edit>) -> Result<(), String> {
    let cfg = load_config(&app);
    settings::apply(&game_dir_of(&cfg, &need_repo(&cfg)?), &edits)
}

/// What one upscaler / frame generation feature finds (Settings): `found` only when every file it needs is in one folder.
#[derive(Serialize)]
struct FeatureFiles {
    found: bool,
    /// the folder the game will use (found), or the files missing and where they were looked for
    detail: String,
}

#[derive(Serialize)]
struct UpscalerFiles {
    fsr_upscaling: FeatureFiles,
    fsr_framegen: FeatureFiles,
    dlss: FeatureFiles,
    dlss_framegen: FeatureFiles,
}

/// The folders the game searches (temporal_ffx.cpp, temporal_dlss.cpp, framegen_ffx.cpp): the setting's folder (a file in it counts), then
/// `upscalers/<sub>` next to the game, next to the launcher and in the run folder.
fn upscaler_dirs(setting: &str, sub: &str, game: &Path, exe: &Path) -> Vec<PathBuf> {
    let mut v: Vec<PathBuf> = Vec::new();
    let s = setting.trim();
    if !s.is_empty() {
        let p = PathBuf::from(s);
        v.push(if p.is_file() { p.parent().map(|d| d.to_path_buf()).unwrap_or(p) } else { p });
    }
    for base in [exe.parent().map(|d| d.to_path_buf()).unwrap_or_default(), exe_dir(), game.to_path_buf()] {
        let d = base.join("upscalers").join(sub);
        if !v.contains(&d) {
            v.push(d);
        }
    }
    v
}

fn files_in(dirs: &[PathBuf], sets: &[&[&str]], what: &str) -> FeatureFiles {
    for d in dirs {
        for set in sets {
            if set.iter().all(|f| d.join(f).is_file()) {
                return FeatureFiles { found: true, detail: dump::fwd(d) };
            }
        }
    }
    // the first folder holding any of the files says which ones it lacks
    for d in dirs {
        let set = sets[0];
        let have: Vec<&str> = set.iter().copied().filter(|f| d.join(f).is_file()).collect();
        if !have.is_empty() {
            let lack: Vec<&str> = set.iter().copied().filter(|f| !d.join(f).is_file()).collect();
            return FeatureFiles { found: false, detail: format!("{} lacks {}", dump::fwd(d), lack.join(", ")) };
        }
    }
    FeatureFiles { found: false, detail: format!("{} not found in {}", what, dirs.iter().map(|d| dump::fwd(d)).collect::<Vec<_>>().join(", ")) }
}

#[tauri::command]
fn upscaler_files(app: AppHandle, fsr_dir: String, dlss_dir: String) -> Result<UpscalerFiles, String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let game = game_dir_of(&cfg, &repo);
    let exe = if package_tools().is_some() { game.join("xc3_boot.exe") } else { setup::exe_path(&repo) };
    let mut fsr = upscaler_dirs(&fsr_dir, "fsr3", &game, &exe);
    for d in upscaler_dirs(&fsr_dir, "fsr", &game, &exe) {
        if !fsr.contains(&d) {
            fsr.push(d);
        }
    }
    // Streamline: the game takes the setting's folder, else the first default folder holding sl.interposer.dll, and needs every file there
    let sl = upscaler_dirs(&dlss_dir, "streamline", &game, &exe);
    let sl_pick: Vec<PathBuf> = if !dlss_dir.trim().is_empty() {
        sl[..1].to_vec()
    } else {
        sl.iter().find(|d| d.join("sl.interposer.dll").is_file()).cloned().map(|d| vec![d]).unwrap_or(sl.clone())
    };
    const DLSS: [&str; 4] = ["sl.interposer.dll", "sl.common.dll", "sl.dlss.dll", "nvngx_dlss.dll"];
    const DLSS_G: [&str; 9] =
        ["sl.interposer.dll", "sl.common.dll", "sl.dlss.dll", "nvngx_dlss.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll", "NvLowLatencyVk.dll"];
    Ok(UpscalerFiles {
        fsr_upscaling: files_in(&fsr, &[&["amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"], &["amd_fidelityfx_vk.dll"]], "amd_fidelityfx_loader_vk.dll and amd_fidelityfx_upscaler_vk.dll"),
        fsr_framegen: files_in(&fsr, &[&["amd_fidelityfx_vk.dll"]], "amd_fidelityfx_vk.dll (FidelityFX SDK v1.1.4)"),
        dlss: files_in(&sl_pick, &[&DLSS], "the Streamline files"),
        dlss_framegen: files_in(&sl_pick, &[&DLSS_G], "the Streamline frame generation files"),
    })
}

#[derive(Serialize)]
struct SetupStatus {
    progress: setup::Progress,
    steps: Vec<setup::StepState>,
    complete: bool,
    /// true when an existing build is out of sync with the updated package's manifest inputs or runtime DLLs
    upgrade_needed: bool,
    upgrade_reason: String,
    tools: Vec<setup::Tool>,
    log: Vec<String>,
    jobs: usize,
    /// running from the release package (no build tools needed)
    package: bool,
    /// why this PC's processor cannot run the compiled game (missing CMPXCHG16B / SSE4.2 / POPCNT), if it cannot
    cpu_problem: Option<String>,
    /// set when this processor gets the compatible build of the game code (no FMA3: cpu.rs)
    cpu_note: Option<String>,
}

#[tauri::command]
async fn setup_status(app: AppHandle) -> SetupStatus {
    let state = app.state::<Arc<setup::Shared>>();
    let cfg = load_config(&app);
    let mut progress = state.progress.lock().unwrap().clone();
    if progress.state.is_empty() {
        progress.state = "idle".into();
    }
    let log: Vec<String> = state.log.lock().unwrap().iter().cloned().collect();
    let jobs = jobs_of(&cfg);
    let package = package_tools().is_some();
    let fallback_progress = progress.clone();
    let fallback_log = log.clone();
    tauri::async_runtime::spawn_blocking(move || {
        let running = (progress.state == "running").then(|| progress.step.clone());
        let resolved = paths(&cfg).ok();
        let gate = match &resolved {
            Some(p) if running.is_none() => setup::manifest_gate(p),
            _ => setup::ManifestGate::default(),
        };
        let steps = resolved.as_ref().map(|p| setup::steps_with_gate(p, running.as_deref(), &gate)).unwrap_or_default();
        SetupStatus {
            complete: !steps.is_empty() && steps.iter().all(|s| s.state == "done") && gate.ok,
            upgrade_needed: gate.upgrade_needed,
            upgrade_reason: gate.reason,
            steps,
            progress,
            tools: setup::check_tools(package),
            package,
            cpu_problem: cpu::check(),
            cpu_note: cpu::note(),
            log,
            jobs,
        }
    })
    .await
    .unwrap_or_else(|_| SetupStatus {
        progress: fallback_progress,
        steps: Vec::new(),
        complete: false,
        upgrade_needed: false,
        upgrade_reason: String::new(),
        tools: Vec::new(),
        log: fallback_log,
        jobs,
        package,
        cpu_problem: cpu::check(),
        cpu_note: cpu::note(),
    })
}

#[tauri::command]
fn start_setup(app: AppHandle, state: State<Arc<setup::Shared>>) -> Result<(), String> {
    if let Some(why) = cpu::check() {
        return Err(why);
    }
    let cfg = load_config(&app);
    let p = paths(&cfg)?;
    {
        let mut pr = state.progress.lock().unwrap();
        if pr.state == "running" {
            return Err("Setup is already running.".into());
        }
        *pr = setup::Progress { state: "running".into(), step: "python".into(), message: "Starting...".into(), ..Default::default() };
    }
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    let jobs = jobs_of(&cfg);
    std::thread::spawn(move || {
        let a1 = app.clone();
        let a2 = app.clone();
        let emit = move |p: setup::Progress| {
            let _ = a1.emit("setup-status", p);
        };
        let emit_log = move |lines: Vec<String>| {
            let _ = a2.emit("setup-log", lines);
        };
        let end = setup::run(&shared, &p, jobs, &emit, &emit_log);
        let _ = app.emit("setup-status", end);
    });
    Ok(())
}

#[tauri::command]
fn cancel_setup(state: State<Arc<setup::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
    setup::kill_tree(state.pid.load(Ordering::SeqCst));
}

#[tauri::command]
fn play(app: AppHandle) -> Result<(), String> {
    start_play(&app, false)
}

fn start_play(app: &AppHandle, close_on_exit: bool) -> Result<(), String> {
    if app.state::<Arc<setup::Shared>>().progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Wait for it or pause it first.".into());
    }
    let cfg = load_config(app);
    let p = paths(&cfg)?;
    if !setup::complete(&p) {
        let gate = setup::manifest_gate(&p);
        if gate.upgrade_needed {
            return Err(if gate.reason.is_empty() {
                "Upgrade is not finished: open Setup and press Finish upgrade.".into()
            } else {
                format!("Upgrade is not finished ({}): open Setup and press Finish upgrade.", gate.reason)
            });
        }
        return Err("Setup is not finished: open Setup and press Set up.".into());
    }
    settings::ensure_play_paths(&p.game_dir, &p)?;
    play::start(app, &p, &exe_dir(), cfg.minimize_on_play, &cfg.runner, close_on_exit)
}

#[tauri::command]
fn game_status(state: State<play::PlayState>) -> play::Status {
    state.0.lock().unwrap().clone()
}

#[tauri::command]
fn open_game_file(app: AppHandle, name: String) -> Result<(), String> {
    if !play::REPORT_FILES.contains(&name.as_str()) {
        return Err("That file cannot be opened from here.".into());
    }
    let cfg = load_config(&app);
    let path = game_dir_of(&cfg, &need_repo(&cfg)?).join(&name);
    if !path.is_file() {
        return Err(format!("{name} does not exist."));
    }
    play::open_with_shell(&path)
}

#[tauri::command]
fn open_game_dir(app: AppHandle) -> Result<(), String> {
    let cfg = load_config(&app);
    let dir = game_dir_of(&cfg, &need_repo(&cfg)?);
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    play::open_with_shell(&dir)
}

#[tauri::command]
fn open_setup_log(app: AppHandle) -> Result<(), String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let log = if package_tools().is_some() { game_dir_of(&cfg, &repo).join("setup.log") } else { repo.join("work").join("setup.log") };
    if !log.is_file() {
        return Err("There is no setup log yet.".into());
    }
    play::open_with_shell(&log)
}

/// The folder the game is started from: the DLSS files go to upscalers/streamline there (streamline.rs).
fn game_run_dir(app: &AppHandle) -> Result<PathBuf, String> {
    let cfg = load_config(app);
    let repo = need_repo(&cfg)?;
    let game = game_dir_of(&cfg, &repo);
    let exe = if package_tools().is_some() { game.join("xc3_boot.exe") } else { setup::exe_path(&repo) };
    Ok(exe.parent().map(|d| d.to_path_buf()).unwrap_or(game))
}

#[derive(Serialize)]
struct UpscalerDownloadInfo {
    #[serde(flatten)]
    manifest: streamline::DownloadManifest,
    dest: String,
}

#[tauri::command]
fn upscaler_download_manifest(app: AppHandle, kind: String) -> Result<UpscalerDownloadInfo, String> {
    let game_dir = game_run_dir(&app)?;
    match kind.as_str() {
        "dlss" => Ok(UpscalerDownloadInfo {
            manifest: streamline::manifest(),
            dest: dump::fwd(&streamline::dest(&game_dir)),
        }),
        "fsr" => Ok(UpscalerDownloadInfo {
            manifest: fsr::manifest(),
            dest: dump::fwd(&fsr::dest(&game_dir)),
        }),
        _ => Err(format!("unknown upscaler download kind: {kind}")),
    }
}

#[tauri::command]
fn dlss_download_status(state: State<Arc<streamline::Shared>>) -> streamline::Status {
    let mut s = state.status.lock().unwrap().clone();
    if s.state.is_empty() {
        s.state = "idle".into();
    }
    s
}

/// Downloads NVIDIA's Streamline SDK release and installs the DLSS files (streamline.rs); progress through dlss_download_status.
#[tauri::command]
fn start_dlss_download(app: AppHandle, state: State<Arc<streamline::Shared>>, play_state: State<play::PlayState>, confirmed: bool) -> Result<(), String> {
    if !confirmed {
        return Err("Download requires explicit user confirmation.".into());
    }
    if play_state.0.lock().unwrap().state == "running" {
        return Err("The game is running. Close it first: it keeps the DLSS files open.".into());
    }
    let game_dir = game_run_dir(&app)?;
    {
        let mut s = state.status.lock().unwrap();
        if s.state == "running" {
            return Err("The DLSS download is already running.".into());
        }
        *s = streamline::Status { state: "running".into(), phase: "download".into(), message: "Starting".into(), ..Default::default() };
    }
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    std::thread::spawn(move || {
        let run = streamline::Run { shared: &shared, game_dir };
        let end = match run.run() {
            Ok(s) => s,
            Err(e) => streamline::Status { state: "error".into(), message: e, ..Default::default() },
        };
        *shared.status.lock().unwrap() = end;
    });
    Ok(())
}

#[tauri::command]
fn cancel_dlss_download(state: State<Arc<streamline::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
}

#[tauri::command]
fn fsr_download_status(state: State<'_, Arc<fsr::Shared>>) -> streamline::Status {
    let mut s = state.status.lock().unwrap().clone();
    if s.state.is_empty() {
        s.state = "idle".into();
    }
    s
}

/// Downloads AMD's signed FidelityFX SDK DLLs (v2.4.0 + v1.1.4) directly from GPUOpen's official GitHub tags.
#[tauri::command]
fn start_fsr_download(app: AppHandle, state: State<'_, Arc<fsr::Shared>>, play_state: State<play::PlayState>, confirmed: bool) -> Result<(), String> {
    if !confirmed {
        return Err("Download requires explicit user confirmation.".into());
    }
    if play_state.0.lock().unwrap().state == "running" {
        return Err("The game is running. Close it first: it keeps the FSR files open.".into());
    }
    let game_dir = game_run_dir(&app)?;
    {
        let mut s = state.status.lock().unwrap();
        if s.state == "running" {
            return Err("The FSR download is already running.".into());
        }
        *s = streamline::Status { state: "running".into(), phase: "download".into(), message: "Starting".into(), ..Default::default() };
    }
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    std::thread::spawn(move || {
        let run = fsr::Run { shared: &shared, game_dir };
        let end = match run.run() {
            Ok(s) => s,
            Err(e) => streamline::Status { state: "error".into(), message: e, ..Default::default() },
        };
        *shared.status.lock().unwrap() = end;
    });
    Ok(())
}

#[tauri::command]
fn cancel_fsr_download(state: State<'_, Arc<fsr::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
}

fn play_on_start(args: impl IntoIterator<Item = impl AsRef<std::ffi::OsStr>>) -> bool {
    let args: Vec<_> = args.into_iter().collect();
    args.iter().any(|arg| arg.as_ref() == "--play")
}

#[tauri::command]
async fn check_update(app: AppHandle) -> Result<update::Check, String> {
    // XC3_LAUNCHER_PRETEND_VERSION: test the update path against the published release from an older-looking launcher
    let current = std::env::var("XC3_LAUNCHER_PRETEND_VERSION").ok().filter(|v| update::parse_version(v).is_some()).unwrap_or_else(|| update::BUILD_ID.map(String::from).unwrap_or_else(|| app.package_info().version.to_string()));
    let package = package_tools().is_some();
    tauri::async_runtime::spawn_blocking(move || update::check(&current, package)).await.map_err(|e| e.to_string())?
}

#[tauri::command]
fn update_status(state: State<Arc<update::Shared>>) -> update::Status {
    let mut s = state.status.lock().unwrap().clone();
    if s.state.is_empty() {
        s.state = "idle".into();
    }
    s
}

#[tauri::command]
fn start_update(
    app: AppHandle,
    state: State<Arc<update::Shared>>,
    setup_state: State<Arc<setup::Shared>>,
    play_state: State<play::PlayState>,
    release: update::Release,
) -> Result<(), String> {
    if package_tools().is_none() {
        return Err("Updates are for the release package. In a checkout, use git.".into());
    }
    if release.asset_url.is_empty() {
        return Err(format!("Release {} has no package for this system yet.", release.version));
    }
    if setup_state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Wait for it or pause it first.".into());
    }
    if play_state.0.lock().unwrap().state == "running" {
        return Err("The game is running. Close it first.".into());
    }
    {
        let mut s = state.status.lock().unwrap();
        if s.state == "running" {
            return Err("An update is already running.".into());
        }
        *s = update::Status { state: "running".into(), phase: "download".into(), message: "Starting".into(), version: release.version.clone(), ..Default::default() };
    }
    let cfg = load_config(&app);
    let install = exe_dir();
    let game_dir = repo_of(&cfg).map(|r| game_dir_of(&cfg, &r)).unwrap_or_else(|| install.clone());
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    std::thread::spawn(move || {
        let a = app.clone();
        let emit = move |s: update::Status| {
            let _ = a.emit("update-status", s);
        };
        let run = update::Run { shared: &shared, install, game_dir, emit: &emit };
        let end = match run.run(&release) {
            Ok(s) => s,
            Err(e) => update::Status { state: "error".into(), message: e, version: release.version.clone(), ..Default::default() },
        };
        *shared.status.lock().unwrap() = end.clone();
        let _ = app.emit("update-status", end);
    });
    Ok(())
}

#[tauri::command]
fn cancel_update(state: State<Arc<update::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
}

/// Starts the (new) launcher from the install folder and closes this one.
#[tauri::command]
fn restart_launcher(app: AppHandle) -> Result<(), String> {
    let exe = match std::env::var_os("APPIMAGE") {
        Some(a) if !cfg!(windows) => PathBuf::from(a),
        _ => exe_dir().join(if cfg!(windows) { "xc3-launcher.exe" } else { "xc3-launcher" }),
    };
    let mut c = std::process::Command::new(&exe);
    setup::host_env(&mut c); // not this AppImage's environment: its mount goes away when this launcher exits
    c.current_dir(exe_dir()).spawn().map_err(|e| format!("cannot start {}: {e}", exe.display()))?;
    app.exit(0);
    Ok(())
}

fn main() {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    let play_on_start = cfg!(windows) && play_on_start(&args);
    // #92 phase 2: a package install keeps its program files in <install>/app. An install from before that (or a zip
    // unpacked by hand) still has them flat: the engine moves them once, here, before anything reads a path. A failure
    // only logs and the launcher runs in the flat layout.
    let layout = ensure_layout(&exe_dir());
    if layout.migrated {
        eprintln!("[layout] the package's program files are in {} now ({})", crate::dump::fwd(&layout.payload), layout.note);
    } else if !layout.note.is_empty() {
        eprintln!("[layout] staying in the flat layout: {}", layout.note);
    }
    if package_tools().is_some() {
        update::cleanup(&exe_dir());
    }
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(play::PlayState::default())
        .manage(Arc::new(setup::Shared::default()))
        .manage(Arc::new(update::Shared::default()))
        .manage(Arc::new(streamline::Shared::default()))
        .manage(Arc::new(fsr::Shared::default()))
        .setup(move |app| {
            if play_on_start {
                if let Err(error) = start_play(app.handle(), true) {
                    app.dialog()
                        .message(error)
                        .title("Could not start Xenoblade Chronicles 3 Recomp")
                        .kind(tauri_plugin_dialog::MessageDialogKind::Error)
                        .show(|_| {});
                }
            }
            Ok(())
        })
        .on_window_event(|window, event| {
            // closing the window pauses a running setup rather than leaving its compilers behind
            if let tauri::WindowEvent::Destroyed = event {
                let st = window.state::<Arc<setup::Shared>>();
                st.cancel.store(true, Ordering::SeqCst);
                setup::kill_tree(st.pid.load(Ordering::SeqCst));
            }
        })
        .invoke_handler(tauri::generate_handler![
            get_config,
            check_update,
            update_status,
            start_update,
            cancel_update,
            restart_launcher,
            save_config,
            get_overview,
            pick_folder,
            pick_nup,
            import_nup,
            validate_dump,
            save_dump,
            read_settings,
            write_settings,
            upscaler_files,
            setup_status,
            start_setup,
            cancel_setup,
            play,
            game_status,
            open_game_file,
            open_game_dir,
            open_setup_log,
            upscaler_download_manifest,
            dlss_download_status,
            start_dlss_download,
            cancel_dlss_download,
            fsr_download_status,
            start_fsr_download,
            cancel_fsr_download,
            locale::list_locales,
            locale::read_locale,
        ])
        .run(tauri::generate_context!())
        .expect("error while running the launcher");
}
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn play_argument_starts_the_game_directly() {
        assert!(!play_on_start(["--help"]));
        assert!(play_on_start(["--play"]));
    }

    fn tmp_root(name: &str) -> PathBuf {
        let root = std::env::temp_dir().join(format!("xc3-layout-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();
        root
    }

    #[test]
    fn layout_migration_is_idempotent_when_app_is_ready() {
        // an install that has already been migrated, with some flat folders left next to it. Not a complete flat payload
        // (no tools/python), so the two-layout comparison does not apply and this is the plain early return.
        let root = tmp_root("ready");
        for d in ["runtime", "tools", "engine", "xc3", "third_party"] {
            fs::create_dir_all(root.join("app").join(d)).unwrap();
            fs::create_dir_all(root.join(d)).unwrap();
        }
        fs::create_dir_all(root.join("app/tools/python")).unwrap();
        fs::write(root.join("app/tools/python/python.exe"), b"x").unwrap();
        fs::write(root.join("runtime/xc3_rt.dll"), b"flat copy").unwrap();

        let layout = ensure_layout(&root);
        assert_eq!(layout.payload, app_dir(&root));
        assert!(!layout.migrated, "nothing to do: the engine is not started again");
        assert!(layout.note.is_empty(), "and nothing is logged");
        assert_eq!(payload_root(&root), app_dir(&root));
        // nothing was moved or deleted
        assert!(root.join("runtime/xc3_rt.dll").is_file());
        assert!(root.join("tools").is_dir());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn payload_root_accepts_the_linux_interpreter() {
        let root = tmp_root("linux");
        let app = app_dir(&root);
        std::fs::create_dir_all(app.join("tools/python/bin")).unwrap();
        assert_eq!(payload_root(&root), root, "an app/ with no interpreter is not a payload root yet");

        // a Linux package keeps its interpreter in tools/python/bin/python3 (PACKAGE.2, setup::package_python)
        std::fs::write(app.join("tools/python/bin/python3"), b"x").unwrap();
        assert_eq!(payload_root(&root), app);
        assert_eq!(payload_python(&app).unwrap(), app.join("tools/python/bin/python3"));

        // the Windows one wins where a payload carries both
        std::fs::write(app.join("tools/python/python.exe"), b"x").unwrap();
        assert_eq!(payload_python(&app).unwrap(), app.join("tools/python/python.exe"));

        // a flat install stays its own payload root, and its interpreter is still what package_tools() goes by
        let flat = tmp_root("linux-flat");
        std::fs::create_dir_all(flat.join("tools/python/bin")).unwrap();
        std::fs::write(flat.join("tools/python/bin/python3"), b"x").unwrap();
        assert_eq!(payload_root(&flat), flat, "there is no app/ to use: the payload is at the root");
        assert_eq!(payload_python(&flat).unwrap(), flat.join("tools/python/bin/python3"));
        let _ = fs::remove_dir_all(&root);
        let _ = fs::remove_dir_all(&flat);
    }

    #[test]
    fn layout_migration_failure_leaves_the_flat_install_alone() {
        // a flat install whose interpreter cannot be started (a half-copied or broken payload): the launcher must run in
        // the flat layout instead of failing to start
        let root = tmp_root("broken");
        fs::create_dir_all(root.join("tools/python")).unwrap();
        fs::write(root.join("tools/python/python.exe"), b"not an executable").unwrap();
        fs::create_dir_all(root.join("engine")).unwrap();
        fs::write(root.join("engine/xc3_setup.py"), b"print('hi')").unwrap();
        fs::create_dir_all(root.join("runtime")).unwrap();
        fs::write(root.join("runtime/xc3_rt.dll"), b"rt").unwrap();

        let layout = ensure_layout(&root);
        assert_eq!(layout.payload, root, "the flat layout stays the payload root");
        assert!(!layout.migrated);
        assert!(!layout.note.is_empty(), "the reason is logged, not shown");
        // nothing was moved or deleted
        assert!(root.join("tools/python/python.exe").is_file());
        assert!(root.join("runtime/xc3_rt.dll").is_file());
        assert!(!root.join("app").join("runtime").exists());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn migrate_layout_reports_a_failure_instead_of_panicking() {
        let root = tmp_root("noanswer");
        fs::create_dir_all(root.join("engine")).unwrap();
        fs::write(root.join("engine/xc3_setup.py"), b"pass").unwrap();
        let exe = std::env::current_exe().unwrap();
        // a real process that gives no usable answer: it starts, but not as the engine
        let err = migrate_layout(&root, &exe).unwrap_err();
        assert!(!err.is_empty());
        // no engine script at all
        assert!(migrate_layout(&root.join("nowhere"), &exe).is_err());

        // the JSON contract of --migrate-layout
        let ok = parse_migrate_report(r#"{"repo":"C:/g","app":"C:/g/app","moved":["runtime","tools"],"ok":true}"#).unwrap();
        assert!(ok.ok);
        assert_eq!(ok.moved, ["runtime", "tools"]);
        let flat = parse_migrate_report(r#"{"repo":"C:/g","app":"C:/g","moved":[],"ok":false,"reason":"not a release package"}"#).unwrap();
        assert!(!flat.ok);
        assert_eq!(flat.reason, "not a release package", "the engine's reason goes into the log");
        assert!(!parse_migrate_report(r#"{"ok":false,"moved":[]}"#).unwrap().ok);
        assert!(parse_migrate_report("not json").is_none());
        assert!(parse_migrate_report("").is_none());
        let _ = fs::remove_dir_all(&root);
    }

    // ---- #92 phase 2, L1: a zip unpacked by hand leaves two complete payloads ------------------------------------

    /// A complete payload under `dir`: the interpreter payload_python() probes, the runtime DLL drop_flat_payload()
    /// insists on, and the engine script a migration needs. `version` writes PAYLOAD-VERSION when given.
    fn put_payload(dir: &Path, version: Option<&str>) {
        for d in payload::PAYLOAD_DIRS {
            fs::create_dir_all(dir.join(d)).unwrap();
        }
        fs::create_dir_all(dir.join("tools/python")).unwrap();
        fs::write(dir.join("tools/python/python.exe"), b"x").unwrap();
        fs::write(dir.join("runtime/xc3_rt.dll"), b"rt").unwrap();
        fs::write(dir.join("engine/xc3_setup.py"), b"pass").unwrap();
        if let Some(v) = version {
            fs::write(dir.join("PAYLOAD-VERSION"), v).unwrap();
        }
    }

    /// The marker the engine's migration writes.
    fn put_app_marker(app: &Path, version: &str) {
        fs::write(app.join(".payload"), format!(r#"{{"version":"{version}","written":"2026-01-01T00:00:00Z","from":"flat"}}"#)).unwrap();
    }

    /// What the engine's --migrate-layout does, without an interpreter to run it with: move the five payload folders in.
    fn fake_migrate(root: &Path, _python: &Path) -> Result<MigrateReport, String> {
        let app = app_dir(root);
        fs::create_dir_all(&app).map_err(|e| e.to_string())?;
        let mut moved = Vec::new();
        for name in payload::PAYLOAD_DIRS {
            let src = root.join(name);
            if src.is_dir() && !app.join(name).exists() {
                fs::rename(&src, app.join(name)).map_err(|e| e.to_string())?;
                moved.push(name.to_string());
            }
        }
        Ok(MigrateReport { moved, ok: true, reason: String::new() })
    }

    fn fake_migrate_fails(_root: &Path, _python: &Path) -> Result<MigrateReport, String> {
        Err("the engine refused to move the payload".to_string())
    }

    /// The files a migration or a replacement must never touch: the player's own folders at the root.
    fn put_player_files(root: &Path) {
        for d in ["shader_cache", "save", "build", "fonts", "licenses"] {
            fs::create_dir_all(root.join(d)).unwrap();
            fs::write(root.join(d).join("keep"), b"k").unwrap();
        }
    }

    fn assert_player_files(root: &Path) {
        for d in ["shader_cache", "save", "build", "fonts", "licenses"] {
            assert!(root.join(d).join("keep").is_file(), "{d}/ is the player's and must never be deleted");
        }
    }

    #[test]
    fn version_cmp_follows_the_marker_contract() {
        use std::cmp::Ordering;
        assert_eq!(version_cmp("0.3.1", "0.3.1"), Some(Ordering::Equal));
        assert_eq!(version_cmp(" 0.3.1\n", "0.3.1"), Some(Ordering::Equal), "trimmed");
        assert_eq!(version_cmp("0.3.2", "0.3.1"), Some(Ordering::Greater));
        assert_eq!(version_cmp("0.3.1", "0.3.2"), Some(Ordering::Less));
        assert_eq!(version_cmp("0.10", "0.9"), Some(Ordering::Greater), "numeric, not lexical");
        // a segment the other side does not have counts as 0
        assert_eq!(version_cmp("1.2", "1.2.0"), Some(Ordering::Equal));
        assert_eq!(version_cmp("1.2.1", "1.2"), Some(Ordering::Greater));
        assert_eq!(version_cmp("1", "1.0.0.0"), Some(Ordering::Equal));
        assert_eq!(version_cmp("1.2", "1.2.0.0.1"), Some(Ordering::Less));
        // a suffix after the digits is ignored
        assert_eq!(version_cmp("0.3.1-beta", "0.3.1"), Some(Ordering::Equal));
        assert_eq!(version_cmp("0.3.2-rc1", "0.3.1"), Some(Ordering::Greater));
        // no leading digit anywhere -> the whole version is incomparable
        for bad in ["", " ", "unknown", "dev", "v0.3.1", "0.3.x", "0..1", "0.3.-1"] {
            assert_eq!(version_cmp(bad, "0.3.1"), None, "{bad:?} must be incomparable");
            assert_eq!(version_cmp("0.3.1", bad), None, "{bad:?} must be incomparable");
        }
        // a segment too large for a u32 fails closed instead of wrapping
        assert_eq!(version_cmp("0.4294967296", "0.3.1"), None);
    }

    #[test]
    fn the_version_markers_are_read_the_way_they_are_written() {
        let root = tmp_root("markers");
        assert_eq!(read_package_version(&root), None, "no marker: older than this feature");
        fs::write(root.join("PAYLOAD-VERSION"), b"0.3.2\n").unwrap();
        assert_eq!(read_package_version(&root).as_deref(), Some("0.3.2"), "trimmed");
        fs::write(root.join("PAYLOAD-VERSION"), b"   \n").unwrap();
        assert_eq!(read_package_version(&root), None, "empty counts as missing");
        fs::write(root.join("PAYLOAD-VERSION"), b"unknown\n").unwrap();
        assert_eq!(read_package_version(&root).as_deref(), Some("unknown"), "kept: version_cmp decides what it means");

        let app = app_dir(&root);
        fs::create_dir_all(&app).unwrap();
        assert_eq!(read_app_version(&app), None);
        // a marker with another `from`
        fs::write(app.join(".payload"), br#"{"version":"0.3.2","written":"2026-01-01T00:00:00Z","from":"update"}"#).unwrap();
        assert_eq!(read_app_version(&app).as_deref(), Some("0.3.2"));
        // the exact shape the engine's write_payload_marker leaves: sorted keys, spaces, a trailing newline
        fs::write(app.join(".payload"), b"{\"from\": \"flat\", \"version\": \"0.3.2\", \"written\": \"2026-11-29T05:12:34Z\"}\n").unwrap();
        assert_eq!(read_app_version(&app).as_deref(), Some("0.3.2"), "the engine's own JSON reads the same");
        // a marker with only the version still reads; empty and broken ones do not
        fs::write(app.join(".payload"), br#"{"version":"0.3.1"}"#).unwrap();
        assert_eq!(read_app_version(&app).as_deref(), Some("0.3.1"));
        fs::write(app.join(".payload"), br#"{"version":"","from":"flat"}"#).unwrap();
        assert_eq!(read_app_version(&app), None);
        fs::write(app.join(".payload"), b"not json").unwrap();
        assert_eq!(read_app_version(&app), None);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn the_two_layout_decision_is_the_contract_matrix() {
        use TwoLayouts::{DropFlat, ReplaceApp};
        // no PAYLOAD-VERSION at the root: the root copy was built before the marker, so it is the older one
        assert_eq!(two_layouts(None, None), DropFlat);
        assert_eq!(two_layouts(None, Some("0.3.1")), DropFlat);
        // a root copy with a version against an app/ without one: the root copy is the newer one
        assert_eq!(two_layouts(Some("0.3.1"), None), ReplaceApp);
        assert_eq!(two_layouts(Some("unknown"), None), ReplaceApp);
        // both: only strictly greater wins; equal, older and incomparable all drop the root copy
        assert_eq!(two_layouts(Some("0.3.2"), Some("0.3.1")), ReplaceApp);
        assert_eq!(two_layouts(Some("0.3.1"), Some("0.3.1")), DropFlat);
        assert_eq!(two_layouts(Some("0.3.1"), Some("0.3.2")), DropFlat);
        assert_eq!(two_layouts(Some("unknown"), Some("0.3.1")), DropFlat);
        assert_eq!(two_layouts(Some("0.3.1"), Some("unknown")), DropFlat);
    }

    #[test]
    fn a_newer_root_copy_replaces_app() {
        let root = tmp_root("both-replace");
        put_payload(&root, Some("0.3.2\n"));
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        fs::write(app.join("runtime/xc3_rt.dll"), b"old rt").unwrap();
        fs::write(app.join("runtime/only-in-old"), b"old").unwrap();
        put_player_files(&root);

        let layout = ensure_layout_with(&root, fake_migrate);
        assert_eq!(layout.payload, app);
        assert!(layout.migrated, "the newer copy was moved in, so main() logs it");
        assert_eq!(fs::read(app.join("runtime/xc3_rt.dll")).unwrap(), b"rt", "app/ holds the new payload now");
        assert!(!app.join("runtime/only-in-old").exists(), "the old payload is gone, not mixed in");
        assert!(!root.join("tools").exists(), "the flat payload moved into app/");
        assert_player_files(&root);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_root_copy_without_a_version_is_dropped() {
        let root = tmp_root("both-drop-none");
        put_payload(&root, None);
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        fs::write(app.join("runtime/xc3_rt.dll"), b"old rt").unwrap();
        put_player_files(&root);

        let layout = ensure_layout_with(&root, fake_migrate);
        assert_eq!(layout.payload, app);
        assert!(!layout.migrated, "nothing was migrated: the older root copy only went away");
        for d in payload::PAYLOAD_DIRS {
            assert!(!root.join(d).exists(), "the older flat {d} is dropped");
        }
        assert_eq!(fs::read(app.join("runtime/xc3_rt.dll")).unwrap(), b"old rt", "app/ is untouched");
        assert_player_files(&root);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn an_older_equal_or_incomparable_root_copy_is_dropped() {
        for (root_v, app_v) in [("0.3.1", "0.3.2"), ("0.3.1", "0.3.1"), ("unknown", "0.3.1")] {
            let root = tmp_root(&format!("both-drop-{root_v}-{app_v}"));
            put_payload(&root, Some(root_v));
            let app = app_dir(&root);
            put_payload(&app, None);
            put_app_marker(&app, app_v);
            fs::write(app.join("runtime/xc3_rt.dll"), b"old rt").unwrap();
            put_player_files(&root);

            let layout = ensure_layout_with(&root, fake_migrate);
            assert_eq!(layout.payload, app, "root {root_v} vs app {app_v}");
            assert!(!layout.migrated);
            for d in payload::PAYLOAD_DIRS {
                assert!(!root.join(d).exists(), "root {root_v} vs app {app_v}: the flat {d} is dropped");
            }
            assert_eq!(fs::read(app.join("runtime/xc3_rt.dll")).unwrap(), b"old rt");
            assert_player_files(&root);
            let _ = fs::remove_dir_all(&root);
        }
    }

    #[test]
    fn a_root_copy_wins_over_an_app_without_a_marker() {
        // an install migrated by an engine that wrote no .payload: the root copy carries the only version there is
        let root = tmp_root("both-nomarker");
        put_payload(&root, Some("0.3.1"));
        let app = app_dir(&root);
        put_payload(&app, None);
        fs::write(app.join("runtime/xc3_rt.dll"), b"old rt").unwrap();
        put_player_files(&root);

        let layout = ensure_layout_with(&root, fake_migrate);
        assert_eq!(layout.payload, app);
        assert!(layout.migrated);
        assert_eq!(fs::read(app.join("runtime/xc3_rt.dll")).unwrap(), b"rt", "the root copy replaced the old payload");
        assert_player_files(&root);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_migration_in_flight_is_not_a_two_layout_question() {
        // a newer zip unpacked while app/.migrating is there: the marker wins, so nothing is compared or deleted
        let root = tmp_root("migrating");
        put_payload(&root, Some("0.9.9"));
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        fs::write(app.join(".migrating"), br#"{"moved":[]}"#).unwrap();

        let layout = ensure_layout_with(&root, fake_migrate);
        assert_eq!(layout.payload, app);
        assert!(!layout.migrated, "the marker only stops the comparison, it does not start a migration");
        assert!(root.join("tools/python/python.exe").is_file(), "the newer root copy is left alone, not dropped");
        assert!(root.join("runtime/xc3_rt.dll").is_file());
        assert!(app.join(".migrating").is_file(), "that marker belongs to the engine");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_migration_in_flight_is_resumed() {
        // killed between two renames: app/ holds part of the payload and the marker, the rest is still flat
        let root = tmp_root("migrating-resume");
        put_payload(&root, Some("0.3.2"));
        let app = app_dir(&root);
        fs::create_dir_all(app.join("runtime")).unwrap();
        fs::write(app.join("runtime/xc3_rt.dll"), b"rt").unwrap();
        fs::write(app.join(".migrating"), br#"{"moved":["runtime"]}"#).unwrap();

        let layout = ensure_layout_with(&root, fake_migrate);
        assert!(layout.migrated);
        assert_eq!(layout.payload, app);
        assert!(app.join("tools/python/python.exe").is_file(), "the rest of the payload finished moving");
        assert!(!root.join("tools").exists());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_failed_replacement_leaves_the_flat_install_running() {
        let root = tmp_root("replace-fails");
        put_payload(&root, Some("0.3.2"));
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        put_player_files(&root);

        let layout = ensure_layout_with(&root, fake_migrate_fails);
        assert_eq!(layout.payload, root, "the flat copy is the payload root again");
        assert!(!layout.migrated);
        assert!(!layout.note.is_empty(), "the reason is logged, not shown");
        assert!(!app.exists(), "app/ was taken down before the engine refused");
        assert!(root.join("tools/python/python.exe").is_file(), "the flat payload is untouched");
        assert!(root.join("runtime/xc3_rt.dll").is_file());
        assert_player_files(&root);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_newer_root_copy_that_cannot_be_migrated_does_not_take_app_down() {
        // a half-unpacked zip: tools/python is there, the engine script is not, so it is not a package that can be moved in
        let root = tmp_root("no-engine");
        put_payload(&root, Some("0.3.2"));
        fs::remove_file(root.join("engine/xc3_setup.py")).unwrap();
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        fs::write(app.join("runtime/xc3_rt.dll"), b"old rt").unwrap();

        let layout = ensure_layout_with(&root, fake_migrate);
        assert_eq!(layout.payload, app);
        assert!(!layout.migrated);
        assert!(app.join("runtime/xc3_rt.dll").is_file(), "the working app/ is still there");
        assert!(root.join("runtime/xc3_rt.dll").is_file(), "and the newer copy is left for the player to sort out");
        let _ = fs::remove_dir_all(&root);
    }

    /// A running program whose image is inside the folder: Windows cannot delete a mapped file, so removing that folder
    /// fails. 
    #[cfg(windows)]
    fn hold_image_in(dir: &Path) -> Option<std::process::Child> {
        let comspec = std::env::var_os("COMSPEC").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("cmd.exe"));
        fs::create_dir_all(dir).ok()?;
        let image = dir.join("held.exe");
        fs::copy(comspec, &image).ok()?;
        std::process::Command::new(&image)
            .args(["/d", "/c", "ping -n 20 127.0.0.1"])
            .stdin(std::process::Stdio::null())
            .stdout(std::process::Stdio::null())
            .stderr(std::process::Stdio::null())
            .spawn()
            .ok()
    }

    #[cfg(windows)]
    #[test]
    fn an_app_that_cannot_be_removed_leaves_the_flat_copy_running() {
        let root = tmp_root("replace-locked");
        put_payload(&root, Some("0.3.2"));
        let app = app_dir(&root);
        put_payload(&app, None);
        put_app_marker(&app, "0.3.1");
        let Some(mut held) = hold_image_in(&app.join("tools")) else {
            eprintln!("skipped: no helper program could be started");
            return;
        };
        let layout = ensure_layout_with(&root, fake_migrate);
        let _ = held.kill();
        let _ = held.wait();
        assert_eq!(layout.payload, root, "the flat copy runs");
        assert!(!layout.migrated);
        assert!(!layout.note.is_empty(), "the reason is logged, not shown");
        assert!(root.join("tools/python/python.exe").is_file(), "the flat payload was not touched");
        let _ = fs::remove_dir_all(&root);
    }
}
