// SPDX-License-Identifier: GPL-3.0-or-later
//! First-run setup. The launcher is only the view: tools/setup/xc3_setup.py (engine/xc3_setup.py in a package) does the work
//! on the player's PC, against the player's own game files, and writes only inside the install folder. The dump itself is only
//! read. The engine records its run in <install>/setup/status.json and its log in <install>/setup.log; this reads both back.
//!
//! Steps of the engine in a package: doctor, ingest (link exefs/romfs/dlc), lift (recompile the game code), link (xc3_boot.exe),
//! shaders (translate the game's shaders), done. A checkout adds `sources` and `runtime` (it builds the runtime itself).
//! Pause kills the running engine's process tree; the engine keeps finished steps, so Set up after a pause continues.

use serde::Serialize;
use std::collections::VecDeque;
use std::fs;
use std::io::{BufRead, BufReader, Read};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

pub const STEPS: [(&str, &str); 7] = [
    ("doctor", "Check this machine"),
    ("sources", "Fetch the build sources"),
    ("runtime", "Build the runtime"),
    ("ingest", "Read the game files"),
    ("lift", "Recompile the game code"),
    ("link", "Link the game"),
    ("done", "Finish"),
];

/// The steps a release package runs: the engine has nothing to fetch and no runtime to build there, because the
/// runtime and the compilers travel with it. Must match what xc3_setup.py reports in package mode.
pub const PACKAGE_STEP_IDS: [&str; 6] = ["doctor", "ingest", "lift", "link", "shaders", "done"];

fn step_title(id: &str) -> &'static str {
    match id {
        "doctor" => "Check this machine",
        "sources" => "Fetch the build sources",
        "runtime" => "Build the runtime",
        "ingest" => "Read the game files",
        "lift" => "Recompile the game code",
        "link" => "Link the game",
        "shaders" => "Translate the shaders",
        "done" => "Finish",
        _ => "Working",
    }
}

/// Every path the setup and Play use, derived from the checkout (or the release package), the dump and the run folder.
#[derive(Clone)]
pub struct Paths {
    /// the payload root: the checkout, or <install>/app in a package install (the folder holding tools/python, runtime/,
    /// engine/, xc3/ and third_party/). Holds the same value as `app`.
    pub repo: PathBuf,
    /// the payload root again, under the name the package layout uses (#92 phase 2). `game_dir` is always the install
    /// root, which is where xc3_boot.exe, its DLLs, fonts/, upscalers/, shader_cache/, save/ and build/ stay.
    pub app: PathBuf,
    pub exefs: PathBuf,
    pub romfs: PathBuf,
    /// the dump's dlc/ folder (add-on content the player dumped), when it holds any
    pub dlc: Option<PathBuf>,
    pub game_dir: PathBuf,
    /// the release package's tools/ folder (tools/python, tools/build/zig, ...); None in a checkout
    pub package: Option<PathBuf>,
}

impl Paths {
    fn in_game(&self, rel: &[&str]) -> PathBuf {
        rel.iter().fold(self.game_dir.clone(), |p, r| p.join(r))
    }
    pub fn python(&self) -> PathBuf {
        // A package carries its own interpreter and that is the one a player runs, so XC3_PYTHON must not override it:
        // on the maintainer's machine it did, and the package test ran on a different Python (whose path also ended
        // up in the log).
        if let Some(t) = &self.package {
            return package_python(t);
        }
        if let Some(p) = std::env::var_os("XC3_PYTHON") {
            return PathBuf::from(p);
        }
        match &self.package {
            Some(t) => package_python(t),
            None => {
                let venv = self.repo.join("tools").join(".venv").join("Scripts").join("python.exe");
                if venv.is_file() {
                    venv
                } else {
                    python_path().unwrap_or_else(|| PathBuf::from("python"))
                }
            }
        }
    }
    /// The base game's RomFS as the game reads it: <install>/game/romfs (the engine's link), else the picked folder's romfs/.
    pub fn game_romfs(&self) -> PathBuf {
        let linked = self.in_game(&["game", "romfs"]);
        if linked.is_dir() {
            linked
        } else {
            self.romfs.clone()
        }
    }
    /// The add-on content folder (dlc/<title id>/romfs): <install>/game/dlc (the engine's links), else the picked folder's dlc/.
    pub fn game_dlc(&self) -> Option<PathBuf> {
        let linked = self.in_game(&["game", "dlc"]);
        if linked.is_dir() {
            Some(linked)
        } else {
            self.dlc.clone()
        }
    }
    pub fn plain_exefs(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["exefs"]),
            None => self.repo.join("game").join("dump").join("exefs"),
        }
    }
    pub fn exe(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["xc3_boot.exe"]),
            None => exe_path(&self.repo),
        }
    }
    pub fn spirv(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "spirv"]),
            None => self.repo.join("work").join("shaders").join("spirv"),
        }
    }
    pub fn bc7(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "bc7"]),
            None => self.repo.join("work").join("bc7_cache"),
        }
    }
    pub fn log(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["setup.log"]),
            None => self.repo.join("work").join("setup.log"),
        }
    }
}

