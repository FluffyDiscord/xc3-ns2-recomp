// SPDX-License-Identifier: GPL-3.0-or-later
//! Updates of the release package from inside the launcher: asks GitHub for the latest release, downloads its package for this
//! platform (XC3-package-dist-*.zip) with curl (Windows' own curl.exe), checks it against the SHA-256 digest GitHub lists for
//! the asset, unpacks it with tar (Windows' own tar.exe) and moves the new files over the install folder. Everything the old
//! package had is moved to update/old first and moved back if any step fails.
//! The player's files (xc3_boot.exe, nxrt.ini, controls.ini, save/, shader_cache/, logs) are not in the zip and stay as they are.
//! Afterwards `rebuild_needed` checks whether xc3_boot.exe is missing or the hook tables / stub sources changed.

use serde::{Deserialize, Serialize};
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::Duration;

use crate::payload::{drop_flat_payload, PAYLOAD_DIRS};

/// The GitHub repository whose releases the launcher follows. XC3_UPDATE_REPO at build time: a fork's launcher follows the fork.
pub const REPO: &str = match option_env!("XC3_UPDATE_REPO") {
    Some(r) => r,
    None => "MorpheusCode117/xc3-ns2-recomp",
};
/// XC3_BUILD_ID at build time: the release tag this launcher was built for (a fork tagging its releases by commit). Any other
/// latest release then counts as newer, as tags like that have no order.
pub const BUILD_ID: Option<&str> = option_env!("XC3_BUILD_ID");
/// The release asset for this platform, and files a downloaded package must have.
#[cfg(windows)]
const PACKAGE: (&str, &str, [&str; 4]) = (".zip", "Windows", ["xc3-launcher.exe", "runtime/xc3_rt.dll", "engine/xc3_setup.py", "tools/python/python.exe"]);
#[cfg(not(windows))]
const PACKAGE: (&str, &str, [&str; 4]) =
    ("-linux-x64.tar.gz", "Linux", ["xc3-launcher.AppImage", "runtime/xc3_rt.dll", "engine/xc3_setup.py", "tools/python/bin/python3"]);
const AGENT: &str = "xc3-launcher";
const CURL: &str = if cfg!(windows) { "curl.exe" } else { "curl" };
const TAR: &str = if cfg!(windows) { "tar.exe" } else { "tar" };
/// The launcher's working folder inside the install folder: downloads, the unpacked package, the previous version's files.
const WORK: &str = "update";

#[derive(Serialize, Deserialize, Clone, Default)]
pub struct Release {
    pub version: String,
    pub name: String,
    pub notes: String,
    pub page: String,
    pub asset_name: String,
    pub asset_url: String,
    pub size: u64,
    /// lowercase hex; empty when GitHub lists no digest (the update then refuses to install)
    pub sha256: String,
}

#[derive(Serialize, Clone, Default)]
pub struct Check {
    pub current: String,
    pub latest: Option<Release>,
    pub newer: bool,
    /// false when the launcher runs in a checkout of the repository (updates come from git there)
    pub package: bool,
}

#[derive(Serialize, Clone, Default)]
pub struct Status {
    /// idle, running, done, error
    pub state: String,
    /// download, verify, unpack, install, check
    pub phase: String,
    pub done: u64,
    pub total: u64,
    pub message: String,
    pub version: String,
    /// after an install: whether Set up has to build xc3_boot.exe again (None: could not tell)
    pub rebuild: Option<bool>,
    pub rebuild_reason: String,
}

#[derive(Default)]
pub struct Shared {
    pub status: Mutex<Status>,
    pub cancel: AtomicBool,
}

/// "v1.2.3" or "1.2.3-x" -> (1, 2, 3)
pub fn parse_version(s: &str) -> Option<(u64, u64, u64)> {
    let s = s.trim().trim_start_matches(['v', 'V']);
    let mut it = s.split('.').map(|p| p.chars().take_while(|c| c.is_ascii_digit()).collect::<String>().parse::<u64>().ok());
    Some((it.next()??, it.next().flatten().unwrap_or(0), it.next().flatten().unwrap_or(0)))
}

fn system_tool(name: &str) -> PathBuf {
    if !cfg!(windows) {
        return PathBuf::from(name.trim_end_matches(".exe")); // curl and tar from PATH
    }
    let root = std::env::var_os("SystemRoot").map(PathBuf::from).unwrap_or_else(|| PathBuf::from(r"C:\Windows"));
    let p = root.join("System32").join(name);
    if p.is_file() { p } else { PathBuf::from(name) }
}

fn curl() -> Command {
    let mut c = Command::new(system_tool(CURL));
    c.args(["--fail", "--location", "--silent", "--show-error", "--user-agent", AGENT]);
    crate::setup::quiet(&mut c);
    c
}

fn parse_release(v: &serde_json::Value) -> Release {
    let tag = v["tag_name"].as_str().unwrap_or_default();
    let version = tag.trim_start_matches(['v', 'V']).to_string();
    let assets = v["assets"].as_array().cloned().unwrap_or_default();
    let none = serde_json::Value::Null;
    let zip = assets
        .iter()
        .find(|a| a["name"].as_str().is_some_and(|n| n.starts_with("XC3-package-dist-") && n.ends_with(PACKAGE.0)))
        .unwrap_or(&none);
    let digest = zip["digest"].as_str().unwrap_or_default();
    Release {
        name: v["name"].as_str().filter(|s| !s.is_empty()).unwrap_or(tag).to_string(),
        notes: v["body"].as_str().unwrap_or_default().replace("\r\n", "\n"),
        page: v["html_url"].as_str().unwrap_or_default().to_string(),
        asset_name: zip["name"].as_str().unwrap_or_default().to_string(),
        asset_url: zip["browser_download_url"].as_str().unwrap_or_default().to_string(),
        size: zip["size"].as_u64().unwrap_or(0),
        sha256: digest.strip_prefix("sha256:").unwrap_or("").to_ascii_lowercase(),
        version,
    }
}

/// Picks the newest published release from GitHub's `/releases` list. `/releases/latest` skips pre-releases
/// (`prerelease = true`), whereas all `0.x` releases are marked pre-release, so listing + sorting by semver finds them.
fn select_latest_release(v: &serde_json::Value) -> Result<Release, String> {
    if let Some(arr) = v.as_array() {
        let mut best: Option<(Option<(u64, u64, u64)>, Release)> = None;
        for item in arr {
            if item["draft"].as_bool().unwrap_or(false) {
                continue;
            }
            let rel = parse_release(item);
            if rel.version.is_empty() {
                continue;
            }
            let ver = parse_version(&rel.version);
            let replace = match &best {
                None => true,
                Some((bv, _)) => match (ver, *bv) {
                    (Some(a), Some(b)) => a > b,
                    (Some(_), None) => true,
                    _ => false,
                },
            };
            if replace {
                best = Some((ver, rel));
            }
        }
        return best.map(|(_, r)| r).ok_or_else(|| "GitHub has no published releases yet.".to_string());
    }
    if v["tag_name"].is_string() {
        return Ok(parse_release(v));
    }
    Err("GitHub sent an unexpected release list.".to_string())
}

/// The latest published release of REPO and its package for this platform. A release without one (Linux, while only the Windows
/// zip is published) comes back with an empty asset: it can be shown, not installed.
pub fn latest() -> Result<Release, String> {
    let url = format!("https://api.github.com/repos/{REPO}/releases?per_page=20");
    let out = curl()
        .args(["--retry", "2", "--retry-all-errors", "--max-time", "30", "--header", "Accept: application/vnd.github+json", &url])
        .stdin(Stdio::null())
        .output()
        .map_err(|e| format!("cannot run {CURL}: {e}"))?;
    if !out.status.success() {
        return Err(format!("Could not reach GitHub: {}", String::from_utf8_lossy(&out.stderr).trim()));
    }
    let v: serde_json::Value = serde_json::from_slice(&out.stdout).map_err(|e| format!("GitHub sent an unexpected answer: {e}"))?;
    select_latest_release(&v)
}

pub fn check(current: &str, package: bool) -> Result<Check, String> {
    let rel = latest()?;
    let newer = match BUILD_ID {
        Some(_) => !rel.version.is_empty() && rel.version != current.trim_start_matches(['v', 'V']),
        None => matches!((parse_version(&rel.version), parse_version(current)), (Some(a), Some(b)) if a > b),
    };
    Ok(Check { current: current.to_string(), latest: Some(rel), newer, package })
}