/// The release package's Python: tools/python/python.exe (the embeddable package) on Windows. On Linux tools/python/bin/python3
/// (a relocatable build) when the package has one, else the system's python3, which then needs the lifter's packages (zbic, lz4,
/// capstone, zstandard) installed.
pub(crate) fn package_python(tools: &Path) -> PathBuf {
    if cfg!(windows) {
        return tools.join("python").join("python.exe");
    }
    let bundled = tools.join("python").join("bin").join("python3");
    if bundled.is_file() {
        return bundled;
    }
    which("python3").unwrap_or(bundled)
}

pub fn exe_path(repo: &Path) -> PathBuf {
    repo.join("xc3").join("build").join("release").join("xc3_boot.exe")
}

#[derive(Serialize, Clone, Default)]
pub struct StepState {
    pub id: String,
    pub title: String,
    /// "done", "todo", "running", "error"
    pub state: String,
    pub detail: String,
}

#[derive(Serialize, Clone, Default)]
pub struct Progress {
    /// "idle", "running", "done", "cancelled", "error"
    pub state: String,
    pub step: String,
    pub done: u64,
    pub total: u64,
    pub message: String,
}

/// The running job's state, shared with the page.
#[derive(Default)]
pub struct Shared {
    pub progress: Mutex<Progress>,
    pub log: Mutex<VecDeque<String>>,
    pub cancel: AtomicBool,
    pub pid: AtomicU32,
}

const LOG_LINES: usize = 600;

/// The engine's own record of the run: <run folder>/setup/status.json.
fn engine_status(p: &Paths) -> (std::collections::HashMap<String, String>, String, String) {
    let text = fs::read_to_string(p.game_dir.join("setup").join("status.json")).unwrap_or_default();
    let v: serde_json::Value = serde_json::from_str(&text).unwrap_or_default();
    let mut map = std::collections::HashMap::new();
    if let Some(arr) = v["steps"].as_array() {
        for s in arr {
            if let (Some(n), Some(st)) = (s["name"].as_str(), s["state"].as_str()) {
                map.insert(n.to_string(), st.to_string());
            }
        }
    }
    (map, v["state"].as_str().unwrap_or("").to_string(), v["step"].as_str().unwrap_or("").to_string())
}

/// Outcome of checking `<game_dir>/build/install-manifest.json` and synced `runtime/*.dll` against the current package.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ManifestGate {
    pub ok: bool,
    pub upgrade_needed: bool,
    pub stale_steps: Vec<String>,
    pub reason: String,
}

impl Default for ManifestGate {
    fn default() -> Self {
        Self { ok: true, upgrade_needed: false, stale_steps: Vec::new(), reason: String::new() }
    }
}

type FileStamp = (Option<std::time::SystemTime>, u64);
type ManifestCacheKey = (PathBuf, PathBuf, FileStamp, FileStamp, FileStamp, FileStamp, FileStamp, FileStamp);
static MANIFEST_GATE_CACHE: Mutex<Option<(ManifestCacheKey, ManifestGate)>> = Mutex::new(None);

pub fn invalidate_manifest_cache() {
    *MANIFEST_GATE_CACHE.lock().unwrap() = None;
}

fn quick_stamp(p: &Path) -> FileStamp {
    fs::metadata(p).map(|m| (m.modified().ok(), m.len())).unwrap_or((None, 0))
}

fn manifest_cache_key(repo: &Path, game_dir: &Path) -> ManifestCacheKey {
    (
        repo.to_path_buf(),
        game_dir.to_path_buf(),
        quick_stamp(&game_dir.join("build").join("install-manifest.json")),
        quick_stamp(&game_dir.join("setup").join("status.json")),
        quick_stamp(&game_dir.join("xc3_boot.exe")),
        quick_stamp(&repo.join("runtime").join("xc3_rt.dll")),
        quick_stamp(&game_dir.join("xc3_rt.dll")),
        quick_stamp(&repo.join("tools").join("spirv_harness")),
    )
}

fn mcpu_for_setup() -> Option<&'static str> {
    match crate::cpu::build_variant() {
        Some("fma") => Some("x86_64+cx16+fma"),
        Some("compat") => Some("x86_64+cx16+sse4_2+popcnt"),
        _ => None,
    }
}

fn engine_script_for_repo(repo: &Path) -> PathBuf {
    let in_repo = repo.join("engine").join("xc3_setup.py");
    if in_repo.is_file() {
        return in_repo;
    }
    engine_script(repo)
}

pub(crate) fn parse_manifest_gate_json(text: &str) -> Option<ManifestGate> {
    let v: serde_json::Value = serde_json::from_str(text.trim()).ok()?;
    let ok = v.get("ok")?.as_bool()?;
    let upgrade_needed = v.get("upgrade_needed").and_then(|x| x.as_bool()).unwrap_or(!ok);
    let stale_steps = v
        .get("stale_steps")
        .and_then(|x| x.as_array())
        .map(|arr| arr.iter().filter_map(|s| s.as_str().map(String::from)).collect())
        .unwrap_or_default();
    let reason = v.get("reason").and_then(|x| x.as_str()).unwrap_or_default().to_string();
    Some(ManifestGate { ok, upgrade_needed, stale_steps, reason })
}

fn run_manifest_check(py: &Path, engine: &Path, repo: &Path, game_dir: &Path, seed_legacy: bool) -> Option<ManifestGate> {
    if !py.is_file() || !engine.is_file() {
        return None;
    }
    let mut cmd = Command::new(py);
    cmd.arg("-u")
        .arg(engine)
        .arg("--check-manifest")
        .arg("--repo")
        .arg(repo)
        .arg("--install")
        .arg(game_dir);
    if let Some(mcpu) = mcpu_for_setup() {
        cmd.arg("--cpu").arg(mcpu);
    }
    if seed_legacy {
        cmd.arg("--seed-legacy");
    }
    quiet(&mut cmd);
    let out = cmd.stdin(Stdio::null()).output().ok()?;
    if !out.status.success() {
        return None;
    }
    parse_manifest_gate_json(&String::from_utf8_lossy(&out.stdout))
}

/// Read-only package manifest check for `update::rebuild_needed`. Returns `None` when the package tools are absent.
pub fn check_package_manifest_readonly(install: &Path, game_dir: &Path) -> Option<ManifestGate> {
    // the payload lives in <install>/app once the install has been migrated; --repo must name that folder, or the engine
    // reads a checkout instead of the package (#92 phase 2)
    let app = crate::payload_root(install);
    let tools = app.join("tools");
    let py = package_python(&tools);
    let engine = engine_script_for_repo(&app);
    if !py.is_file() || !engine.is_file() {
        return None;
    }
    run_manifest_check(&py, &engine, &app, game_dir, false)
}

/// Package manifest gate: checks whether an already-built package install matches the current package's lift, link
/// (ABI + stub + synced runtime DLLs), and shader/prefill inputs. Checkout builds and not-yet-built installs pass
/// through unchanged. Cached across repeated `setup_status` polls and invalidated after setup or update runs.
pub fn manifest_gate(p: &Paths) -> ManifestGate {
    let Some(_) = &p.package else {
        return ManifestGate::default();
    };
    let status_done = engine_status(p).1 == "done";
    if !status_done {
        return ManifestGate::default();
    }
    if !p.exe().is_file() {
        return ManifestGate {
            ok: false,
            upgrade_needed: false,
            stale_steps: vec!["link".into()],
            reason: "xc3_boot.exe is not built yet".into(),
        };
    }
    let key = manifest_cache_key(&p.repo, &p.game_dir);
    if let Some((k, cached)) = MANIFEST_GATE_CACHE.lock().unwrap().as_ref() {
        if *k == key {
            return cached.clone();
        }
    }
    let engine = engine_script_for_repo(&p.repo);
    let Some(gate) = run_manifest_check(&p.python(), &engine, &p.repo, &p.game_dir, true) else {
        // Do not cache subprocess/IO failures and do not lock a working install behind "Finish upgrade" on a transient
        // error (e.g. AV lock, sync-drive contention, or read-only build/). Next check retries cleanly.
        return ManifestGate::default();
    };
    // Re-snapshot key after optional legacy seeding so the written install-manifest.json stays a cache hit.
    let final_key = manifest_cache_key(&p.repo, &p.game_dir);
    *MANIFEST_GATE_CACHE.lock().unwrap() = Some((final_key, gate.clone()));
    gate
}

/// What the engine says is done already, step by step (the page's checklist).
#[cfg(test)]
pub fn steps(p: &Paths, running: Option<&str>) -> Vec<StepState> {
    let gate = if running.is_none() { manifest_gate(p) } else { ManifestGate::default() };
    steps_with_gate(p, running, &gate)
}

pub fn steps_with_gate(p: &Paths, running: Option<&str>, gate: &ManifestGate) -> Vec<StepState> {
    let (states, _, current) = engine_status(p);
    // A package runs five steps, a checkout seven: showing the checkout's list in a package leaves "Fetch the build
    // sources" and "Build the runtime" to do for ever, which is what made a finished setup look unfinished.
    let ids: Vec<&str> = if p.package.is_some() {
        PACKAGE_STEP_IDS.to_vec()
    } else {
        STEPS.iter().map(|(id, _)| *id).collect()
    };
    ids.iter()
        .map(|id| {
            let stale_by_gate = !gate.ok && (gate.stale_steps.iter().any(|s| s == id) || *id == "done");
            let state = match states.get(*id).map(|s| s.as_str()) {
                Some("done") if stale_by_gate => "todo",
                Some("done") => "done",
                Some("failed") => "error",
                _ if current == *id || running == Some(*id) => "running",
                _ => "todo",
            };
            StepState { id: (*id).to_string(), title: step_title(id).to_string(), state: state.into(), detail: String::new() }
        })
        .collect()
}

pub fn complete(p: &Paths) -> bool {
    engine_status(p).1 == "done" && manifest_gate(p).ok
}