fn sha256_file(path: &Path) -> Result<String, String> {
    use sha2::{Digest, Sha256};
    let mut f = fs::File::open(path).map_err(|e| format!("cannot read {}: {e}", path.display()))?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = f.read(&mut buf).map_err(|e| format!("cannot read {}: {e}", path.display()))?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Ok(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

/// Runs one update: download, verify, unpack, install, check. `emit` gets every status change.
pub struct Run<'a> {
    pub shared: &'a Shared,
    pub install: PathBuf,
    pub game_dir: PathBuf,
    pub emit: &'a dyn Fn(Status),
}

impl Run<'_> {
    fn set(&self, phase: &str, done: u64, total: u64, message: &str) {
        let s = {
            let mut st = self.shared.status.lock().unwrap();
            st.state = "running".into();
            st.phase = phase.into();
            st.done = done;
            st.total = total;
            st.message = message.into();
            st.clone()
        };
        (self.emit)(s);
    }

    fn cancelled(&self) -> Result<(), String> {
        if self.shared.cancel.load(Ordering::SeqCst) { Err("Update cancelled.".into()) } else { Ok(()) }
    }

    pub fn run(&self, rel: &Release) -> Result<Status, String> {
        if rel.sha256.len() != 64 {
            return Err("GitHub lists no checksum for this download, so it cannot be verified. Download the package from the release page instead.".into());
        }
        if rel.asset_name.contains(['/', '\\']) || rel.asset_name.contains("..") {
            return Err("The release's file name is not usable.".into());
        }
        let work = self.install.join(WORK);
        fs::create_dir_all(&work).map_err(|e| format!("cannot create {}: {e}", work.display()))?;
        let zip = self.download(rel, &work)?;
        self.cancelled()?;
        let top = self.unpack(&zip, &work.join("stage"))?;
        self.cancelled()?;
        self.set("install", 0, 0, "Installing");
        install_with_game_dir(&self.install, &self.game_dir, &top, &work.join("old"))?;
        crate::setup::invalidate_manifest_cache();
        let _ = fs::remove_file(&zip);
        let _ = fs::remove_dir_all(work.join("stage"));
        self.set("check", 0, 0, "Checking whether the game has to be built again");
        let (rebuild, reason) = rebuild_needed(&self.install, &self.game_dir);
        let st = Status {
            state: "done".into(),
            phase: "done".into(),
            message: format!("Version {} is installed. Restart the launcher to use it.", rel.version),
            version: rel.version.clone(),
            rebuild,
            rebuild_reason: reason,
            ..Default::default()
        };
        Ok(st)
    }

    fn download(&self, rel: &Release, work: &Path) -> Result<PathBuf, String> {
        let zip = work.join(&rel.asset_name);
        // a finished download of the same file from an earlier attempt
        if zip.is_file() && fs::metadata(&zip).map(|m| m.len()).unwrap_or(0) == rel.size && sha256_file(&zip)? == rel.sha256 {
            return Ok(zip);
        }
        let part = work.join(format!("{}.part", rel.asset_name));
        let _ = fs::remove_file(&zip);
        let _ = fs::remove_file(&part);
        let mut child = curl()
            .args(["--retry", "3", "--speed-limit", "1024", "--speed-time", "60", "--output"])  // a stalled connection fails after a minute instead of hanging
            .arg(&part)
            .arg(&rel.asset_url)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("cannot run {CURL}: {e}"))?;
        let mb = |b: u64| b as f64 / (1024.0 * 1024.0);
        let status = loop {
            if let Some(s) = child.try_wait().map_err(|e| e.to_string())? {
                break s;
            }
            if self.shared.cancel.load(Ordering::SeqCst) {
                let _ = child.kill();
                let _ = child.wait();
                let _ = fs::remove_file(&part);
                return Err("Update cancelled.".into());
            }
            let got = fs::metadata(&part).map(|m| m.len()).unwrap_or(0);
            self.set("download", got, rel.size, &format!("Downloading {} ({:.0} of {:.0} MiB)", rel.asset_name, mb(got), mb(rel.size)));
            std::thread::sleep(Duration::from_millis(250));
        };
        if !status.success() {
            let mut err = String::new();
            if let Some(mut e) = child.stderr.take() {
                let _ = e.read_to_string(&mut err);
            }
            let _ = fs::remove_file(&part);
            return Err(format!("The download failed: {}", err.trim()));
        }
        self.set("verify", 0, 0, "Checking the download");
        let got = sha256_file(&part)?;
        if got != rel.sha256 {
            let _ = fs::remove_file(&part);
            return Err(format!("The download is damaged (SHA-256 {got}, expected {}). Try again.", rel.sha256));
        }
        fs::rename(&part, &zip).map_err(|e| format!("cannot rename {}: {e}", part.display()))?;
        Ok(zip)
    }

    /// Unpacks the zip into `stage` and returns its package root (supporting both a flat zip root and a single top folder).
    fn unpack(&self, zip: &Path, stage: &Path) -> Result<PathBuf, String> {
        self.set("unpack", 0, 0, "Unpacking");
        if stage.exists() {
            fs::remove_dir_all(stage).map_err(|e| format!("cannot clear {}: {e}", stage.display()))?;
        }
        fs::create_dir_all(stage).map_err(|e| format!("cannot create {}: {e}", stage.display()))?;
        let mut c = Command::new(system_tool(TAR));
        // -m: do not restore the file times. The files only need to be there; a zip with a time the file system cannot hold
        // ("Can't restore time: Invalid argument", seen on some Windows setups) must not fail the whole update.
        c.arg("-xmf").arg(zip).arg("-C").arg(stage);
        crate::setup::quiet(&mut c);
        let out = c.stdin(Stdio::null()).output().map_err(|e| format!("cannot run {TAR}: {e}"))?;
        if !out.status.success() && !only_time_errors(&String::from_utf8_lossy(&out.stderr)) {
            return Err(format!("Unpacking failed: {}", String::from_utf8_lossy(&out.stderr).trim()));
        }
        let top = if stage.join(PACKAGE.2[0]).is_file() {
            stage.to_path_buf()
        } else {
            let dirs: Vec<PathBuf> = fs::read_dir(stage).map_err(|e| e.to_string())?.flatten().map(|e| e.path()).filter(|p| p.is_dir()).collect();
            match dirs.as_slice() {
                [one] => one.clone(),
                _ => return Err("The package does not have the expected layout.".into()),
            }
        };
        for need in PACKAGE.2 {
            if !top.join(need).is_file() {
                return Err(format!("The package is missing {need}."));
            }
        }
        Ok(top)
    }
}

/// True when every line tar printed is a failure to set a file time (the contents were written). The package check after
/// unpacking still catches a missing file.
fn only_time_errors(stderr: &str) -> bool {
    let mut any = false;
    for l in stderr.lines().map(str::trim).filter(|l| !l.is_empty()) {
        let l = l.to_ascii_lowercase();
        if l.contains("error exit delayed") {   // bsdtar's closing line after any non-fatal error
            continue;
        }
        if !l.contains("can't restore time") && !l.contains("cannot utime") {
            return false;
        }
        any = true;
    }
    any
}

/// Files of a tree, as paths relative to `root` (sorted).
fn walk(root: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut stack = vec![PathBuf::new()];
    while let Some(rel) = stack.pop() {
        let Ok(rd) = fs::read_dir(root.join(&rel)) else { continue };
        for e in rd.flatten() {
            let r = rel.join(e.file_name());
            match e.file_type() {
                Ok(ft) if ft.is_dir() => stack.push(r),
                Ok(_) => out.push(r),
                Err(_) => {}
            }
        }
    }
    out.sort();
    out
}

/// fs::rename with a few retries: antivirus scanners and the search indexer hold new files open for a moment.
fn rename_retry(from: &Path, to: &Path) -> std::io::Result<()> {
    let mut wait = 100;
    loop {
        match fs::rename(from, to) {
            Err(e) if wait <= 1600 && e.kind() == std::io::ErrorKind::PermissionDenied => {
                std::thread::sleep(Duration::from_millis(wait));
                wait *= 2;
            }
            r => return r,
        }
    }
}