/// A program started from the AppImage gets the host's environment, not the AppImage's: its AppRun points PYTHONHOME, GTK_*,
/// GIO/GST/QT module paths and more into its temporary mount, which breaks Python programs (umu-run, Proton's script) and anything
/// that outlives the launcher (Steam started again by Add to Steam). Variables naming the mount lose those entries (and go when
/// nothing is left); the AppImage's own variables go. Nothing changes outside an AppImage.
pub(crate) fn host_env(cmd: &mut Command) {
    if !cfg!(target_os = "linux") {
        return;
    }
    let vars: Vec<(String, String)> = std::env::vars_os().filter_map(|(k, v)| Some((k.into_string().ok()?, v.into_string().ok()?))).collect();
    for (k, v) in appimage_fixes(&vars) {
        match v {
            Some(v) => cmd.env(k, v),
            None => cmd.env_remove(k),
        };
    }
}

/// What host_env changes in `vars` (an environment with an AppImage's APPDIR in it): (name, new value), None removes it.
pub(crate) fn appimage_fixes(vars: &[(String, String)]) -> Vec<(String, Option<String>)> {
    // only an AppImage's AppRun: on Windows (';' lists) or with an APPDIR some other program set, nothing is touched
    if !cfg!(target_os = "linux") || !vars.iter().any(|(k, v)| k == "APPIMAGE" && !v.is_empty()) {
        return vec![];
    }
    let Some(appdir) = vars.iter().find(|(k, _)| k == "APPDIR").map(|(_, d)| d.trim_end_matches('/').to_string()).filter(|d| d.len() > 1) else {
        return vec![];
    };
    let mut out = vec![];
    for (k, v) in vars {
        if matches!(k.as_str(), "APPDIR" | "APPIMAGE" | "ARGV0" | "OWD" | "PYTHONHOME" | "PYTHONPATH" | "PYTHONDONTWRITEBYTECODE" | "PERLLIB") {
            out.push((k.clone(), None));
        } else if v.contains(&appdir) {
            let kept: Vec<&str> = v.split(':').filter(|p| !p.is_empty() && !p.contains(&appdir)).collect();
            out.push((k.clone(), (!kept.is_empty()).then(|| kept.join(":"))));
        }
    }
    out
}

pub(crate) fn quiet(cmd: &mut Command) {
    host_env(cmd);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        // CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS (the compilers it starts inherit it)
        cmd.creation_flags(0x0800_0000 | 0x0000_4000);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        // its own process group, so kill_tree ends everything it starts (the lifter's workers, the compilers)
        cmd.process_group(0);
    }
}

/// Ends a process and everything it started (cmake, ninja, the compilers, the lifter's workers).
pub fn kill_tree(pid: u32) {
    if pid == 0 {
        return;
    }
    #[cfg(windows)]
    {
        let mut cmd = Command::new("taskkill");
        cmd.args(["/T", "/F", "/PID", &pid.to_string()]);
        quiet(&mut cmd);
        let _ = cmd.stdout(Stdio::null()).stderr(Stdio::null()).status();
    }
    #[cfg(unix)]
    {
        // quiet() made the process a group leader: a negative pid signals the whole group
        let _ = Command::new("kill").args(["-KILL", "--", &format!("-{pid}")]).stdout(Stdio::null()).stderr(Stdio::null()).status();
    }
}

/// ninja's "[12/345] ..." prefix.
fn ninja_progress(line: &str) -> Option<(u64, u64)> {
    let rest = line.strip_prefix('[')?;
    let (nums, _) = rest.split_once(']')?;
    let (a, b) = nums.split_once('/')?;
    Some((a.trim().parse().ok()?, b.trim().parse().ok()?))
}

/// "scan: 12 345" (extract_corpus.py --progress) or the harness's "done N/M" style lines.
fn tool_progress(line: &str) -> Option<(u64, u64)> {
    if let Some(rest) = line.strip_prefix("@progress ") {
        let mut it = rest.split_whitespace().skip(1);
        return Some((it.next()?.parse().ok()?, it.next()?.parse().ok()?));
    }
    if let Some(rest) = line.strip_prefix("scan: ") {
        let mut it = rest.split_whitespace();
        return Some((it.next()?.parse().ok()?, it.next()?.parse().ok()?));
    }
    ninja_progress(line)
}

pub struct Runner<'a> {
    pub shared: &'a Arc<Shared>,
    pub emit: &'a (dyn Fn(Progress) + Sync),
    pub emit_log: &'a (dyn Fn(Vec<String>) + Sync),
    pub log_file: Mutex<Option<fs::File>>,
    pub log_path: PathBuf,
}

impl Runner<'_> {
    fn log(&self, lines: Vec<String>) {
        if lines.is_empty() {
            return;
        }
        {
            let mut q = self.shared.log.lock().unwrap();
            for l in &lines {
                q.push_back(l.clone());
                while q.len() > LOG_LINES {
                    q.pop_front();
                }
            }
        }
        if let Some(f) = self.log_file.lock().unwrap().as_mut() {
            use std::io::Write;
            for l in &lines {
                let _ = writeln!(f, "{l}");
            }
        }
        (self.emit_log)(lines);
    }

    fn progress(&self, step: &str, done: u64, total: u64, message: &str) {
        let p = Progress { state: "running".into(), step: step.into(), done, total, message: message.into() };
        *self.shared.progress.lock().unwrap() = p.clone();
        (self.emit)(p);
    }

    /// Runs one command to the end, streaming its output into the log. Ok(true) = success, Ok(false) = paused.
    fn run(&self, step: &str, message: &str, mut cmd: Command, cwd: &Path) -> Result<bool, String> {
        if self.shared.cancel.load(Ordering::SeqCst) {
            return Ok(false);
        }
        self.progress(step, 0, 0, message);
        self.log(vec![format!("> {}", describe(&cmd))]);
        cmd.current_dir(cwd);
        cmd.env("PYTHONUNBUFFERED", "1").env("NINJA_STATUS", "[%f/%t] ");
        quiet(&mut cmd);
        let mut child = cmd
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("could not start {:?}: {}", cmd.get_program(), e))?;
        self.shared.pid.store(child.id(), Ordering::SeqCst);
        let (tx, rx) = std::sync::mpsc::channel::<String>();
        let tx2 = tx.clone();
        let out = child.stdout.take().unwrap();
        let err = child.stderr.take().unwrap();
        let read = |r: Box<dyn Read + Send>, tx: std::sync::mpsc::Sender<String>| {
            std::thread::spawn(move || {
                for l in BufReader::new(r).split(b'\n').map_while(Result::ok) {
                    let s = String::from_utf8_lossy(&l).trim_end_matches('\r').to_string();
                    if tx.send(s).is_err() {
                        break;
                    }
                }
            })
        };
        let t1 = read(Box::new(out), tx);
        let t2 = read(Box::new(err), tx2);
        let mut batch = Vec::new();
        let mut script_error: Option<String> = None;
        let mut last = std::time::Instant::now();
        loop {
            if self.shared.cancel.load(Ordering::SeqCst) {
                kill_tree(child.id());
            }
            match rx.recv_timeout(Duration::from_millis(150)) {
                Ok(l) => {
                    if let Some((d, t)) = tool_progress(&l) {
                        let text = l.strip_prefix("@progress ").and_then(|r| r.splitn(4, ' ').nth(3)).unwrap_or(message).to_string();
                        self.progress(step, d, t, &text);
                    }
                    if let Some(e) = l.strip_prefix("@error ") {
                        script_error = Some(e.replace("\\n", "\n"));
                    }
                    // "@progress" carries numbers for the bar; it is not text for the log window
                    if !l.starts_with("@progress ") {
                        batch.push(l);
                    }
                }
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => {}
                Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => break,
            }
            if !batch.is_empty() && (last.elapsed() > Duration::from_millis(250) || batch.len() > 200) {
                self.log(std::mem::take(&mut batch));
                last = std::time::Instant::now();
            }
        }
        self.log(batch);
        let _ = t1.join();
        let _ = t2.join();
        let st = child.wait().map_err(|e| e.to_string())?;
        self.shared.pid.store(0, Ordering::SeqCst);
        if self.shared.cancel.load(Ordering::SeqCst) {
            return Ok(false);
        }
        if st.success() {
            Ok(true)
        } else if st.code() == Some(2) && script_error.is_none() && step == "build" {
            Ok(false)
        } else if let Some(e) = script_error {
            Err(e)
        } else {
            Err(format!("{} failed ({}). The last lines of the log say why; the full log is {}.", message, st, crate::dump::fwd(&self.log_path)))
        }
    }
}

fn which(exe: &str) -> Option<PathBuf> {
    let path = std::env::var_os("PATH")?;
    std::env::split_paths(&path).map(|d| d.join(exe)).find(|p| p.is_file())
}

/// The toolchain the project's own environment script puts on PATH (XC3_ENV), resolved once: the build scripts dot-source
/// it, so a machine that builds has its cmake/ninja/dotnet there and not necessarily on the launcher's PATH.
fn env_tools() -> &'static std::collections::HashMap<String, String> {
    use std::sync::OnceLock;
    static CACHE: OnceLock<std::collections::HashMap<String, String>> = OnceLock::new();
    CACHE.get_or_init(|| {
        let mut map = std::collections::HashMap::new();
        let Some(env_script) = std::env::var_os("XC3_ENV") else {
            return map;
        };
        let quoted = env_script.to_string_lossy().replace('\'', "''");
        let script = format!(
            ". '{}' | Out-Null; foreach ($t in 'cmake','ninja','dotnet','clang-cl','git','uv','pwsh') {{ $c = Get-Command $t -ErrorAction SilentlyContinue; if ($c) {{ 'TOOL=' + $t + '|' + $c.Source }} }}",
            quoted
        );
        // not find_tool(): that would call back into env_tools while the OnceLock is still being initialized
        let ps = shell_for_env();
        let out = Command::new(&ps)
            .args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", &script])
            .stdin(Stdio::null())
            .output();
        match out {
            Ok(o) => {
                for line in String::from_utf8_lossy(&o.stdout).lines() {
                    if let Some(rest) = line.trim().strip_prefix("TOOL=") {
                        if let Some((k, v)) = rest.split_once('|') {
                            map.insert(k.to_lowercase(), v.trim().to_string());
                        }
                    }
                }
                if map.is_empty() {
                    // Saying nothing here is how this fails: the page then reports every tool as missing while the
                    // machine has them all. The reason goes on the page instead.
                    let err = String::from_utf8_lossy(&o.stderr).trim().to_string();
                    let tail: String = err.lines().rev().take(3).collect::<Vec<_>>().into_iter().rev().collect::<Vec<_>>().join(" / ");
                    *ENV_ERROR.lock().unwrap() = Some(if tail.is_empty() {
                        format!("{} read {} but found no tool on its PATH", ps.display(), env_script.to_string_lossy())
                    } else {
                        format!("{} could not read {}: {}", ps.display(), env_script.to_string_lossy(), tail)
                    });
                }
            }
            Err(e) => {
                *ENV_ERROR.lock().unwrap() = Some(format!("could not run {}: {e}", ps.display()));
            }
        }
        map
    })
}