/// Top-level `*.dll` and `*.map` files in `dir`, sorted by file name. The runtime's linker map travels with its DLL:
/// a new DLL beside an old map is a map the runtime refuses (the "Timestamp is" line belongs to the other build), so an
/// updated install would quietly lose the names in its crash reports.
fn top_level_runtime_files(dir: &Path) -> Vec<(String, PathBuf)> {
    let mut out = Vec::new();
    let Ok(rd) = fs::read_dir(dir) else { return out };
    for e in rd.flatten() {
        let p = e.path();
        if !p.is_file() {
            continue;
        }
        if !p.extension().is_some_and(|x| x.eq_ignore_ascii_case("dll") || x.eq_ignore_ascii_case("map")) {
            continue;
        }
        if let Some(name) = p.file_name().and_then(|n| n.to_str()) {
            out.push((name.to_string(), p));
        }
    }
    out.sort_by(|a, b| a.0.to_ascii_lowercase().cmp(&b.0.to_ascii_lowercase()));
    out
}

/// Syncs the payload's `app/runtime/*.dll` (and the runtime's `*.map`) next to an existing `game_dir/xc3_boot.exe`, backing up previous copies inside
/// `game_dir/.update-old-dlls` (same volume as `game_dir` so renames never fail across drives) and rolling back
/// cleanly if any copy or rename fails. Player-added DLLs in `game_dir` are left untouched; only DLLs that previously
/// shipped in `old_app/runtime/` (the payload the update replaced) and disappeared from `app/runtime/` are removed.
/// The source is the payload root, the target is the install root: a DLL is only found beside the exe (#92 phase 2).
fn sync_runtime_dlls(app: &Path, game_dir: &Path, old_app: &Path) -> Result<(), String> {
    if !game_dir.join("xc3_boot.exe").is_file() {
        return Ok(());
    }
    let runtime_dir = app.join("runtime");
    if !runtime_dir.is_dir() {
        return Ok(());
    }
    let new_dlls = top_level_runtime_files(&runtime_dir);
    let new_names: std::collections::HashSet<String> = new_dlls.iter().map(|(n, _)| n.to_ascii_lowercase()).collect();
    let stale_dlls: Vec<String> = top_level_runtime_files(&old_app.join("runtime"))
        .into_iter()
        .map(|(n, _)| n)
        .filter(|n| !new_names.contains(&n.to_ascii_lowercase()))
        .collect();

    let backup_dir = game_dir.join(".update-old-dlls");
    if backup_dir.exists() {
        let _ = fs::remove_dir_all(&backup_dir);
    }
    // (filename, old file moved to backup_dir, new file placed at game_dir/<name>)
    let mut done: Vec<(String, bool, bool)> = Vec::new();
    let mut tmp_paths: Vec<PathBuf> = Vec::new();
    let mut step = || -> Result<(), String> {
        let ensure_backup = || -> Result<(), String> {
            fs::create_dir_all(&backup_dir).map_err(|e| format!("cannot create {}: {e}", backup_dir.display()))
        };
        for name in &stale_dlls {
            let target = game_dir.join(name);
            if fs::symlink_metadata(&target).is_ok() {
                ensure_backup()?;
                rename_retry(&target, &backup_dir.join(name)).map_err(|e| {
                    format!("cannot move {} aside (is the game or another program using it?): {e}", target.display())
                })?;
                done.push((name.clone(), true, false));
            }
        }
        for (name, src) in &new_dlls {
            let target = game_dir.join(name);
            if target.is_file() && files_equal(src, &target).unwrap_or(false) {
                continue;
            }
            let staged = game_dir.join(format!(".{name}.upd-new"));
            let _ = fs::remove_file(&staged);
            fs::copy(src, &staged).map_err(|e| {
                let _ = fs::remove_file(&staged);
                format!("cannot copy {} to {}: {e}", src.display(), staged.display())
            })?;
            tmp_paths.push(staged.clone());
            let had = fs::symlink_metadata(&target).is_ok();
            if had {
                ensure_backup()?;
                rename_retry(&target, &backup_dir.join(name)).map_err(|e| {
                    format!("cannot move {} aside (is the game or another program using it?): {e}", target.display())
                })?;
            }
            done.push((name.clone(), had, false));
            rename_retry(&staged, &target).map_err(|e| format!("cannot put {} in place: {e}", target.display()))?;
            done.last_mut().unwrap().2 = true;
        }
        Ok(())
    };
    if let Err(e) = step() {
        for p in &tmp_paths {
            let _ = fs::remove_file(p);
        }
        for (name, had, placed) in done.iter().rev() {
            let target = game_dir.join(name);
            if *placed {
                let _ = fs::remove_file(&target);
            }
            if *had {
                let _ = rename_retry(&backup_dir.join(name), &target);
            }
        }
        let _ = fs::remove_dir_all(&backup_dir);
        return Err(e);
    }
    let _ = fs::remove_dir_all(&backup_dir);
    Ok(())
}

fn is_payload_dir(name: &std::ffi::OsStr) -> bool {
    let name = name.to_string_lossy();
    PAYLOAD_DIRS.iter().any(|d| d.eq_ignore_ascii_case(&name))
}

/// What `assemble_app` leaves in app/ (#92 phase 2): which payload version is installed, when it was written and where it
/// came from. The launcher reads `version` at startup to tell a zip a player unpacked by hand from the payload in app/;
/// `written` and `from` are not read, they are there to make a bug report readable.
#[derive(Serialize)]
struct PayloadMarker<'a> {
    version: &'a str,
    written: String,
    from: &'a str,
}

/// Writes `<app>/.payload` from the package's own `PAYLOAD-VERSION`. Never fails the update: without the marker the next
/// start only treats app/ as the older side, which costs one comparison at worst - and a package that carries no version
/// at all is recorded as `unknown`, which `version_cmp` refuses to order, so it never wins a replacement either.
fn write_payload_marker(top: &Path, app: &Path) {
    let raw = fs::read_to_string(top.join(crate::PAYLOAD_VERSION)).map(|t| t.trim().to_string()).unwrap_or_default();
    let version = if raw.is_empty() { "unknown".to_string() } else { raw };
    let marker = PayloadMarker { version: &version, written: now_iso8601(), from: "update" };
    let body = match serde_json::to_string(&marker) {
        Ok(b) => b,
        Err(e) => {
            eprintln!("[update] cannot record the payload version ({e})");
            return;
        }
    };
    let dest = app.join(crate::APP_VERSION_MARKER);
    if let Err(e) = fs::write(&dest, body) {
        eprintln!("[update] cannot write {} ({e}); the next start treats this payload as unknown", dest.display());
    }
}

/// Now, as ISO 8601 in UTC with second precision (2026-11-29T05:12:34Z). One field of one marker file does not justify a
/// date crate, and the value is only ever read by a human.
fn now_iso8601() -> String {
    let secs = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    iso8601_utc(secs)
}

/// Seconds since the epoch to ISO 8601 UTC. The calendar half is Howard Hinnant's civil_from_days, which needs no table
/// and no time zone: the marker is UTC by definition.
fn iso8601_utc(secs: u64) -> String {
    let days = (secs / 86_400) as i64;
    let rem = secs % 86_400;
    let (h, mi, s) = (rem / 3600, (rem % 3600) / 60, rem % 60);
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    format!("{y:04}-{m:02}-{d:02}T{h:02}:{mi:02}:{s:02}Z")
}

/// The package's payload as one folder inside the unpacked stage. The zip ships it flat - it has to, or a 0.3.1 launcher
/// refuses to install it - so its 5 payload folders are moved into `stage/app` here; a package that already ships `app/`
/// is used as it is. The stage is thrown away when anything fails, so a half-assembled tree never reaches the install.
fn assemble_app(top: &Path) -> Result<PathBuf, String> {
    let app = top.join("app");
    if app.join("tools").join("python").join("python.exe").is_file() {
        // a package that already ships app/ carries its own marker; keep it in step with the version at the root anyway, so
        // the install never records a version the package does not have
        write_payload_marker(top, &app);
        return Ok(app);
    }
    if fs::symlink_metadata(&app).is_ok() && !app.is_dir() {
        return Err(format!("{} is a file, not a folder.", app.display()));
    }
    let mut moved: Vec<&str> = Vec::new();
    let mut step = || -> Result<(), String> {
        fs::create_dir_all(&app).map_err(|e| format!("cannot create {}: {e}", app.display()))?;
        for name in PAYLOAD_DIRS {
            let src = top.join(name);
            if !src.is_dir() || fs::symlink_metadata(app.join(name)).is_ok() {
                continue;
            }
            rename_retry(&src, &app.join(name)).map_err(|e| format!("cannot move {} into {}: {e}", src.display(), app.display()))?;
            moved.push(name);
        }
        if moved.is_empty() && !app.join("tools").join("python").join("python.exe").is_file() {
            return Err(format!("the package has no payload to install (no {} under {})", PAYLOAD_DIRS.join("/, "), top.display()));
        }
        Ok(())
    };
    if let Err(e) = step() {
        for name in moved.iter().rev() {
            let _ = rename_retry(&app.join(name), &top.join(name));
        }
        return Err(e);
    }
    // last, and never fatal: the payload is assembled, the marker only tells the next start what it is looking at
    write_payload_marker(top, &app);
    Ok(app)
}