/// Why the XC3_ENV toolchain could not be read, for the page. None when it was read (or was not asked for).
static ENV_ERROR: std::sync::Mutex<Option<String>> = std::sync::Mutex::new(None);

pub fn env_error() -> Option<String> {
    let _ = env_tools(); // resolve it now if nothing has yet
    ENV_ERROR.lock().unwrap().clone()
}

/// The PowerShell to read the environment script with. Absolute paths first: the launcher's PATH is the user's, and a
/// shell is not on every one of them.
fn shell_for_env() -> PathBuf {
    for p in [
        r"C:\Program Files\PowerShell\7\pwsh.exe",
        r"C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe",
    ] {
        let p = PathBuf::from(p);
        if p.is_file() {
            return p;
        }
    }
    which("pwsh.exe").or_else(|| which("powershell.exe")).unwrap_or_else(|| PathBuf::from("powershell.exe"))
}

/// A tool from XC3_ENV, else on PATH, else in one of its usual install folders.
fn find_tool(names: &[&str], extra: &[PathBuf]) -> Option<PathBuf> {
    let env = env_tools();
    for n in names {
        let key = n.trim_end_matches(".exe").to_lowercase();
        if let Some(p) = env.get(&key) {
            if Path::new(p).is_file() {
                return Some(PathBuf::from(p));
            }
        }
    }
    names.iter().find_map(|n| which(n)).or_else(|| extra.iter().find(|p| p.is_file()).cloned())
}

/// A command as one log line. The interpreter path carries the account name and the arguments carry the dump's, and
/// logs get pasted into issues: the program is logged by file name and the home folder becomes %USERPROFILE%.
fn describe(cmd: &Command) -> String {
    let prog = std::path::Path::new(cmd.get_program())
        .file_name()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_else(|| cmd.get_program().to_string_lossy().to_string());
    let home = std::env::var("USERPROFILE").unwrap_or_default();
    let mut out = prog;
    for a in cmd.get_args() {
        let s = if home.is_empty() { a.to_string_lossy().to_string() } else { a.to_string_lossy().replace(&home, "%USERPROFILE%") };
        out.push(' ');
        out.push_str(&s);
    }
    out
}

/// The interpreter the setup engine runs: XC3_PYTHON, else python.exe on PATH.
fn python_path() -> Option<PathBuf> {
    if let Some(p) = std::env::var_os("XC3_PYTHON") {
        let p = PathBuf::from(p);
        if p.is_file() {
            return Some(p);
        }
    }
    find_tool(&["python.exe"], &[])
}

fn local_appdata(rel: &str) -> PathBuf {
    PathBuf::from(std::env::var("LOCALAPPDATA").unwrap_or_default()).join(rel)
}

/// One build prerequisite and whether it was found (the page lists them before Set up).
#[derive(Serialize, Clone)]
pub struct Tool {
    pub name: String,
    pub ok: bool,
    pub found: String,
    pub hint: String,
}