/// Puts the payload back the way it was before the swap: the previous tree returns from `old_app`, and a tree that was not
/// there before is removed again (an install from before #92 phase 2 keeps its flat payload, which still runs).
fn restore_app(root_app: &Path, old_app: &Path, had_app: bool) {
    if had_app {
        if fs::symlink_metadata(old_app).is_err() {
            return; // the swap stopped before the old tree moved: it is still in place
        }
        if fs::symlink_metadata(root_app).is_ok() {
            let _ = fs::remove_dir_all(root_app); // a folder cannot be renamed over another one
        }
        let _ = rename_retry(old_app, root_app);
    } else if fs::symlink_metadata(root_app).is_ok() {
        let _ = fs::remove_dir_all(root_app);
    }
}

/// Puts the new package `top` in place over `install` (#92 phase 2). A package has two kinds of file, so there are two halves:
/// - its payload (runtime/, tools/, engine/, xc3/, third_party/) is assembled into `stage/app` and swapped in as one folder:
///   <install>/app -> old/app, then stage/app -> <install>/app. A folder cannot be replaced file by file while anything holds
///   a handle under it; one rename each way can.
/// - everything else it ships (xc3-launcher.exe, README.txt, RELEASE-NOTES.md, fonts/, licenses/, locales/) goes in file by
///   file, each old file first to `old`, and in the package's own root folders the files it no longer has.
/// Anything else in the install folder (xc3_boot.exe, its DLLs, nxrt.ini, save/, shader_cache/, build/, mods/, work/) is left
/// alone. When `xc3_boot.exe` already exists in `game_dir`, the payload's `runtime/*.dll` are also synced beside it. Any
/// failure puts back what was already moved, the previous payload included. The running launcher can be moved too (Windows
/// allows renaming a running exe; on Linux the running AppImage keeps its old file until it exits).
#[cfg(test)]
pub fn install(install: &Path, top: &Path, old: &Path) -> Result<(), String> {
    install_with_game_dir(install, install, top, old)
}

pub fn install_with_game_dir(install: &Path, game_dir: &Path, top: &Path, old: &Path) -> Result<(), String> {
    if old.exists() {
        fs::remove_dir_all(old).map_err(|e| format!("cannot clear {} (close any program using it): {e}", old.display()))?;
    }
    fs::create_dir_all(old).map_err(|e| format!("cannot create {}: {e}", old.display()))?;
    // the new payload as one folder: it is swapped in whole, so a half-replaced payload cannot happen
    let staged_app = assemble_app(top)?;
    // the package's files at the root, app/ left out (it is swapped in, not copied): the files it replaces go to old/ first,
    // and in the package's own root folders (fonts/, licenses/, ...) the files it no longer has are stale
    let mut new_files: Vec<PathBuf> = Vec::new();
    let mut stale = Vec::new();
    for e in fs::read_dir(top).map_err(|e| e.to_string())?.flatten() {
        let name = PathBuf::from(e.file_name());
        let plain = e.file_name().to_string_lossy().to_string();
        // app/ is swapped in whole, and the 5 payload folders are inside it by now (a flat copy left over from before the
        // migration is not installed over again either)
        if plain.eq_ignore_ascii_case("app") || is_payload_dir(&e.file_name()) {
            continue;
        }
        if !e.path().is_dir() {
            new_files.push(name);
            continue;
        }
        let theirs: Vec<PathBuf> = walk(&e.path()).into_iter().map(|r| name.join(r)).collect();
        // locales/ holds the shipped language tables, but the player may have put their own translation there too: a table
        // the package does not ship is not stale, it is theirs.
        if !plain.eq_ignore_ascii_case("locales") {
            stale.extend(walk(&install.join(&name)).into_iter().map(|r| name.join(r)).filter(|r| !theirs.contains(r)));
        }
        new_files.extend(theirs);
    }
    new_files.sort();
    // (relative path, the old file was moved to old/, a new file was moved in)
    let mut done: Vec<(PathBuf, bool, bool)> = Vec::new();
    let mut step = || -> Result<(), String> {
        let aside = |rel: &Path| -> Result<(), String> {
            let target = install.join(rel);
            let dest = old.join(rel);
            if let Some(d) = dest.parent() {
                fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            }
            rename_retry(&target, &dest).map_err(|e| format!("cannot move {} aside (is the game or another program using it?): {e}", target.display()))
        };
        for rel in &stale {
            aside(rel)?;
            done.push((rel.clone(), true, false));
        }
        for rel in &new_files {
            let target = install.join(rel);
            // symlink_metadata: a symlink (python-build-standalone has them) whose target was moved aside still counts
            let had = fs::symlink_metadata(&target).is_ok();
            // a language table is added, never replaced: the copy in the install folder may be the player's own.
            let shared = rel.components().next().is_some_and(|c| c.as_os_str().to_string_lossy().eq_ignore_ascii_case("locales"));
            if had && shared {
                continue;
            }
            if had {
                aside(rel)?;
            }
            done.push((rel.clone(), had, false));
            if let Some(d) = target.parent() {
                fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            }
            rename_retry(&top.join(rel), &target).map_err(|e| format!("cannot put {} in place: {e}", target.display()))?;
            done.last_mut().unwrap().2 = true;
        }
        Ok(())
    };
    let rollback_pkg = |done: &[(PathBuf, bool, bool)]| {
        for (rel, had, placed) in done.iter().rev() {
            let target = install.join(rel);
            if *placed {
                let _ = fs::remove_file(&target);
            }
            if *had {
                let _ = rename_retry(&old.join(rel), &target);
            }
        }
    };
    if let Err(e) = step() {
        rollback_pkg(&done);
        return Err(format!("{e} Nothing was changed."));
    }
    // the payload swap: <install>/app -> old/app, then stage/app -> <install>/app
    let root_app = install.join("app");
    let old_app = old.join("app");
    let had_app = fs::symlink_metadata(&root_app).is_ok();
    let swap = || -> Result<(), String> {
        if had_app {
            if let Some(d) = old_app.parent() {
                fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            }
            rename_retry(&root_app, &old_app).map_err(|e| {
                format!("cannot move {} aside (is the launcher or the game using it?): {e}", root_app.display())
            })?;
        }
        rename_retry(&staged_app, &root_app).map_err(|e| format!("cannot put {} in place: {e}", root_app.display()))?;
        Ok(())
    };
    if let Err(e) = swap() {
        restore_app(&root_app, &old_app, had_app);
        rollback_pkg(&done);
        return Err(format!("{e} Nothing was changed."));
    }
    // the payload is the new one from here on. old/app stays for rebuild_needed, which compares the new payload against it;
    // the next update (and cleanup() at the next start) removes it.
    if let Err(e) = sync_runtime_dlls(&root_app, game_dir, &old_app) {
        restore_app(&root_app, &old_app, had_app);
        rollback_pkg(&done);
        return Err(format!("{e} Nothing was changed."));
    }
    // everything is in place, so the flat payload an install from before #92 phase 2 keeps at the root is dead weight now.
    // Deliberately the last step: nothing may delete before the update is known to have worked, because a rollback has to be
    // able to put the old payload back.
    drop_flat_payload(install);
    Ok(())
}