pub fn check_tools(package: bool) -> Vec<Tool> {
    if package {
        return vec![]; // everything the release package needs is in it
    }
    let pf = |rel: &str| PathBuf::from(std::env::var("ProgramFiles").unwrap_or_else(|_| r"C:\Program Files".into())).join(rel);
    let pf86 = |rel: &str| PathBuf::from(std::env::var("ProgramFiles(x86)").unwrap_or_else(|_| r"C:\Program Files (x86)".into())).join(rel);
    let llvm = std::env::var("NX_LLVM").ok().map(|d| PathBuf::from(d).join("clang-cl.exe"));
    let tc_llvm = std::env::var("NX_TOOLCHAIN").ok().map(|d| PathBuf::from(d).join("llvm").join("bin").join("clang-cl.exe"));
    let items: Vec<(&str, Option<PathBuf>, &str)> = vec![
        ("Visual Studio C++ tools", find_tool(&[], &[pf86(r"Microsoft Visual Studio\Installer\vswhere.exe")]),
         "Visual Studio 2022 Build Tools or newer with \"Desktop development with C++\"."),
        ("LLVM (clang-cl)", find_tool(&["clang-cl.exe"], &[llvm.unwrap_or_default(), tc_llvm.unwrap_or_default(), pf(r"LLVM\bin\clang-cl.exe")]),
         "LLVM 23 or newer from github.com/llvm/llvm-project/releases (or set NX_LLVM to its bin folder, or NX_TOOLCHAIN to a folder with llvm\\bin)."),
        ("CMake", find_tool(&["cmake.exe"], &[pf(r"CMake\bin\cmake.exe")]), "CMake 3.25 or newer (winget install Kitware.CMake)."),
        ("Ninja", find_tool(&["ninja.exe"], &[local_appdata(r"Microsoft\WinGet\Links\ninja.exe")]), "winget install Ninja-build.Ninja"),
        ("uv (Python)", find_tool(&["uv.exe"], &[local_appdata(r"Microsoft\WinGet\Links\uv.exe")]), "winget install astral-sh.uv"),
        ("Python 3.12 (zstandard)", python_path(), "Python 3.12 with zstandard (pip install zstandard), or set XC3_PYTHON to it. The Store alias on PATH is not one."),
        (".NET SDK", find_tool(&["dotnet.exe"], &[pf(r"dotnet\dotnet.exe")]), ".NET 10 SDK (winget install Microsoft.DotNet.SDK.10)."),
        ("Git", find_tool(&["git.exe"], &[pf(r"Git\cmd\git.exe")]), "winget install Git.Git (fetches the shader translator's sources)."),
    ];
    let mut out: Vec<Tool> = items
        .into_iter()
        .map(|(name, p, hint)| Tool { name: name.into(), ok: p.is_some(), found: p.map(|p| crate::dump::fwd(&p)).unwrap_or_default(), hint: hint.into() })
        .collect();
    // The toolchain script is itself a prerequisite, and the one whose failure used to be invisible.
    if std::env::var_os("XC3_ENV").is_some() {
        let err = env_error();
        out.insert(
            0,
            Tool {
                name: "XC3_ENV toolchain".into(),
                ok: err.is_none(),
                found: std::env::var("XC3_ENV").unwrap_or_default(),
                hint: err.unwrap_or_else(|| "The build tools below come from this script.".into()),
            },
        );
    }
    out
}

/// `repo` is the payload root: <install>/app in a migrated package, the install root in one from before #92 phase 2, the
/// checkout in a checkout. The engine is in <payload>/engine/ for a package and in tools/setup/ in a checkout.
fn engine_script(repo: &Path) -> PathBuf {
    let in_payload = repo.join("engine").join("xc3_setup.py");
    if in_payload.is_file() {
        return in_payload;
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            // an install that still has its payload at the root: the engine sits next to the launcher
            let p = dir.join("engine").join("xc3_setup.py");
            if p.is_file() {
                return p;
            }
        }
    }
    repo.join("tools").join("setup").join("xc3_setup.py")
}

/// Runs the setup engine (engine/xc3_setup.py). The launcher is only the view: the engine writes setup/status.json and the
/// checklist above reads it back.
fn run_steps(r: &Runner, p: &Paths, _jobs: usize) -> Result<bool, String> {
    let engine = engine_script(&p.repo);
    if !engine.is_file() {
        return Err(format!("the setup engine was not found at {}", engine.display()));
    }
    if python_path().is_none() && !p.python().is_file() {
        return Err("Python was not found. Install Python 3.12 with zstandard, or set XC3_PYTHON to its python.exe.".into());
    }
    let mut c = Command::new(p.python());
    c.arg("-u")
        .arg(&engine)
        .arg("--repo")
        .arg(&p.repo)
        .arg("--install")
        .arg(&p.game_dir)
        .arg("--exefs")
        .arg(&p.exefs)
        .arg("--romfs")
        .arg(&p.romfs)
        // the page's own tool card is this check; doctor.ps1 does not consult XC3_ENV yet, so on a machine that builds
        // it still reports cmake/ninja missing (measured 2026-11-17: exit 1 with the toolchain active)
        // A package's doctor step only says "the package carries everything" (0.4 s), and skipping it left the page's
        // first circle unticked for the whole run. A checkout still skips it: doctor.ps1 does not consult XC3_ENV yet
        // and reports the toolchain missing on a machine that builds.
        .arg("--skip")
        .arg(if p.package.is_some() { "" } else { "doctor" });
    if let Some(dlc) = &p.dlc {
        c.env("XC3_AOC_DIR", dlc);
    }
    if !r.run("setup", "Setting up...", c, &p.repo)? {
        invalidate_manifest_cache();
        return Ok(false);
    }
    invalidate_manifest_cache();
    Ok(complete(p))
}