/// Compares two files without loading whole multi-hundred-MB DLLs into memory: checks length first, then streams
/// in chunks (returning `Err` if either file cannot be opened/read so callers fail closed instead of silently skipping).
fn files_equal(a: &Path, b: &Path) -> std::io::Result<bool> {
    if fs::metadata(a)?.len() != fs::metadata(b)?.len() {
        return Ok(false);
    }
    let mut fa = fs::File::open(a)?;
    let mut fb = fs::File::open(b)?;
    let mut ba = vec![0u8; 256 * 1024];
    let mut bb = vec![0u8; 256 * 1024];
    loop {
        let na = fa.read(&mut ba)?;
        if na == 0 {
            return Ok(fb.read(&mut bb[..1])? == 0);
        }
        let mut got = 0;
        while got < na {
            let nb = fb.read(&mut bb[got..na])?;
            if nb == 0 {
                return Ok(false);
            }
            got += nb;
        }
        if ba[..na] != bb[..na] {
            return Ok(false);
        }
    }
}

/// Compares a directory under `install` against the backup saved aside under `update/old` (because `tar -m` gives all
/// unpacked files the current timestamp). Returns `Some(reason)` when files were added, removed, modified, or unreadable.
fn dir_changed(install: &Path, old_dir: &Path, rel_dir: &str, missing_or_list_reason: &str) -> Option<String> {
    let new_d = install.join(rel_dir);
    let old_d = old_dir.join(rel_dir);
    if !new_d.is_dir() && !old_d.is_dir() {
        return None;
    }
    let keep = |p: &PathBuf| !p.extension().is_some_and(|e| e.eq_ignore_ascii_case("pdb"));
    let mut new_files: Vec<PathBuf> = walk(&new_d).into_iter().filter(keep).collect();
    let mut old_files: Vec<PathBuf> = walk(&old_d).into_iter().filter(keep).collect();
    new_files.sort();
    old_files.sort();
    if new_files != old_files {
        return Some(missing_or_list_reason.into());
    }
    for rel in &new_files {
        match files_equal(&new_d.join(rel), &old_d.join(rel)) {
            Ok(true) => {}
            Ok(false) => return Some(format!("{}/{} changed", rel_dir, crate::dump::fwd(rel))),
            // Fail closed on read/lock errors (e.g. AV scanner holding a file) rather than treating as unchanged.
            Err(_) => return Some(format!("{}/{} could not be verified", rel_dir, crate::dump::fwd(rel))),
        }
    }
    None
}

/// Whether the updated package requires running Set up again. When the package's manifest check is available,
/// consults it directly so routine ABI-compatible `runtime/*.dll` updates already synced by `install()` do not
/// trigger an unnecessary Set up. Otherwise falls back to comparing `xc3/`, `runtime/`, and the shader toolchain
/// against `update/old/` saved aside during `install()`.
pub fn rebuild_needed(install: &Path, game_dir: &Path) -> (Option<bool>, String) {
    if !game_dir.join("xc3_boot.exe").is_file() {
        return (Some(true), "xc3_boot.exe is not built yet".into());
    }
    if let Some(gate) = crate::setup::check_package_manifest_readonly(install, game_dir) {
        return if gate.ok {
            (Some(false), String::new())
        } else {
            (Some(true), gate.reason)
        };
    }
    let old_dir = install.join(WORK).join("old");
    if !old_dir.is_dir() {
        return (None, String::new());
    }
    // the payload lives in app/ (#92 phase 2); install() saves the previous one aside under update/old/app, so these paths
    // work on both sides of the comparison
    for (rel_dir, list_reason) in [
        ("app/xc3", "hook tables or stub sources changed"),
        ("app/runtime", "runtime libraries changed"),
        ("app/tools/spirv_harness", "shader translator changed"),
        ("app/tools/shader-cache", "shader cache scripts changed"),
        ("app/tools/shader", "shader patch scripts changed"),
    ] {
        if let Some(reason) = dir_changed(install, &old_dir, rel_dir, list_reason) {
            return (Some(true), reason);
        }
    }
    (Some(false), String::new())
}

/// At start: removes what an earlier update left behind (the previous version, downloads, the unpacked package).
pub fn cleanup(install: &Path) {
    let work = install.join(WORK);
    if work.is_dir() {
        let _ = fs::remove_dir_all(work.join("old"));
        let _ = fs::remove_dir_all(work.join("stage"));
        if let Ok(rd) = fs::read_dir(&work) {
            for e in rd.flatten() {
                if e.path().extension().is_some_and(|x| x == "part") {
                    let _ = fs::remove_file(e.path());
                }
            }
        }
        let _ = fs::remove_dir(&work); // only when empty: a finished download is kept for a retry
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unpacking_tolerates_only_time_errors() {
        // #129: tar could not set the file times (some Windows file systems); the files themselves were written
        assert!(only_time_errors("fefw-recomp-0.1.7/fefw.exe: Can't restore time: Invalid argument\nfefw-recomp-0.1.7/LEGAL.txt: Can't restore time: Invalid argument\n"));
        assert!(only_time_errors("a: Can't restore time: Invalid argument\ntar.exe: Error exit delayed from previous errors.\n"));
        assert!(!only_time_errors("a: Can't restore time: Invalid argument\ntar: b: Cannot open: Permission denied\n"));
        assert!(!only_time_errors("tar.exe: Error exit delayed from previous errors.\n"));
        assert!(!only_time_errors("fefw-recomp-0.1.7/a: Cannot open: No space left on device"));
        assert!(!only_time_errors(""));
    }

    #[test]
    fn versions() {
        assert_eq!(parse_version("v0.1.2"), Some((0, 1, 2)));
        assert_eq!(parse_version("1.10"), Some((1, 10, 0)));
        assert_eq!(parse_version("0.2.0-rc1"), Some((0, 2, 0)));
        assert!(parse_version("0.1.10") > parse_version("0.1.9"));
        assert_eq!(parse_version("dev"), None);
    }

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("fefw-upd-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }
    fn put(p: PathBuf, s: &str) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, s).unwrap();
    }
    fn get(p: PathBuf) -> String {
        fs::read_to_string(p).unwrap_or_else(|_| "<none>".into())
    }

    #[test]
    fn install_replaces_package_files_only() {
        let (inst, top, old) = (tmp("i1"), tmp("t1"), tmp("o1").join("old"));
        put(inst.join("app/runtime/xc3_rt.dll"), "old dll");
        put(inst.join("app/tools/a.py"), "old a");
        put(inst.join("app/tools/gone.py"), "stale");
        put(inst.join("nxrt.ini"), "player ini");
        put(inst.join("save/x"), "player save");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        put(top.join("tools/a.py"), "new a");
        put(top.join("tools/sub/b.py"), "new b");
        install(&inst, &top, &old).unwrap();
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "new dll");
        assert_eq!(get(inst.join("app/tools/a.py")), "new a");
        assert_eq!(get(inst.join("app/tools/sub/b.py")), "new b");
        assert!(!inst.join("app/tools/gone.py").exists(), "a file the new payload does not have goes");
        assert_eq!(get(inst.join("nxrt.ini")), "player ini");
        assert_eq!(get(inst.join("save/x")), "player save");
        // the previous payload is kept whole for rebuild_needed
        assert_eq!(get(old.join("app/runtime/xc3_rt.dll")), "old dll");
        assert_eq!(get(old.join("app/tools/gone.py")), "stale");
        // and nothing of the payload is at the root any more
        assert!(!inst.join("runtime").exists());
        assert!(!inst.join("tools").exists());
    }

    #[test]
    fn install_adds_language_tables_without_replacing_the_players_own() {
        let (inst, top, old) = (tmp("i3"), tmp("t3"), tmp("o3").join("old"));
        put(inst.join("locales/zh.ini"), "the player's own zh");
        put(inst.join("locales/mine.ini"), "a table the player wrote");
        put(top.join("locales/zh.ini"), "the shipped zh");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        install(&inst, &top, &old).unwrap();
        // the shipped table does not overwrite the copy already there
        assert_eq!(get(inst.join("locales/zh.ini")), "the player's own zh");
        // and a table only the player has is not treated as stale
        assert_eq!(get(inst.join("locales/mine.ini")), "a table the player wrote");
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "new dll");

        // with no copy there yet, the shipped table is put in place
        let (inst2, top2, old2) = (tmp("i4"), tmp("t4"), tmp("o4").join("old"));
        put(top2.join("locales/zh.ini"), "the shipped zh");
        put(top2.join("runtime/xc3_rt.dll"), "new dll");
        install(&inst2, &top2, &old2).unwrap();
        assert_eq!(get(inst2.join("locales/zh.ini")), "the shipped zh");
    }

    #[test]
    fn install_rolls_back_on_failure() {
        let (inst, top, old) = (tmp("i2"), tmp("t2"), tmp("o2").join("old"));
        put(inst.join("app/runtime/xc3_rt.dll"), "old dll");
        put(inst.join("app/tools/a.py"), "old a");
        put(inst.join("app/tools/gone.py"), "stale");
        put(inst.join("zz"), "a file where the new package has a folder");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        put(top.join("tools/a.py"), "new a");
        put(top.join("zz/inner"), "cannot go under a file");
        // zz is a file in the install but a folder in the package: zz/inner cannot be created, after the other files moved
        assert!(install(&inst, &top, &old).is_err());
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "old dll");
        assert_eq!(get(inst.join("app/tools/a.py")), "old a");
        assert_eq!(get(inst.join("app/tools/gone.py")), "stale");
        assert_eq!(get(inst.join("zz")), "a file where the new package has a folder");
    }

    #[test]
    fn install_puts_a_flat_package_in_app_and_leaves_the_root_alone() {
        // #92 phase 2: the zip is flat, the install is not. The 5 payload folders end up in app/; fonts/, licenses/, the
        // launcher and every player file stay at the root.
        let (inst, top, old) = (tmp("flat-i"), tmp("flat-t"), tmp("flat-o").join("old"));
        put(inst.join("xc3_boot.exe"), "exe");
        put(inst.join("nxrt.ini"), "player ini");
        put(inst.join("shader_cache/spirv/code_1.spv"), "shader");
        put(inst.join("build/exefs-patched/main"), "patched");
        for d in PAYLOAD_DIRS {
            put(top.join(format!("{d}/file.txt")), d);
        }
        put(top.join("tools/python/python.exe"), "python");
        put(top.join("fonts/font.otf"), "font");
        put(top.join("licenses/LICENSE"), "license");
        put(top.join("voice_subtitles/en.json"), "{}");
        put(top.join("xc3-launcher.exe"), "launcher v2");
        put(top.join("README.txt"), "readme v2");
        install(&inst, &top, &old).unwrap();
        for d in PAYLOAD_DIRS {
            assert!(inst.join("app").join(d).is_dir(), "app/{d} must be there");
            assert!(!inst.join(d).exists(), "{d} must not be left at the root");
        }
        assert_eq!(get(inst.join("app/tools/python/python.exe")), "python");
        assert_eq!(get(inst.join("app/runtime/file.txt")), "runtime");
        assert_eq!(get(inst.join("fonts/font.otf")), "font", "fonts/ stays at the root");
        assert_eq!(get(inst.join("licenses/LICENSE")), "license");
        assert_eq!(get(inst.join("voice_subtitles/en.json")), "{}");
        assert_eq!(get(inst.join("xc3-launcher.exe")), "launcher v2");
        assert_eq!(get(inst.join("README.txt")), "readme v2");
        assert_eq!(get(inst.join("nxrt.ini")), "player ini");
        assert_eq!(get(inst.join("shader_cache/spirv/code_1.spv")), "shader", "shader_cache/ never moves");
        assert_eq!(get(inst.join("build/exefs-patched/main")), "patched");
        assert!(!inst.join("app/xc3_boot.exe").exists(), "the exe stays at the root: its DLLs are found beside it");
    }

    /// An install from before #92 phase 2: the payload is flat at the root, the player's files are next to it.
    fn flat_install(inst: &Path) {
        put(inst.join("runtime/xc3_rt.dll"), "old dll");
        put(inst.join("runtime/xc3_rt.lib"), "old lib");
        put(inst.join("tools/python/python.exe"), "old python");
        put(inst.join("engine/xc3_setup.py"), "old engine");
        put(inst.join("xc3/sites/main.txt"), "old sites");
        put(inst.join("third_party/nxrecomp/x.h"), "old h");
        put(inst.join("xc3_boot.exe"), "exe");
        put(inst.join("nxrt.ini"), "player ini");
        put(inst.join("save/x.sav"), "save");
        put(inst.join("fonts/font.otf"), "font");
        put(inst.join("upscalers/fsr/x.dll"), "upscaler");
        put(inst.join("shader_cache/spirv/code_1.spv"), "shader");
    }

    #[test]
    fn install_drops_the_flat_payload_left_at_the_root() {
        let (inst, top, old) = (tmp("drop-i"), tmp("drop-t"), tmp("drop-o").join("old"));
        flat_install(&inst);
        for d in PAYLOAD_DIRS {
            put(top.join(format!("{d}/file.txt")), "new");
        }
        put(top.join("tools/python/python.exe"), "new python");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        put(top.join("xc3-launcher.exe"), "launcher v2");
        install(&inst, &top, &old).unwrap();

        for d in PAYLOAD_DIRS {
            assert!(!inst.join(d).exists(), "the flat {d} the old install kept at the root must be gone");
        }
        assert_eq!(get(inst.join("app/tools/python/python.exe")), "new python");
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "new dll");
        // and nothing the player owns was touched
        assert_eq!(get(inst.join("nxrt.ini")), "player ini");
        assert_eq!(get(inst.join("save/x.sav")), "save");
        assert_eq!(get(inst.join("fonts/font.otf")), "font");
        assert_eq!(get(inst.join("upscalers/fsr/x.dll")), "upscaler");
        assert_eq!(get(inst.join("shader_cache/spirv/code_1.spv")), "shader");
        assert_eq!(get(inst.join("xc3-launcher.exe")), "launcher v2");
        assert_eq!(get(inst.join("xc3_boot.exe")), "exe");
    }

    /// A running program whose image is inside the folder: Windows cannot delete a mapped file, so removing that folder
    /// fails. A Rust file handle is no use here - it is opened with FILE_SHARE_DELETE, so the file stays deletable.
    #[cfg(windows)]
    fn hold_image_in(dir: &Path) -> Option<std::process::Child> {
        let comspec = std::env::var_os("COMSPEC").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("cmd.exe"));
        let image = dir.join("held.exe");
        fs::copy(comspec, &image).ok()?;
        std::process::Command::new(&image)
            .args(["/d", "/c", "ping -n 20 127.0.0.1"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .ok()
    }

    #[cfg(windows)]
    #[test]
    fn install_keeps_going_when_the_old_payload_cannot_be_removed() {
        let (inst, top, old) = (tmp("keep-i"), tmp("keep-t"), tmp("keep-o").join("old"));
        flat_install(&inst);
        for d in PAYLOAD_DIRS {
            put(top.join(format!("{d}/file.txt")), "new");
        }
        put(top.join("tools/python/python.exe"), "new python");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        // a program still running out of the old tools/ (a player's own tool, a scanner) keeps that folder
        let Some(mut held) = hold_image_in(&inst.join("tools")) else {
            eprintln!("skipped: no helper program could be started");
            return;
        };
        let installed = install(&inst, &top, &old);
        let _ = held.kill();
        let _ = held.wait();
        installed.expect("an old payload that cannot be removed must not fail the update");

        assert!(inst.join("tools/held.exe").is_file(), "the folder that could not go is left for next time");
        assert!(!inst.join("runtime").exists(), "the folders after it still go");
        assert_eq!(get(inst.join("app/tools/python/python.exe")), "new python");
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "new dll");
        assert_eq!(get(inst.join("nxrt.ini")), "player ini");
        let _ = fs::remove_dir_all(&inst);
    }

    #[test]
    fn install_syncs_runtime_dlls_beside_boot_exe_and_preserves_player_dlls() {
        // 1) Separate game_dir with existing xc3_boot.exe: the payload's runtime/*.dll sync beside it, stale runtime DLL
        //    removed, player-added DLL kept, and temp backup folder cleaned up.
        let (inst, game, top, old) = (tmp("sync-i1"), tmp("sync-g1"), tmp("sync-t1"), tmp("sync-o1").join("old"));
        put(inst.join("app/runtime/xc3_rt.dll"), "rt-v1");
        put(inst.join("app/runtime/avcodec-62.dll"), "ff-old");
        put(game.join("xc3_boot.exe"), "exe");
        put(game.join("xc3_rt.dll"), "rt-v1");
        put(game.join("avcodec-62.dll"), "ff-old");
        put(game.join("amd_fidelityfx_upscaler_vk.dll"), "player-fsr");
        put(top.join("runtime/xc3_rt.dll"), "rt-v2");
        put(top.join("runtime/xc3_rt.map"), "map-v2");
        put(top.join("runtime/avcodec-63.dll"), "ff-new");
        put(game.join("xc3_rt.map"), "map-v1");

        install_with_game_dir(&inst, &game, &top, &old).unwrap();
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "rt-v2");
        assert_eq!(get(game.join("xc3_rt.dll")), "rt-v2");
        // The map follows the DLL: an old map beside a new DLL is refused by the runtime, so it would show offsets.
        assert_eq!(get(game.join("xc3_rt.map")), "map-v2", "the runtime map is synced with its DLL");
        assert_eq!(get(game.join("avcodec-63.dll")), "ff-new");
        assert!(!game.join("avcodec-62.dll").exists(), "obsolete shipped runtime DLL must be removed beside exe");
        assert_eq!(get(game.join("amd_fidelityfx_upscaler_vk.dll")), "player-fsr", "player DLL must stay untouched");
        assert!(!game.join(".update-old-dlls").exists());

        // 2) Fresh install without xc3_boot.exe: runtime/*.dll must NOT be copied to root yet.
        let (inst2, top2, old2) = (tmp("sync-i2"), tmp("sync-t2"), tmp("sync-o2").join("old"));
        put(inst2.join("app/runtime/xc3_rt.dll"), "rt-v1");
        put(top2.join("runtime/xc3_rt.dll"), "rt-v2");
        install(&inst2, &top2, &old2).unwrap();
        assert_eq!(get(inst2.join("app/runtime/xc3_rt.dll")), "rt-v2");
        assert!(!inst2.join("xc3_rt.dll").exists());
    }

    #[test]
    fn install_rolls_back_the_app_swap_when_the_payload_is_in_use() {
        // A handle under app/ (the running launcher's own loaded files are one) keeps Windows from renaming the folder.
        // The root files were already replaced by then: they have to go back too.
        let (inst, top, old) = (tmp("sw-i"), tmp("sw-t"), tmp("sw-o").join("old"));
        put(inst.join("app/runtime/xc3_rt.dll"), "old dll");
        put(inst.join("app/tools/a.py"), "old a");
        put(inst.join("xc3-launcher.exe"), "launcher v1");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        put(top.join("tools/a.py"), "new a");
        put(top.join("xc3-launcher.exe"), "launcher v2");

        let held = fs::File::open(inst.join("app/tools/a.py")).unwrap();
        assert!(install(&inst, &top, &old).is_err());
        drop(held);

        assert_eq!(get(inst.join("app/tools/a.py")), "old a", "the previous payload must still be there");
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "old dll");
        assert_eq!(get(inst.join("xc3-launcher.exe")), "launcher v1", "the root files must be put back");
        assert!(!old.join("app").exists(), "the previous payload must not be left in update/old");
    }

    #[test]
    fn install_restores_the_previous_app_when_the_dll_sync_fails() {
        // The payload is already the new one when the DLL sync fails: the previous tree has to come back out of
        // update/old/app, or the player loses the whole program folder.
        let (inst, game, top, old) = (tmp("ra-i"), tmp("ra-g"), tmp("ra-t"), tmp("ra-o").join("old"));
        put(inst.join("app/tools/old-only.py"), "only in v1");
        put(inst.join("app/tools/a.py"), "a-v1");
        put(inst.join("app/runtime/z_fail.dll"), "z-v1");
        put(game.join("xc3_boot.exe"), "exe");
        put(game.join("z_fail.dll"), "z-v1");
        // Block z_fail.dll staging: the sync fails after the swap
        put(game.join(".z_fail.dll.upd-new/blocker"), "dir-blocker");
        put(top.join("runtime/z_fail.dll"), "z-v2");
        put(top.join("tools/a.py"), "a-v2");
        put(top.join("tools/new-only.py"), "only in v2");

        assert!(install_with_game_dir(&inst, &game, &top, &old).is_err());
        assert_eq!(get(inst.join("app/tools/old-only.py")), "only in v1", "the previous payload must come back whole");
        assert_eq!(get(inst.join("app/tools/a.py")), "a-v1");
        assert_eq!(get(inst.join("app/runtime/z_fail.dll")), "z-v1");
        assert!(!inst.join("app/tools/new-only.py").exists(), "the new payload must be gone");
        assert_eq!(get(game.join("z_fail.dll")), "z-v1", "the game folder DLL must roll back");
        assert!(!game.join(".update-old-dlls").exists());
        assert!(!old.join("app").exists(), "the payload moved back out of update/old");
    }

    #[test]
    fn install_syncs_runtime_dlls_from_the_app_payload() {
        // the source is app/runtime, not a runtime/ folder at the root: an install that still has one (from before the
        // migration) must not have its stale copy synced beside the exe
        let (inst, game, top, old) = (tmp("src-i"), tmp("src-g"), tmp("src-t"), tmp("src-o").join("old"));
        put(inst.join("app/runtime/xc3_rt.dll"), "rt-v1");
        put(inst.join("app/runtime/gone-63.dll"), "ff-old");
        put(inst.join("runtime/xc3_rt.dll"), "rt-v0-residue");
        put(game.join("xc3_boot.exe"), "exe");
        put(game.join("xc3_rt.dll"), "rt-v1");
        put(game.join("gone-63.dll"), "ff-old");
        put(top.join("runtime/xc3_rt.dll"), "rt-v2");
        put(top.join("runtime/new-64.dll"), "ff-new");

        install_with_game_dir(&inst, &game, &top, &old).unwrap();
        assert_eq!(get(game.join("xc3_rt.dll")), "rt-v2", "the DLL beside the exe comes from app/runtime");
        assert_eq!(get(game.join("new-64.dll")), "ff-new");
        assert!(!game.join("gone-63.dll").exists(), "a DLL the new payload no longer ships goes");
        assert_eq!(get(inst.join("app/runtime/xc3_rt.dll")), "rt-v2");
        assert_eq!(get(inst.join("runtime/xc3_rt.dll")), "rt-v0-residue", "the residue at the root is left alone");
    }

    #[test]
    fn install_rolls_back_runtime_dlls_and_package_on_dll_sync_failure() {
        let (inst, game, top, old) = (tmp("rb-dll-i"), tmp("rb-dll-g"), tmp("rb-dll-t"), tmp("rb-dll-o").join("old"));
        put(inst.join("app/runtime/a_ok.dll"), "a-v1");
        put(inst.join("app/runtime/z_fail.dll"), "z-v1");
        put(inst.join("app/tools/a.py"), "tool-v1");
        put(game.join("xc3_boot.exe"), "exe");
        put(game.join("a_ok.dll"), "a-v1");
        put(game.join("z_fail.dll"), "z-v1");
        // Block z_fail.dll staging AFTER a_ok.dll has already been replaced, so we prove mid-sync rollback works.
        put(game.join(".z_fail.dll.upd-new/blocker"), "dir-blocker");
        put(top.join("runtime/a_ok.dll"), "a-v2");
        put(top.join("runtime/z_fail.dll"), "z-v2");
        put(top.join("tools/a.py"), "tool-v2");

        assert!(install_with_game_dir(&inst, &game, &top, &old).is_err());
        assert_eq!(get(inst.join("app/runtime/a_ok.dll")), "a-v1", "package runtime DLL must roll back");
        assert_eq!(get(inst.join("app/runtime/z_fail.dll")), "z-v1", "package runtime DLL must roll back");
        assert_eq!(get(inst.join("app/tools/a.py")), "tool-v1", "package tool must roll back");
        assert_eq!(get(game.join("a_ok.dll")), "a-v1", "already-replaced game_dir DLL must roll back to v1");
        assert_eq!(get(game.join("z_fail.dll")), "z-v1");
        assert!(!game.join(".update-old-dlls").exists());
    }

    #[test]
    fn release_selection_includes_prereleases_and_picks_dist_zip() {
        let list = serde_json::json!([
            {
                "tag_name": "v0.2.3-draft",
                "draft": true,
                "prerelease": true,
                "assets": [{"name": "XC3-package-dist-0.2.3.zip", "browser_download_url": "https://x/0.2.3.zip", "size": 10, "digest": "sha256:aa"}]
            },
            {
                "tag_name": "v0.2.1",
                "draft": false,
                "prerelease": true,
                "assets": [{"name": "XC3-package-dist-0.2.1.zip", "browser_download_url": "https://x/0.2.1.zip", "size": 20, "digest": "sha256:bb"}]
            },
            {
                "tag_name": "v0.2.2",
                "draft": false,
                "prerelease": true,
                "assets": [
                    {"name": "xc3-launcher-0.2.2-src.zip", "browser_download_url": "https://x/src.zip", "size": 1, "digest": "sha256:cc"},
                    {"name": "XC3-package-dist-0.2.2.zip", "browser_download_url": "https://x/0.2.2.zip", "size": 30, "digest": "sha256:dd"}
                ]
            }
        ]);
        let rel = select_latest_release(&list).unwrap();
        assert_eq!(rel.version, "0.2.2");
        assert_eq!(rel.asset_name, "XC3-package-dist-0.2.2.zip");
        assert_eq!(rel.sha256, "dd");
    }

    #[test]
    fn rebuild_needed_tracks_boot_exe_xc3_runtime_and_shader_harness() {
        let inst = tmp("rb1");
        let old = inst.join(WORK).join("old");
        // the payload lives in app/, on both sides: install() saves the previous one to update/old/app (#92 phase 2)
        put(inst.join("app/xc3/sites/main.txt"), "same");
        put(old.join("app/xc3/sites/main.txt"), "same");
        put(inst.join("app/runtime/xc3_rt.dll"), "dll-v1");
        put(old.join("app/runtime/xc3_rt.dll"), "dll-v1");
        put(inst.join("app/tools/spirv_harness/Ryujinx.Graphics.Shader.dll"), "tr-v1");
        put(old.join("app/tools/spirv_harness/Ryujinx.Graphics.Shader.dll"), "tr-v1");
        assert_eq!(rebuild_needed(&inst, &inst).0, Some(true));
        put(inst.join("xc3_boot.exe"), "exe");
        assert_eq!(rebuild_needed(&inst, &inst), (Some(false), String::new()));

        // Runtime DLL change must trigger Set up so the new DLL is synced / manifest-checked.
        put(inst.join("app/runtime/xc3_rt.dll"), "dll-v2");
        let (need, why) = rebuild_needed(&inst, &inst);
        assert_eq!(need, Some(true));
        assert!(why.contains("app/runtime/xc3_rt.dll"), "unexpected reason: {why}");
        put(inst.join("app/runtime/xc3_rt.dll"), "dll-v1");

        // Shader translator change (including Spv.Generator.dll / AmpereDecoder.dll) must trigger Set up;
        // debug-symbol .pdb changes must not.
        put(inst.join("app/tools/spirv_harness/spirv_harness.pdb"), "pdb-v2");
        put(old.join("app/tools/spirv_harness/spirv_harness.pdb"), "pdb-v1");
        assert_eq!(rebuild_needed(&inst, &inst), (Some(false), String::new()));

        put(inst.join("app/tools/spirv_harness/Spv.Generator.dll"), "spv-v2");
        put(old.join("app/tools/spirv_harness/Spv.Generator.dll"), "spv-v1");
        let (need, why) = rebuild_needed(&inst, &inst);
        assert_eq!(need, Some(true));
        assert!(why.contains("app/tools/spirv_harness/Spv.Generator.dll"), "unexpected reason: {why}");
        put(inst.join("app/tools/spirv_harness/Spv.Generator.dll"), "spv-v1");

        // Same-length byte change must be caught by streaming comparison too.
        put(inst.join("app/tools/spirv_harness/Ryujinx.Graphics.Shader.dll"), "tr-v2");
        let (need, why) = rebuild_needed(&inst, &inst);
        assert_eq!(need, Some(true));
        assert!(why.contains("app/tools/spirv_harness/"), "unexpected reason: {why}");
        put(inst.join("app/tools/spirv_harness/Ryujinx.Graphics.Shader.dll"), "tr-v1");

        // Hook table change still triggers Set up.
        put(inst.join("app/xc3/sites/main.txt"), "changed");
        let (need, why) = rebuild_needed(&inst, &inst);
        assert_eq!(need, Some(true));
        assert!(why.contains("app/xc3/sites/main.txt"), "unexpected reason: {why}");
    }

    /// End to end against GitHub: XC3_UPDATE_TEST_DIR = an unpacked older package.
    /// cargo test --release -- --ignored update_end_to_end --nocapture
    #[test]
    #[ignore]
    fn update_end_to_end() {
        let install = PathBuf::from(std::env::var("XC3_UPDATE_TEST_DIR").expect("XC3_UPDATE_TEST_DIR"));
        let rel = latest().expect("latest");
        println!("latest {} {} {} sha256 {}", rel.version, rel.asset_name, rel.size, rel.sha256);
        let shared = Shared::default();
        let emit = |s: Status| {
            if s.phase != "download" || s.done % (16 << 20) < 200_000 {
                println!("{} {} {}/{} {}", s.state, s.phase, s.done, s.total, s.message)
            }
        };
        let run = Run { shared: &shared, install: install.clone(), game_dir: install.clone(), emit: &emit };
        let st = run.run(&rel).expect("update");
        println!("done: {} rebuild {:?} ({})", st.message, st.rebuild, st.rebuild_reason);
        assert!(install.join("app/runtime/xc3_rt.dll").is_file() && install.join("app/engine/xc3_setup.py").is_file());
        // the previous version is kept aside until the next start (an old flat install has no app/ to keep: its launcher files are)
        assert!(install.join("update/old").is_dir());
        cleanup(&install);
        assert!(!install.join("update/old").exists());
        // #92 phase 2, L1: the swapped-in payload says which version it is, so the next start can tell it from a zip the
        // player unpacked by hand. A package published before the marker existed is recorded as unknown, which is fine.
        assert!(install.join("app/.payload").is_file());
    }

    // ---- #92 phase 2, L1: the .payload marker --------------------------------------------------------------------

    fn marker(app: &Path) -> serde_json::Value {
        serde_json::from_str(&get(app.join(".payload"))).unwrap_or_else(|e| panic!("no usable .payload ({e})"))
    }

    #[test]
    fn assemble_app_records_the_payload_version() {
        let top = tmp("pv-t1");
        for d in PAYLOAD_DIRS {
            put(top.join(format!("{d}/file.txt")), d);
        }
        put(top.join("tools/python/python.exe"), "python");
        put(top.join("PAYLOAD-VERSION"), "0.3.2\n");
        let app = assemble_app(&top).unwrap();
        let m = marker(&app);
        assert_eq!(m["version"], "0.3.2", "one line, trimmed");
        assert_eq!(m["from"], "update");
        let written = m["written"].as_str().unwrap();
        assert_eq!(written.len(), 20, "2026-11-29T05:12:34Z: {written}");
        assert!(written.ends_with('Z') && written.as_bytes()[10] == b'T', "{written}");
    }

    #[test]
    fn assemble_app_records_unknown_without_a_version_file() {
        let top = tmp("pv-t2");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        let app = assemble_app(&top).unwrap();
        assert_eq!(marker(&app)["version"], "unknown", "a package with no marker is not guessed at");
    }

    #[test]
    fn assemble_app_records_the_version_of_a_package_that_ships_app() {
        let top = tmp("pv-t3");
        put(top.join("app/tools/python/python.exe"), "python");
        put(top.join("PAYLOAD-VERSION"), "0.3.3");
        let app = assemble_app(&top).unwrap();
        assert_eq!(app, top.join("app"));
        assert_eq!(marker(&app)["version"], "0.3.3");
    }

    #[test]
    fn a_payload_marker_that_cannot_be_written_does_not_fail_the_assembly() {
        let top = tmp("pv-t4");
        put(top.join("runtime/xc3_rt.dll"), "new dll");
        put(top.join("PAYLOAD-VERSION"), "0.3.2");
        // a folder where the marker goes: fs::write cannot replace it, and the update must not care
        fs::create_dir_all(top.join("app/.payload")).unwrap();
        let app = assemble_app(&top).expect("a marker that cannot be written must not fail the assembly");
        assert_eq!(get(app.join("runtime/xc3_rt.dll")), "new dll");
    }

    #[test]
    fn the_marker_timestamp_is_iso8601_utc() {
        assert_eq!(iso8601_utc(0), "1970-01-01T00:00:00Z");
        assert_eq!(iso8601_utc(1_700_000_000), "2023-11-14T22:13:20Z");
        assert_eq!(iso8601_utc(951_782_400), "2000-02-29T00:00:00Z", "a leap day");
        assert_eq!(iso8601_utc(1_767_225_600), "2026-01-01T00:00:00Z");
    }
}