/// Runs the whole setup on this thread. Returns the final progress (done, cancelled or error).
pub fn run(shared: &Arc<Shared>, p: &Paths, jobs: usize, emit: &(dyn Fn(Progress) + Sync), emit_log: &(dyn Fn(Vec<String>) + Sync)) -> Progress {
    // work/ is a player folder in the install root: in a package p.repo is <install>/app, and this used to create app/work
    let _ = fs::create_dir_all(p.game_dir.join("work"));
    let file = fs::OpenOptions::new().create(true).append(true).open(p.log()).ok();
    let r = Runner { shared, emit, emit_log, log_file: Mutex::new(file), log_path: p.log() };
    r.log(vec![format!("--- setup: dump exefs {}, romfs {}", crate::dump::fwd(&p.exefs), crate::dump::fwd(&p.romfs))]);
    let end = match run_steps(&r, p, jobs) {
        Ok(true) => Progress { state: "done".into(), message: "Setup finished. Press Play.".into(), ..Default::default() },
        Ok(false) => Progress { state: "cancelled".into(), message: "Paused. Set up continues where it stopped.".into(), ..Default::default() },
        Err(e) => {
            r.log(vec![format!("error: {e}")]);
            Progress { state: "error".into(), message: e, ..Default::default() }
        }
    };
    *shared.progress.lock().unwrap() = end.clone();
    end
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn progress_lines() {
        assert_eq!(ninja_progress("[12/345] Building CXX object x.obj"), Some((12, 345)));
        assert_eq!(ninja_progress("[ 3/ 9] x"), Some((3, 9)));
        assert_eq!(ninja_progress("no"), None);
        assert_eq!(tool_progress("scan: 5 10"), Some((5, 10)));
    }

    #[test]
    fn manifest_gate_json_parsing_and_missing_exe_gate() {
        let ok = parse_manifest_gate_json(r#"{"ok":true,"upgrade_needed":false,"stale_steps":[],"reason":""}"#).unwrap();
        assert!(ok.ok && !ok.upgrade_needed && ok.stale_steps.is_empty());

        let stale = parse_manifest_gate_json(
            r#"{"ok":false,"upgrade_needed":true,"stale_steps":["link","shaders"],"reason":"runtime DLLs out of sync (xc3_rt.dll)"}"#,
        )
        .unwrap();
        assert!(!stale.ok && stale.upgrade_needed);
        assert_eq!(stale.stale_steps, vec!["link".to_string(), "shaders".to_string()]);
        assert!(stale.reason.contains("xc3_rt.dll"));
        assert!(parse_manifest_gate_json("not json").is_none());

        // Package install whose status.json says "done" but xc3_boot.exe is missing must fail complete() and mark link+done todo.
        let root = std::env::temp_dir().join(format!("xc3-gate-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let setup_dir = root.join("setup");
        fs::create_dir_all(&setup_dir).unwrap();
        fs::write(
            setup_dir.join("status.json"),
            r#"{"state":"done","step":"","steps":[{"name":"doctor","state":"done"},{"name":"ingest","state":"done"},{"name":"lift","state":"done"},{"name":"link","state":"done"},{"name":"shaders","state":"done"},{"name":"done","state":"done"}]}"#,
        )
        .unwrap();
        let p = Paths {
            repo: root.clone(),
            app: root.clone(),
            exefs: root.join("exefs"),
            romfs: root.join("romfs"),
            dlc: None,
            game_dir: root.clone(),
            package: Some(root.join("tools")),
        };
        invalidate_manifest_cache();
        assert!(!complete(&p), "missing xc3_boot.exe must fail complete()");
        let st = steps(&p, None);
        assert_eq!(st.iter().find(|s| s.id == "link").unwrap().state, "todo");
        assert_eq!(st.iter().find(|s| s.id == "done").unwrap().state, "todo");
        assert_eq!(st.iter().find(|s| s.id == "shaders").unwrap().state, "done");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn manifest_gate_subprocess_failure_is_not_cached_and_does_not_block() {
        let root = std::env::temp_dir().join(format!("xc3-gate-err-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let setup_dir = root.join("setup");
        fs::create_dir_all(&setup_dir).unwrap();
        fs::write(
            setup_dir.join("status.json"),
            r#"{"state":"done","step":"","steps":[{"name":"doctor","state":"done"},{"name":"ingest","state":"done"},{"name":"lift","state":"done"},{"name":"link","state":"done"},{"name":"shaders","state":"done"},{"name":"done","state":"done"}]}"#,
        )
        .unwrap();
        fs::write(root.join("xc3_boot.exe"), b"exe").unwrap();
        // No tools/python/python.exe -> run_manifest_check returns None (simulates transient check failure).
        let p = Paths {
            repo: root.clone(),
            app: root.clone(),
            exefs: root.join("exefs"),
            romfs: root.join("romfs"),
            dlc: None,
            game_dir: root.clone(),
            package: Some(root.join("tools")),
        };
        invalidate_manifest_cache();
        let gate = manifest_gate(&p);
        assert!(gate.ok, "unverifiable manifest check must not falsely lock Play");
        assert!(!gate.upgrade_needed);
        assert!(complete(&p));
        assert!(MANIFEST_GATE_CACHE.lock().unwrap().is_none(), "failed manifest check must not be cached");
        let _ = fs::remove_dir_all(&root);
    }
}
