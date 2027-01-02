#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""One entry point for a first run of the XC3 NS2 recompilation.

    python xc3_setup.py --repo <checkout> --install <folder> --nup <dump>.nup [--dry-run]

Steps, each skipped when its artifact is already there:
    doctor   tools/setup/doctor.ps1 -Json        what the machine is missing
    sources  nxrecomp tarball (deps.lock.json) + fetch_third_party.ps1
    runtime  the two cmake configures and builds (BUILD.md 4.1)
    lift     the seven modules to .lib (the repo's tools/build/build.ps1 does the same)
    link     the release split (repo: tools/build/build-release.ps1)
    ingest   a .nup, or a folder that already holds the modules
    done     setup_state.tsv, exefs/ and romfs/ under --install

State lives in <install>/setup/status.json (the launcher reads it) and setup/setup.log.
Nothing is written into the dump; the romfs is linked, never copied.
"""
import argparse
import collections
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import time
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

MODULES = ["main", "sdk", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "rtld"]
STATE_FILE = "status.json"
LOG_FILE = "setup.log"


def now():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def _redact_home(text):
    home = os.path.expanduser("~")
    return text.replace(home, "%USERPROFILE%") if home and home in text else text


class Runner:
    def __init__(self, install, dry):
        self.install = install
        self.state_dir = install / "setup"
        self.dry = dry
        self.log_path = self.state_dir / LOG_FILE
        self.status_path = self.state_dir / STATE_FILE
        self.status = {"state": "idle", "step": "", "note": "", "started_at": now(), "steps": []}
        self.live = {"detail": "", "percent": None}
        self.last_write = 0.0
        self._status_warned = False   # the one "cannot write status.json" line (issue #202); see write_status
        # Steps finished and steps in the page's list: the launcher paints its bar from "@progress" lines, and without
        # them it had nothing to paint (an empty bar that never moved, measured 2026-11-18).
        self.done_steps = 0
        self.total_steps = 0
        if not dry:
            self.state_dir.mkdir(parents=True, exist_ok=True)

    def log(self, line):
        stamp = datetime.now().strftime("%H:%M:%S")
        # The log gets pasted into issue reports: the home folder (an account name) is not something to hand out.
        text = "[%s] %s" % (stamp, _redact_home(line))
        print(text, flush=True)
        if not self.dry:
            with open(self.log_path, "a", encoding="utf-8") as f:
                f.write(text + "\n")

    def write_status(self, **kw):
        self.status.update(kw)
        self.status["updated_at"] = now()
        if self.dry:
            return
        text = json.dumps(self.status, indent=1)
        tmp = self.status_path.with_suffix(".tmp")
        last = None
        for attempt in range(3):
            try:
                tmp.write_text(text, encoding="utf-8")
                os.replace(tmp, self.status_path)
                self._status_warned = False
                return
            except OSError as exc:
                last = exc
                if attempt < 2:
                    time.sleep(0.15 * (attempt + 1))
        # status.json is the launcher's progress bar and nothing else reads it: a file that is locked (the
        # launcher polling it, an antivirus scan) or marked read-only must not fail a build that would
        # otherwise finish. It arrived as "Setting up... failed (exit code: 1)" with nothing else wrong
        # (issue #202, 2026-12-07: os.replace raised WinError 5 on every attempt, at the ingest step).
        if not self._status_warned:
            self._status_warned = True
            try:
                self.log("  status: cannot update %s (%s); the build continues without the progress bar"
                         % (self.status_path, last))
            except OSError:
                pass

    def announce(self):
        """One "@progress setup <done> <total>" line: the launcher's bar, and nothing else reads it."""
        print("@progress setup %d %d" % (self.done_steps, self.total_steps), flush=True)

    def step(self, name):
        self.live = {"detail": "", "percent": None}
        self.last_write = 0.0
        self.write_status(state="running", step=name, note="", progress=None)
        self.log("@step " + name)
        self.log("STEP: %s" % name)
        self.announce()
        return time.time()

    def end_step(self, name, started, ok, note=""):
        seconds = round(time.time() - started, 1)
        row = next((s for s in self.status["steps"] if s["name"] == name), None)
        if row is None:
            row = {"name": name}
            self.status["steps"].append(row)
        row.update(state="done" if ok else "failed", seconds=seconds, note=note)
        self.live = {"detail": "", "percent": None}
        if ok:
            self.done_steps += 1
        self.write_status(note=note, progress=None)
        self.log("STEP: %s %s %ss %s" % (name, "done" if ok else "FAILED", seconds, note))
        self.announce()
        return ok

    def note_progress(self, detail, percent=None):
        """Say what the current step is doing, at most once a second.

        A build step runs for minutes and its completion is the only other signal, so a front end polling
        status.json had nothing to show in between - measured 223.6 s of runtime with the file frozen at
        "runtime". The detail also goes into the step's own note, which is the field the checklist renders.
        """
        self.live = {"detail": detail, "percent": percent}
        t = time.time()
        if t - self.last_write < 1.0:
            return
        self.last_write = t
        row = next((s for s in self.status["steps"] if s["name"] == self.status["step"]), None)
        if row is None:
            # step() does not create the row - end_step() does - so the first progress line has to make it,
            # otherwise the detail has nowhere to go and the checklist still shows a blank step.
            row = {"name": self.status["step"], "state": "running", "seconds": 0, "note": ""}
            self.status["steps"].append(row)
        row["note"] = detail
        self.write_status(progress=dict(self.live))

    def run(self, argv, cwd=None, env=None, on_line=None):
        shown = " ".join(str(a) for a in argv)
        self.log("  $ " + shown)
        if self.dry:
            return 0
        full_env = os.environ.copy()
        if env:
            full_env.update(env)
        tail = collections.deque(maxlen=25)
        total_lines = 0
        with open(self.log_path, "a", encoding="utf-8") as logf:
            logf.write("  $ %s\n" % shown)
            logf.flush()
            # Streamed rather than captured: the log used to appear only when the command exited, so a four
            # minute build looked like a hang to anyone watching setup.log.
            try:
                p = subprocess.Popen([str(a) for a in argv], cwd=str(cwd) if cwd else None, env=full_env,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, errors="replace", bufsize=1)
            except OSError as exc:
                msg = "  failed to start %s: %s" % (argv[0], exc)
                self.log(msg)
                logf.write(msg + "\n")
                logf.flush()
                return 127
            with p:
                for line in p.stdout:
                    logf.write("    " + line)
                    logf.flush()
                    stripped = line.rstrip("\r\n")
                    if stripped:
                        total_lines += 1
                        tail.append(stripped)
                    if on_line is not None:
                        on_line(stripped)
                rc = p.wait()
        if rc != 0:
            # The launcher writes xc3_setup.py's stdout into <install>/setup.log and tells the user its last
            # lines say why; child output only went to setup/setup.log, so failing commands (e.g. zig c++ link)
            # left the launcher's log with no error message (issue #21).
            omitted = total_lines - len(tail)
            if omitted > 0:
                print("    ... (%d earlier line(s) omitted; full output in %s)"
                      % (omitted, _redact_home(str(self.log_path))), flush=True)
            for line in tail:
                print("    " + _redact_home(line), flush=True)
            if tail:
                self.log("  command exited %d (full output in %s)" % (rc, self.log_path))
            else:
                self.log("  command exited %d with no output (log: %s)" % (rc, self.log_path))
        return rc


def first_file(*candidates):
    """The first path that exists.

    A checkout keeps the build and setup tools under tools/build and tools/setup; a release package from 0.1.3 keeps
    the old names (tools/bootstrap, tools/shader-cache). One engine runs in both, so it asks which one is there.
    """
    for c in candidates:
        if Path(c).is_file():
            return Path(c)
    return Path(candidates[0])


def find_powershell():
    """Return pwsh when installed, else fall back to built-in Windows PowerShell 5.1 (#58)."""
    candidates = [shutil.which("pwsh")]
    if os.name == "nt":
        sysroot = os.environ.get("SystemRoot") or r"C:\Windows"
        candidates += [
            r"C:\Program Files\PowerShell\7\pwsh.exe",
            shutil.which("powershell"),
            os.path.join(sysroot, "System32", "WindowsPowerShell", "v1.0", "powershell.exe"),
        ]
    for c in candidates:
        if c and Path(c).is_file():
            return str(c)
    return "powershell.exe" if os.name == "nt" else "pwsh"


def pwsh(*args):
    return [find_powershell(), "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", *args]


NINJA_LINE = re.compile(r"^\[(\d+)/(\d+)\]")


def build_progress(r, label):
    """Turn ninja's [done/total] into a percentage, and keep the last other line as the detail.

    cmake drives ninja, so every build step speaks this format; the counter is the only progress a user can
    act on, and without it the status file said "runtime" for four minutes and nothing else.
    """
    def on_line(line):
        s = line.strip()
        m = NINJA_LINE.match(s)
        if m:
            done, total = int(m.group(1)), int(m.group(2))
            r.note_progress("%s %d/%d" % (label, done, total), (done / total) if total else None)
        elif s:
            r.note_progress("%s: %s" % (label, s[:140]))
    return on_line


def import_toolchain(r):
    """Put the toolchain on PATH when XC3_ENV names the script that does it.

    The toolchain lives in a directory that script adds to PATH, so a machine that HAS cmake reports it missing
    unless the script ran first - and the engine then dies on a bare WinError 2 that says nothing useful. This is
    the same failure doctor.ps1 was fixed for; measured 2026-11-17 from a shell that never sourced it.
    """
    script = os.environ.get("XC3_ENV")
    if not script:
        return
    if not Path(script).is_file():
        r.log("  XC3_ENV points at %s, which is not a file; leaving PATH alone" % script)
        return
    try:
        p = subprocess.run([find_powershell(), "-NoProfile", "-Command",
                            ". $env:XC3_ENV *> $null; Write-Output $env:PATH"],
                           capture_output=True, text=True, timeout=180)
    except OSError as exc:
        r.log("  could not run PowerShell to read XC3_ENV: %s" % exc)
        return
    lines = [ln for ln in (p.stdout or "").splitlines() if ln.strip()]
    if p.returncode != 0 or not lines:
        r.log("  XC3_ENV did not yield a PATH (%s)" % (p.stderr or "").strip()[:200])
        return
    os.environ["PATH"] = lines[-1].strip()
    r.log("  toolchain on PATH, taken from %s" % script)


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def nso_ok(path):
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"NSO0"
    except OSError:
        return False


def have_modules(folder):
    return all((folder / m).is_file() and nso_ok(folder / m) for m in MODULES)


def step_doctor(r, repo):
    started = r.step("doctor")
    rc = r.run(pwsh(first_file(repo / "tools" / "setup" / "doctor.ps1", repo / "tools" / "bootstrap" / "doctor.ps1"), "-Json"))
    return r.end_step("doctor", started, rc == 0, "the machine is ready" if rc == 0 else "missing tools, see the log")


def have_nxrecomp(dest):
    return (dest / "recomp").is_dir() and any(dest.rglob("*.py"))


def fetch_nxrecomp(r, repo, spec, dest):
    cache = repo / "work" / "setup" / spec["url"].rsplit("/", 1)[-1]
    cache.parent.mkdir(parents=True, exist_ok=True)
    if not cache.is_file() or sha256_of(cache) != spec["sha256"]:
        r.log("  downloading %s" % spec["url"])
        if r.dry:
            return 0
        with urllib.request.urlopen(spec["url"], timeout=120) as resp, open(cache, "wb") as f:
            shutil.copyfileobj(resp, f)
        got = sha256_of(cache)
        if got != spec["sha256"]:
            r.log("  sha256 mismatch: %s != %s" % (got, spec["sha256"]))
            return 1
    r.log("  unpacking into %s" % dest)
    if r.dry:
        return 0
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(cache, "r:gz") as tf:
        names = tf.getnames()
        top = names[0].split("/")[0] if names else ""
        strip = 1 if top and all(n == top or n.startswith(top + "/") for n in names) else 0
        for member in tf.getmembers():
            parts = member.name.split("/")[strip:]
            name = "/".join(p for p in parts if p)
            if not name:
                continue
            target = dest / name
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                with tf.extractfile(member) as src, open(target, "wb") as out:
                    shutil.copyfileobj(src, out)
    return 0


def step_sources(r, repo):
    started = r.step("sources")
    lock = json.loads(first_file(repo / "tools" / "setup" / "deps.lock.json", repo / "tools" / "bootstrap" / "deps.lock.json").read_text(encoding="utf-8"))
    nx = next((s for s in lock["sources"] if s["name"] == "nxrecomp"), None)
    dest = repo / (nx["dest"] if nx and nx.get("dest") else "third_party/nxrecomp")
    if have_nxrecomp(dest):
        r.log("  nxrecomp already in place")
    elif nx is None:
        return r.end_step("sources", started, False, "deps.lock.json has no nxrecomp entry")
    elif fetch_nxrecomp(r, repo, nx, dest) != 0:
        return r.end_step("sources", started, False, "the recompiler could not be fetched")
    textures = repo / "third_party" / "fefw-recomp" / "tools" / "textures" / "third_party" / "astc-encoder"
    if textures.is_dir():
        r.log("  texture sources already fetched")
    elif r.run(pwsh(repo / "third_party" / "fefw-recomp" / "tools" / "textures" / "scripts" / "fetch_third_party.ps1"), cwd=repo) != 0:
        return r.end_step("sources", started, False, "fetch_third_party.ps1 failed")
    return r.end_step("sources", started, True)


def step_runtime(r, repo):
    started = r.step("runtime")
    runtime = repo / "third_party" / "fefw-recomp" / "runtime"
    gfx = repo / "third_party" / "fefw-recomp" / "build" / "runtime-gfx"
    game = repo / "third_party" / "fefw-recomp" / "build" / "xc3-game-probe"
    cc = ["-DCMAKE_C_COMPILER=clang-cl", "-DCMAKE_CXX_COMPILER=clang-cl"]
    if not (gfx / "build.ninja").is_file():
        if r.run(["cmake", "-S", runtime, "-B", gfx, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                  "-DNXRT_BUILD_GFX=ON", "-DNXRT_BUILD_GAMES=OFF", "-DNXRT_BUILD_TESTS=OFF", *cc]) != 0:
            return r.end_step("runtime", started, False, "the graphics shell could not be configured")
    if r.run(["cmake", "--build", gfx, "--target", "nxrt", "nxrt_gfx"], on_line=build_progress(r, "runtime")) != 0:
        return r.end_step("runtime", started, False, "nxrt/nxrt_gfx did not build")
    if not (game / "build.ninja").is_file():
        if r.run(["cmake", "-S", runtime, "-B", game, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                  "-DNXRT_BUILD_GFX=ON", "-DNXRT_BUILD_GAMES=ON", "-DNXRT_GAMES=xc3ns2",
                  "-DNXRT_TEST_GAME=xc3ns2", "-DNXRT_BUILD_TESTS=OFF", *cc]) != 0:
            return r.end_step("runtime", started, False, "the game module could not be configured")
    if r.run(["cmake", "--build", game, "--target", "nxrt_game_xc3ns2_core", "nxrt_game_xc3ns2_data"],
              on_line=build_progress(r, "runtime")) != 0:
        return r.end_step("runtime", started, False, "nxrt_game_xc3ns2_* did not build")
    return r.end_step("runtime", started, True)


def prepare_patched_exefs(r, repo, install):
    """M3: apply active .pchtxt/.ips mod code patches onto a staging copy (never modifying vanilla exefs).

    Invalidates only modules whose patch state changed since the previous build so Set up incrementally
    re-lifts and re-links without rebuilding unaffected modules. Returns the ExeFS Path to lift/run with.
    """
    vanilla = install / "exefs"
    mods_dir = install / "mods"
    patch_mod = repo / "tools" / "mods" / "exefs_patch.py"
    patched_dir = install / "build" / "exefs-patched"
    applied_file = install / "build" / "m3_applied.json"
    if not vanilla.is_dir() or not patch_mod.is_file():
        return vanilla

    import importlib.util
    spec = importlib.util.spec_from_file_location("xc3_exefs_patch", patch_mod)
    if spec is None or spec.loader is None:
        return vanilla
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    # The game's own patches (the ultrawide UI fit, issue #7): under every mod, and with or without a mods folder.
    builtin = []
    builtin_mod = repo / "tools" / "mods" / "xc3_builtin_patches.py"
    main_nso = vanilla / "main"
    bspec = importlib.util.spec_from_file_location("xc3_builtin_patches", builtin_mod) if builtin_mod.is_file() else None
    if bspec is not None and bspec.loader is not None and main_nso.is_file():
        bmod = importlib.util.module_from_spec(bspec)
        bspec.loader.exec_module(bmod)
        try:
            image = mod.nso_image(main_nso.read_bytes())
        except (OSError, ValueError):
            image = None
        builtin, note = bmod.builtin_patches(mod.read_nso_build_id(main_nso), image)
        r.log("  m3: " + note)

    ini_path = install / "nxrt.ini"
    state = mod.apply_exefs_patches(vanilla, patched_dir, mods_dir, ini_path=ini_path if ini_path.is_file() else None, dry_run=r.dry,
                                    builtin=builtin)
    prev = {}
    if applied_file.is_file():
        try:
            prev = json.loads(applied_file.read_text(encoding="utf-8")).get("modules", {})
        except Exception:
            prev = {}

    changed = [m for m, h in state.get("modules", {}).items() if prev.get(m, "") != h]
    pending_file = install / "build" / "m3_pending.json"
    if changed and not r.dry:
        r.log("  m3: code patches changed for: %s" % ", ".join(changed))
        for m in changed:
            for stale_dir in (
                install / "build" / "lift" / m,
                install / "build" / "obj-zig" / m,
                repo / "xc3" / "build" / "xc3" / "lift" / m,
                repo / "xc3" / "build" / "xc3" / "obj" / m,
            ):
                shutil.rmtree(stale_dir, ignore_errors=True)
            for stale_file in (
                repo / "xc3" / "build" / "xc3" / "lib" / (m + ".lib"),
            ):
                try:
                    stale_file.unlink()
                except FileNotFoundError:
                    pass
        for exe_cand in (install / "xc3_boot.exe", repo / "xc3" / "build" / "xc3" / "boot" / "xc3_boot.exe"):
            try:
                exe_cand.unlink()
            except FileNotFoundError:
                pass
        pending_file.parent.mkdir(parents=True, exist_ok=True)
        pending_file.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
    elif not changed and not applied_file.is_file() and not r.dry:
        pending_file.parent.mkdir(parents=True, exist_ok=True)
        pending_file.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")

    for entry in state.get("applied", []):
        r.log("  m3: %s <- %s (%d record(s))" % (entry["module"], entry["source"], entry["records"]))
    for entry in state.get("unmatched", []):
        r.log("  m3: skipped %s (build_id %s does not match this dump)" % (entry["source"], entry["build_id"]))
    return patched_dir if state.get("active") else vanilla


def finalize_m3_state(r, install):
    """Promote build/m3_pending.json -> m3_applied.json and clear [mods] pending_rebuild after link succeeds."""
    if r.dry:
        return
    pending = install / "build" / "m3_pending.json"
    applied = install / "build" / "m3_applied.json"
    if pending.is_file():
        applied.parent.mkdir(parents=True, exist_ok=True)
        applied.write_text(pending.read_text(encoding="utf-8"), encoding="utf-8")
        try:
            pending.unlink()
        except OSError:
            pass
    ini_path = install / "nxrt.ini"
    if ini_path.is_file():
        lines = ini_path.read_text(encoding="utf-8", errors="replace").splitlines(True)
        in_mods = False
        changed = False
        out = []
        for ln in lines:
            st = ln.strip()
            if st.startswith("[") and st.endswith("]"):
                in_mods = st[1:-1].strip().lower() == "mods"
            elif in_mods and "=" in ln and not st.startswith(("#", ";")):
                k, _ = ln.split("=", 1)
                if k.strip().lower() == "pending_rebuild" and ln.split("=", 1)[1].strip():
                    eol = "\r\n" if ln.endswith("\r\n") else ("\n" if ln.endswith("\n") else "")
                    ln = f"{k.rstrip()} ={eol}"
                    changed = True
            out.append(ln)
        if changed:
            ini_path.write_text("".join(out), encoding="utf-8")


def code_patch_mods(install):
    """The mods whose code patches are compiled into this install's xc3_boot.exe, or [] when there are none.

    A wrong code patch - a Switch 1 cheat whose addresses were never ported, which is the common case - yields a
    binary that dies on start-up. The headless prefill is the first thing to run that binary, so the failure lands on
    the shaders step and reads like a graphics fault. Naming the mods is what turns it into something a player can
    act on (issue #75).
    """
    state = Path(install) / "build" / "exefs-patched" / "m3_state.json"
    if not state.is_file():
        return []
    try:
        applied = json.loads(state.read_text(encoding="utf-8")).get("applied") or []
    except (OSError, ValueError):
        return []
    mods = []
    for entry in applied:
        name = str(entry.get("mod") or str(entry.get("source", "")).split(":", 1)[0]).strip()
        if name and name not in mods:
            mods.append(name)
    return mods


def step_lift(r, repo, install, jobs=0):
    started = r.step("lift")
    exefs_dir = prepare_patched_exefs(r, repo, install)
    lib = repo / "xc3" / "build" / "xc3" / "lib"
    # The lift, not the libraries: the link below compiles the lifted C++ itself, so -LiftOnly never produces the .lib
    # files this used to look for (and looking for them would re-run the lift on every setup).
    lift = repo / "xc3" / "build" / "xc3" / "lift"
    obj = repo / "xc3" / "build" / "xc3" / "obj"
    manifest = load_install_manifest(install)
    want_lift = lift_inputs_hash(repo, exefs_dir)
    prev_lift = manifest.get("lift")
    drop_stale_lift(r, prev_lift, want_lift, lift, obj)
    all_lifted = all((lift / m / ("module_%s.cpp" % m)).is_file() for m in MODULES)
    if all_lifted and prev_lift == want_lift:
        return r.end_step("lift", started, True, "the lifted code is already there")
    # -LiftOnly: the link below builds the release split with Zig, which compiles the lift itself. The clang-cl objects
    # this script would produce are not used by it (and the stub link at its end fails by design), so the lift is all a
    # checkout needs from here.
    argv = pwsh(repo / "tools" / "build" / "build.ps1", "-Exefs", exefs_dir, "-Run:$false", "-LiftOnly",
                "-Modules", ",".join(MODULES), "-LiftDir", lift, "-ObjDir", obj, "-LibDir", lib)
    if jobs > 0:
        # The build script's own default is 10 concurrent clang-cl, which is what it takes to run the largest
        # translation units out of memory on a busy machine: measured 10 failures that each compiled in 2-4 s by
        # hand. A front end that knows the machine can say otherwise.
        r.log("  jobs: %d" % jobs)
        argv += ["-Jobs", str(jobs)]
    rc = r.run(argv, cwd=repo, on_line=build_progress(r, "lift"))
    if rc == 0:
        manifest["lift"] = want_lift
        save_install_manifest(install, manifest, dry=r.dry)
    return r.end_step("lift", started, rc == 0, "" if rc == 0 else "build.ps1 failed")


def step_link(r, repo, install):
    """Link the release split: xc3_rt.dll plus the Zig-linked xc3_boot.exe.

    The details live in tools/build/build-release.ps1 - the DLL, the Zig link, the linker map, the guest names and the
    FFmpeg libraries beside the exe - so a checkout install and a package install are the same program. That is the
    point: the checkout used to link a monolithic exe no player ever ran, and a runtime bug that only existed on one
    side of that split cost a night (HANDOVER 131, section 539).
    """
    started = r.step("link")
    argv = pwsh(repo / "tools" / "build" / "build-release.ps1", "-SkipHarness", "-SkipPython")
    rc = r.run(argv, cwd=repo, on_line=build_progress(r, "link"))
    if rc == 0:
        finalize_m3_state(r, install)
    # The build script's own error is in setup.log (its output is streamed there, and only ninja progress reaches the
    # console), so name the two prerequisites a source user is most likely missing instead of one bare word.
    note = "" if rc == 0 else ("build-release.ps1 failed - it needs zig on PATH or in %XC3_ZIG%, and VCPKG_ROOT "
                               "with libvpx + libvorbis; the error itself is in setup.log")
    return r.end_step("link", started, rc == 0, note)


# ---- package mode ---------------------------------------------------------------------------------------------
# A release package carries the runtime as a DLL and the two tools that compile the lifted code, so the same engine
# runs there with nothing installed: no cmake, no clang-cl, no XC3_ENV, no checkout. Whether this is one is decided
# by the folder itself, not by a flag, so a package cannot be mistaken for a checkout or the other way round.

# Guest load addresses, the table tools/build/build.ps1 lifts with.
BASES = {
    "main": "0x7100000000", "sdk": "0x7500000000", "subsdk0": "0x7600000000", "subsdk1": "0x7640000000",
    "subsdk2": "0x7680000000", "subsdk3": "0x76C0000000", "rtld": "0x7700000000",
}
# Larger guest-code bucket (0x40000 vs nxrecomp's default 0xC000) cuts ~537 translation units to ~120 balanced files
# without tripping --shards' imbalance on sparse modules such as sdk.
PACKAGE_BUCKET = 0x40000
ZIG_FLAGS = ["-target", "x86_64-windows-gnu", "-std=c++20", "-O1", "-w", "-fno-exceptions", "-fno-rtti",
             "-fno-strict-aliasing", "-ffp-contract=off", "-fno-math-errno", "-fno-threadsafe-statics",
             "-DNX_INLINE_INDIRECT"]
_CPU_VARIANTS = {}


def package_tools(repo):
    """(python, zig, xc3_rt.lib) when repo is a release package, else None."""
    py = repo / "tools" / "python" / "python.exe"
    zig = repo / "tools" / "build" / "zig" / "zig.exe"
    lib = repo / "runtime" / "xc3_rt.lib"
    if py.is_file() and zig.is_file() and lib.is_file():
        return py, zig, lib
    return None


# ---- app/ layout (issue #92 phase 2) ---------------------------------------------------------------------------
# The release zip stays flat: the 0.3.1 launcher refuses any package without runtime/xc3_rt.dll, engine/xc3_setup.py
# and tools/python/python.exe at the top (update.rs PACKAGE.2), so a zip with app/ at the top would lock every 0.3.1
# player out of the upgrade. app/ is therefore an *install-time* layout: the first run of this engine moves the five
# payload folders in and leaves everything the player owns at the root.

def package_payload_dirs():
    """The five folders a release package carries; the list order is the migration order.

    tools/ and runtime/ come last on purpose: they carry the three sentinels package_tools() probes, so
    package_tools(app) can only turn true on the very last rename. A migration killed half way therefore never
    looks finished - and <app>/.migrating (see ensure_app_layout) says so outright.
    """
    return ["engine", "xc3", "third_party", "tools", "runtime"]


# The progress marker of a migration in flight, inside the folder we own (<app>), never at the install root.
LAYOUT_MARKER = ".migrating"

# The payload version (#92 phase 2, the second gap). make-package.ps1 writes PAYLOAD-VERSION at the package root;
# the run that moves the payload into app/ records the same number in <app>/.payload. A launcher holding a newer
# zip can therefore tell "app/ is the older program" from "app/ is what this zip carries" and replace it, instead
# of leaving the old program in place with no way to notice. Both files are plain text on purpose: a player who
# unpacks a zip by hand can read them, and a package built before this feature simply has neither.
PAYLOAD_VERSION_FILE = "PAYLOAD-VERSION"
PAYLOAD_MARKER = ".payload"

# What the last ensure_app_layout() call in this process recorded in <app>/.payload, or None when it wrote nothing
# (the install was already in app/, or the marker could not be written). --migrate-layout reports it as "version".
PAYLOAD_MARKER_WRITTEN = None


def _read_layout_marker(app):
    """The marker of a migration that was interrupted, or None when there is none.

    A missing file is the normal case; an unreadable or half-written one still counts as a marker ({}), because the
    file's existence is the evidence and its contents are only a hint.
    """
    p = Path(app) / LAYOUT_MARKER
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {} if p.exists() else None
    return data if isinstance(data, dict) else {}


def _write_layout_marker(app, started=None):
    """Record how far the migration got, before the first rename and after every one. False when it cannot be
    written: without the marker an interrupted run would be indistinguishable from a finished one."""
    p = Path(app) / LAYOUT_MARKER
    tmp = Path(app) / (LAYOUT_MARKER + ".tmp")
    payload = {"moved": _payload_dirs_in(app), "started": started or now()}
    try:
        tmp.write_text(json.dumps(payload), encoding="utf-8")
        os.replace(tmp, p)
    except OSError:
        return False
    return True


def _clear_layout_marker(app):
    """Drop the marker and any half-written copy of it. Best effort: a leftover only costs one more resume."""
    for name in (LAYOUT_MARKER, LAYOUT_MARKER + ".tmp"):
        try:
            (Path(app) / name).unlink()
        except OSError:
            pass


def read_package_version(root):
    """The version make-package.ps1 wrote at the package root, or None when this package carries none.

    One ASCII line, trimmed. A package built before this feature has no file at all and an unreadable one must not
    fail a setup, so both come back as None: that means "older than this feature", the direction the launcher
    treats as the older payload. "unknown" is a real answer (a build whose version could not be read) and is
    returned as it is; whether a string compares as a version is the caller's question, not this one's.
    """
    try:
        text = (Path(root) / PAYLOAD_VERSION_FILE).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    text = text.strip()
    return text or None


def write_payload_marker(app, version, source, r=None):
    """Record the payload version that lives in app/, atomically, and return the version or None.

    <app>/.payload is JSON {"version", "written", "from"} - written through a .tmp and os.replace() so a run killed
    mid-write leaves either the previous record or the new one and never half of both. A failure is logged and
    swallowed on purpose: no marker only means the next run reads app/ as the older payload, which is the safe
    direction (it replaces app/ rather than trusting something unknown). Nothing here ever touches the payload.
    """
    app = Path(app)
    tmp = app / (PAYLOAD_MARKER + ".tmp")
    payload = {"version": str(version), "written": now(), "from": str(source)}
    try:
        tmp.write_text(json.dumps(payload, sort_keys=True) + "\n", encoding="utf-8")
        os.replace(tmp, app / PAYLOAD_MARKER)
    except OSError as exc:
        try:
            tmp.unlink()
        except OSError:
            pass
        if r is not None:
            r.log("  layout: cannot record the payload version in %s (%s); the next run reads app/ as the older copy"
                  % (app / PAYLOAD_MARKER, exc))
        return None
    return str(version)


def _payload_dir(path):
    """True for a real folder the migration may move: a junction/symlink is never one (exefs/ and romfs/ are)."""
    try:
        return path.is_dir() and not _is_reparse_point(path)
    except OSError:
        return False


def _payload_dirs_in(root):
    """The payload folders that really exist under root, in migration order."""
    return [name for name in package_payload_dirs() if _payload_dir(Path(root) / name)]


def _move_payload_dir(src, dst):
    """Rename one payload folder into app/. Same volume only, which is the only case here (app/ is inside the
    install); a failure is the caller's to roll back. A function of its own so the rollback path is testable."""
    os.replace(src, dst)


def _rollback_layout(app, repo, moved):
    """Put the folders this run moved back where they were, newest first. Returns the names that stayed put."""
    stuck = []
    for name in reversed(list(moved)):
        src = app / name
        dst = repo / name
        if dst.exists():
            continue
        try:
            _move_payload_dir(src, dst)
        except OSError:
            stuck.append(name)
    return stuck


# Set by main() once the layout is known: the interpreter this run spawns the package's own scripts with. It cannot
# be sys.executable - a package run was started from <root>/tools/python/python.exe and ensure_app_layout has just
# moved that folder to <root>/app/tools/python, so the string sys.executable carries names a path that is gone.
PYTHON_EXE = None


def resolve_python(payload):
    """The interpreter to spawn the package's own scripts with: the one that exists now, not the one we started from.

    Order: <payload>/tools/python/python.exe (what a package ships and where the migration just put it), then
    XC3_PYTHON if it still resolves (the launcher and new-test-install.ps1 export it), then sys.executable.
    """
    cand = Path(payload) / "tools" / "python" / "python.exe"
    if cand.is_file():
        return cand
    env = os.environ.get("XC3_PYTHON", "")
    if env and Path(env).is_file():
        return Path(env)
    return Path(sys.executable)


def payload_root_of(repo):
    """The folder that holds the package payload: <repo>/app when it exists, else repo itself.

    Read-only - unlike ensure_app_layout it never moves anything, so --check-manifest can use it and still be a
    pure query. Accepts both <root> and <root>/app, which is what the launcher hands it after the split.

    The test is "is <repo>/app a folder", not "does it hold a complete payload": an install whose app/ lost files
    (a player's AV removed them, a migration was rolled back half way, app/tools/python was deleted by hand) must
    fail loudly as broken-package instead of resolving back to the root, where package_tools() finds nothing, the
    folder is not called app and the answer used to be the harmless-looking mode=checkout, ok=true. A checkout
    never carries app/ (the repo root's shape is pinned by tools/ci/check_invariants.py), so this cannot misread one.
    """
    repo = Path(repo)
    if package_tools(repo) is not None:
        return repo
    nested = repo / "app"
    if nested.is_dir():
        return nested
    return repo


def ensure_app_layout(repo, r=None):
    """Return the payload root: <repo>/app after the migration, repo when it is already there or a checkout.

    1. <app>/.migrating exists -> a previous run was killed between two renames: finish that move instead of
       trusting what is in app/ (see below), then verify and drop the marker.
    2. <repo>/app already holds the payload, or repo *is* that folder -> return it, no action, no log noise.
    3. package_tools(repo) is None -> a checkout or a broken package: return repo untouched and let the caller
       decide what that means (main() refuses an app-shaped folder, --migrate-layout exits 2).
    4. Flat package -> create app/, write the marker, os.replace() the five folders in one at a time (skipping a
       folder that is already there), re-writing the marker after every rename.
    5. Verify package_tools(app); on success drop the marker, on any failure move this run's folders back, KEEP the
       marker (so the next run finishes the job) and return repo.
    6. On that success branch only, record the version the package was built with in <app>/.payload. A run that
       finds app/ already there returns at 2 and never rewrites it: an upgraded install's root can still hold an
       older PAYLOAD-VERSION, and stamping that over the newer record is exactly the silent-old-program failure
       the marker exists to end.

    Only the five folders of package_payload_dirs() ever move: fonts/, upscalers/, voice_subtitles/, licenses/,
    shader_cache/ and every player file stay at the root (the runtime finds fonts/ and upscalers/ beside the exe),
    and a junction is skipped rather than renamed. Idempotent: a second run finds nothing to do and says nothing.
    """
    global PAYLOAD_MARKER_WRITTEN
    PAYLOAD_MARKER_WRITTEN = None    # "written by this call" is what --migrate-layout reports
    repo = Path(repo)
    app = repo / "app"

    def say(msg):
        if r is not None:
            r.log(msg)

    def roll_back(why):
        """Undo this run's renames and keep the marker: the install stays usable flat and the next run resumes."""
        say("  layout: %s; rolling back" % why)
        stuck = _rollback_layout(app, repo, moved)
        if stuck:
            say("  layout: could not put %s back; the install needs to be unpacked again" % ", ".join(stuck))
        return repo

    moved = []
    marker = _read_layout_marker(app)

    # 1. A run was interrupted between two renames. package_tools(app) only turns true on the last rename (tools/
    # and runtime/ are last in package_payload_dirs()), but the marker is direct evidence, so finish the move.
    # Only this function writes that marker, and only after package_tools(repo) said this is a package root.
    if marker is not None:
        say("  layout: finishing an interrupted migration (%s)" % (app / LAYOUT_MARKER))
    else:
        # 2. Already the app layout (or the caller handed us <root>/app itself).
        if package_tools(app) is not None:
            return app
        if repo.name.lower() == "app" and package_tools(repo) is not None:
            return repo
        # 3. Not a package root: a checkout, or a package whose payload was never complete. Nothing to move - and
        # without a marker a half-migrated tree is not guessed at, because moving a checkout's own tools/ into app/
        # would be far worse than asking the player to unpack the package again.
        if package_tools(repo) is None:
            return repo

    # A dry run must not move five folders: say what it would do and leave the install exactly as it is.
    if r is not None and getattr(r, "dry", False):
        pending = [n for n in package_payload_dirs() if _payload_dir(repo / n) and not (app / n).exists()]
        say("  layout: dry run: would move %s into app/" % (", ".join(pending) or "nothing"))
        return repo

    # 4. Move the five folders in, one at a time, recording the progress as we go.
    created_app = not app.is_dir()
    try:
        app.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        say("  layout: cannot create %s (%s); the package stays in the flat layout" % (app, exc))
        return repo
    started = (marker or {}).get("started")
    if not _write_layout_marker(app, started):
        # Without the marker an interrupted run would look finished, so do not start one we cannot record.
        say("  layout: cannot record the migration in %s; the package stays in the flat layout"
            % (app / LAYOUT_MARKER))
        if created_app:
            try:
                app.rmdir()
            except OSError:
                pass
        return repo
    for name in package_payload_dirs():
        src = repo / name
        dst = app / name
        if not _payload_dir(src):
            continue
        if dst.exists():
            # A previous run already moved this one (or a newer zip ships app/ itself): never overwrite it.
            continue
        try:
            _move_payload_dir(src, dst)
        except OSError as exc:
            return roll_back("could not move %s into app/ (%s)" % (name, exc))
        moved.append(name)
        _write_layout_marker(app, started)

    # 5. The payload has to be usable where it landed, otherwise the install is worse than before the move.
    if package_tools(app) is None:
        return roll_back("the payload in %s is incomplete" % app)
    _clear_layout_marker(app)
    # 6. Record which version now lives in app/, so the launcher can tell this payload from the one in the next zip.
    # Only here: every path above returned without touching a marker that is already there.
    PAYLOAD_MARKER_WRITTEN = write_payload_marker(app, read_package_version(repo) or "unknown", "flat", r)
    if moved:
        say("  layout: moved %s into app/ (player data, fonts/, licenses/ and shader_cache/ stay at the root)"
            % ", ".join(moved))
    return app


def cpu_variant(zig):
    """The -mcpu this processor runs: '+fma' needs FMA3 (Haswell / Piledriver or newer), so an older one gets the
    compatible set instead of an illegal instruction. Same two variants as tools/build/build-release.ps1."""
    key = str(zig)
    if key in _CPU_VARIANTS:
        return _CPU_VARIANTS[key]
    try:
        out = subprocess.run([str(zig), "targets"], capture_output=True, text=True, errors="replace", timeout=120)
        text = out.stdout
        i = text.find(".native")
        j = text.find(".features", i)
        if i < 0 or j < 0:
            val = "x86_64+cx16+fma"
            _CPU_VARIANTS[key] = val
            return val
        feats = re.findall(r'"([^"]+)"', text[j:text.find("}", j)])
    except (OSError, subprocess.SubprocessError):
        val = "x86_64+cx16+fma"
        _CPU_VARIANTS[key] = val
        return val
    need = ("cx16", "sse4_2", "avx", "fma")
    val = "x86_64+cx16+fma" if all(f in feats for f in need) else "x86_64+cx16+sse4_2+popcnt"
    _CPU_VARIANTS[key] = val
    return val


def step_doctor_package(r, repo, tools):
    started = r.step("doctor")
    py, zig, lib = tools
    rc = r.run([str(py), "-c", "import capstone, lz4.block, zstandard, nxrecomp"])
    if rc != 0:
        return r.end_step("doctor", started, False, "the bundled Python cannot import the lifter (capstone/lz4/zstandard/nxrecomp)")
    r.log("  python %s" % py)
    r.log("  zig    %s (%s)" % (zig, cpu_variant(zig)))
    r.log("  runtime %s" % lib)
    val = repo / "tools" / "spirv-val" / "spirv-val.exe"
    if val.is_file():
        r.log("  spirv-val %s (validates every translated shader)" % val)
    return r.end_step("doctor", started, True, "the package carries everything")


# ---- install manifest (content-hashed upgrade state) ----------------------------------------------------------
# One manifest at <install>/build/install-manifest.json tracks content hashes for lift, link, shaders, and
# prefill so upgrades only re-run the stages whose inputs actually changed (never trusting file mtimes alone).
# Existing installs without a manifest are seeded in-place on first upgrade without re-lifting or re-translating.
MANIFEST_VERSION = 1
PREFILL_SCHEMA_VERSION = 1


def manifest_path(install):
    return Path(install) / "build" / "install-manifest.json"


def load_install_manifest(install):
    p = manifest_path(install)
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        if isinstance(data, dict) and data.get("version") == MANIFEST_VERSION:
            return data
    except (OSError, ValueError):
        pass
    return {}


def save_install_manifest(install, data, dry=False):
    if dry:
        return
    p = manifest_path(install)
    p.parent.mkdir(parents=True, exist_ok=True)
    out = dict(data)
    out["version"] = MANIFEST_VERSION
    tmp = p.with_suffix(".tmp")
    try:
        tmp.write_text(json.dumps(out, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.replace(tmp, p)
    except OSError:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def _sha256_bytes(blob):
    return hashlib.sha256(blob).hexdigest()


def file_fingerprint_fast(path):
    """Content fingerprint that stays O(1) on multi-GB archives (size + first/last 64 KiB SHA-256)."""
    p = Path(path)
    try:
        st = p.stat()
    except OSError:
        return ""
    sz = st.st_size
    if sz <= 262144:
        return "%d:%s" % (sz, sha256_of(p))
    h = hashlib.sha256()
    with open(p, "rb") as f:
        h.update(f.read(65536))
        f.seek(max(0, sz - 65536))
        h.update(f.read(65536))
    return "%d:%s" % (sz, h.hexdigest())


def _hash_named_files(pairs):
    h = hashlib.sha256()
    for label, path in sorted(pairs, key=lambda kv: kv[0]):
        p = Path(path)
        if p.is_file():
            h.update(label.encode("utf-8"))
            h.update(b"\0")
            h.update(sha256_of(p).encode("ascii"))
            h.update(b"\n")
    return h.hexdigest()


def _pe_sections(data):
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if pe + 24 > len(data) or data[pe : pe + 4] != b"PE\0\0":
        return None
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe + 20)[0]
    opt_off = pe + 24
    if opt_off + opt_sz > len(data) or opt_sz < 120:
        return None
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic not in (0x10B, 0x20B):
        return None
    dd_off = opt_off + (112 if magic == 0x20B else 96)
    sec_off = opt_off + opt_sz
    if sec_off + nsec * 40 > len(data):
        return None
    secs = []
    for i in range(nsec):
        o = sec_off + i * 40
        vsize, va, rsize, roff = struct.unpack_from("<IIII", data, o + 8)
        secs.append((va, max(vsize, rsize), roff))
    return magic, dd_off, secs


def _rva_to_off(secs, rva):
    for va, sz, roff in secs:
        if va <= rva < va + sz:
            return roff + (rva - va)
    return None


def pe_export_names(path):
    """Sorted exported symbol names of a PE DLL (e.g. xc3_rt.dll), or None if not a readable PE."""
    try:
        data = Path(path).read_bytes()
    except OSError:
        return None
    parsed = _pe_sections(data)
    if parsed is None:
        return None
    _, dd_off, secs = parsed
    if dd_off + 8 > len(data):
        return None
    exp_rva, _ = struct.unpack_from("<II", data, dd_off)
    if not exp_rva:
        return []
    eo = _rva_to_off(secs, exp_rva)
    if eo is None or eo + 40 > len(data):
        return None
    num_names = struct.unpack_from("<I", data, eo + 24)[0]
    names_rva = struct.unpack_from("<I", data, eo + 32)[0]
    no = _rva_to_off(secs, names_rva)
    if no is None or no + num_names * 4 > len(data):
        return None
    names = []
    for i in range(num_names):
        nrva = struct.unpack_from("<I", data, no + i * 4)[0]
        p = _rva_to_off(secs, nrva)
        if p is None or p >= len(data):
            return None
        end = data.find(b"\0", p)
        if end < 0:
            return None
        names.append(data[p:end].decode("ascii", "replace"))
    return sorted(names)


def pe_imported_symbols(path, dll_name="xc3_rt.dll"):
    """Sorted symbol names imported from `dll_name` by a PE exe, or None if not a readable PE."""
    try:
        data = Path(path).read_bytes()
    except OSError:
        return None
    parsed = _pe_sections(data)
    if parsed is None:
        return None
    magic, dd_off, secs = parsed
    if dd_off + 16 > len(data):
        return None
    imp_rva, _ = struct.unpack_from("<II", data, dd_off + 8)
    if not imp_rva:
        return []
    io = _rva_to_off(secs, imp_rva)
    if io is None:
        return None
    want = dll_name.lower()
    is_pe64 = magic == 0x20B
    entry_sz = 8 if is_pe64 else 4
    ord_mask = (1 << 63) if is_pe64 else (1 << 31)
    syms = []
    pos = io
    while pos + 20 <= len(data):
        ilt_rva, _, _, name_rva, iat_rva = struct.unpack_from("<IIIII", data, pos)
        if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
            break
        pos += 20
        np = _rva_to_off(secs, name_rva)
        if np is None:
            continue
        end = data.find(b"\0", np)
        if end < 0:
            continue
        mod = data[np:end].decode("ascii", "replace").lower()
        if mod != want:
            continue
        tbl_rva = ilt_rva or iat_rva
        tp = _rva_to_off(secs, tbl_rva)
        if tp is None:
            return None
        while tp + entry_sz <= len(data):
            val = struct.unpack_from("<Q" if is_pe64 else "<I", data, tp)[0]
            if val == 0:
                break
            tp += entry_sz
            if val & ord_mask:
                return None  # ordinal import cannot be checked by symbol name
            hp = _rva_to_off(secs, val & 0x7FFFFFFF)
            if hp is None or hp + 2 >= len(data):
                return None
            send = data.find(b"\0", hp + 2)
            if send < 0:
                return None
            syms.append(data[hp + 2 : send].decode("ascii", "replace"))
    return sorted(set(syms))


def parse_def_exports(path):
    """Sorted export names from a .def file (xc3/release/src/xc3_rt.def), or None if absent."""
    p = Path(path)
    if not p.is_file():
        return None
    in_exports = False
    names = []
    for raw in p.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.split(";", 1)[0].strip()
        if not line:
            continue
        if line.upper() == "EXPORTS":
            in_exports = True
            continue
        if in_exports:
            tok = line.split()[0]
            if tok:
                names.append(tok)
    return sorted(names) if names else None


def runtime_abi_signature(repo, install, rtlib=None):
    """ABI fingerprint of xc3_rt.dll based on its exported C symbol table (xc3_rt.def).

    Routine renderer/audio/UI updates keep the same 17 C exports, so xc3_boot.exe does not need to be
    relinked by Zig when only xc3_rt.dll internals change. Falls back to xc3_rt.def or rtlib SHA-256.
    """
    dll_cands = []
    if rtlib is not None:
        dll_cands.append(Path(rtlib).parent / "xc3_rt.dll")
    dll_cands += [
        Path(repo) / "runtime" / "xc3_rt.dll",
        Path(install) / "runtime" / "xc3_rt.dll",
        Path(install) / "xc3_rt.dll",
    ]
    for dll in dll_cands:
        if dll.is_file():
            exports = pe_export_names(dll)
            if exports:
                return {"source": "pe_exports", "count": len(exports), "sha256": _sha256_bytes("\n".join(exports).encode("ascii"))}
    for defp in (Path(repo) / "runtime" / "xc3_rt.def", Path(repo) / "xc3" / "release" / "src" / "xc3_rt.def"):
        exports = parse_def_exports(defp)
        if exports:
            return {"source": "def", "count": len(exports), "sha256": _sha256_bytes("\n".join(exports).encode("ascii"))}
    for fallback in ([Path(rtlib)] if rtlib is not None else []) + dll_cands:
        if fallback.is_file():
            return {"source": "file_sha256", "sha256": sha256_of(fallback)}
    return None


def exe_abi_compatible(exe, repo, install, rtlib=None):
    """True when an existing PE xc3_boot.exe imports xc3_rt.dll symbols that are all exported by the current DLL."""
    imports = pe_imported_symbols(exe, "xc3_rt.dll")
    if not imports:
        return False
    dll_cands = []
    if rtlib is not None:
        dll_cands.append(Path(rtlib).parent / "xc3_rt.dll")
    dll_cands += [Path(repo) / "runtime" / "xc3_rt.dll", Path(install) / "runtime" / "xc3_rt.dll"]
    for dll in dll_cands:
        if dll.is_file():
            exports = pe_export_names(dll)
            if exports:
                return set(imports).issubset(set(exports))
    return False


def lift_inputs_hash(repo, exefs_dir):
    """Per-module + lifter tool content hashes for step_lift_package."""
    repo = Path(repo)
    exefs_dir = Path(exefs_dir)
    nx_roots = [
        repo / "tools" / "python" / "Lib" / "site-packages" / "nxrecomp",
        repo / "third_party" / "nxrecomp" / "recomp" / "nxrecomp",
    ]
    nx_pairs = []
    for root in nx_roots:
        if root.is_dir():
            for f in root.rglob("*.py"):
                nx_pairs.append(("nxrecomp/" + f.relative_to(root).as_posix(), f))
            break
    h_tool = hashlib.sha256()
    h_tool.update(("bucket=0x%x\n" % PACKAGE_BUCKET).encode("ascii"))
    h_tool.update(_hash_named_files(nx_pairs).encode("ascii"))
    tool_hash = h_tool.hexdigest()

    sites = repo / "xc3" / "sites"
    mods = {}
    for m in MODULES:
        hm = hashlib.sha256()
        hm.update(file_fingerprint_fast(exefs_dir / m).encode("ascii"))
        hm.update(b"\n")
        sf = sites / ("sites-%s.txt" % m)
        if sf.is_file():
            hm.update(sha256_of(sf).encode("ascii"))
        mods[m] = hm.hexdigest()
    return {"tool": tool_hash, "modules": mods}


def drop_stale_lift(r, prev_lift, want_lift, lift, obj):
    """Remove the lifted modules whose hook list, game file or lifter changed since the last Set up."""
    if not isinstance(prev_lift, dict) or prev_lift == want_lift:
        return
    tool_changed = prev_lift.get("tool") != want_lift.get("tool")
    prev_mods = prev_lift.get("modules") if isinstance(prev_lift.get("modules"), dict) else {}
    stale_mods = [m for m in MODULES if tool_changed or prev_mods.get(m) != want_lift["modules"].get(m)]
    if not stale_mods:
        return
    r.log("  lift inputs changed for: %s" % ", ".join(stale_mods))
    if r.dry:
        return
    for m in stale_mods:
        shutil.rmtree(lift / m, ignore_errors=True)
        shutil.rmtree(obj / m, ignore_errors=True)


def lift_headers_hash(repo):
    """Content hash of the headers the lifted code includes."""
    inc = Path(repo) / "third_party" / "nxrecomp" / "recomp" / "include"
    return _hash_named_files([(f.relative_to(inc).as_posix(), f) for f in sorted(inc.rglob("*.h"))])


def link_inputs_hash(repo, install, rtlib, lift_state, cpu_var):
    """Content hash governing whether xc3_boot.exe must be relinked."""
    repo = Path(repo)
    abi = runtime_abi_signature(repo, install, rtlib)
    if abi is None:
        return None
    pairs = [
        ("xc3/src/xc3_stub.cpp", repo / "xc3" / "src" / "xc3_stub.cpp"),
        ("xc3/src/xc3_modules.h", repo / "xc3" / "src" / "xc3_modules.h"),
    ]
    payload = {
        "abi": abi,
        "cpu": cpu_var,
        "stub": _hash_named_files(pairs),
        "lift": lift_state,
        "headers": lift_headers_hash(repo),
    }
    return _sha256_bytes(json.dumps(payload, sort_keys=True).encode("utf-8"))


def shader_inputs_hash(repo, install):
    """Content hash covering the shader translator (spirv_harness + Ryujinx DLLs), and cache scripts."""
    repo = Path(repo)
    install = Path(install)
    pairs = []
    hdir = repo / "tools" / "spirv_harness"
    if hdir.is_dir():
        # Include all top-level translator binaries/config (Spv.Generator.dll, AmpereDecoder.dll, Gommon.dll,
        # Ryujinx*.dll, spirv_harness.dll/.exe/.json) while ignoring debug-symbol .pdb files.
        for f in sorted(hdir.iterdir()):
            if not f.is_file():
                continue
            n = f.name.lower()
            if n.endswith(".pdb"):
                continue
            if n.endswith((".dll", ".exe", ".json")):
                pairs.append(("harness/" + f.name, f))
    for sdir in (repo / "tools" / "shader-cache", repo / "tools" / "shader" / "cache"):
        if sdir.is_dir():
            for f in sorted(sdir.glob("*.py")):
                pairs.append(("shader-cache/" + f.name, f))
            break
    patch_ds = repo / "tools" / "shader" / "patch_ds_samplers.py"
    if patch_ds.is_file():
        pairs.append(("shader/patch_ds_samplers.py", patch_ds))
    payload = {
        "romfs": "xc3-romfs-1",
        "tools": _hash_named_files(pairs),
    }
    return _sha256_bytes(json.dumps(payload, sort_keys=True).encode("utf-8"))


def prefill_inputs_hash(shader_hash):
    payload = {"schema": PREFILL_SCHEMA_VERSION, "shaders": shader_hash}
    return _sha256_bytes(json.dumps(payload, sort_keys=True).encode("utf-8"))


def drop_preload_pack(r, spirv):
    """Explicitly remove stale spirv.preload.pack after shader refresh (the pack wins over loose .spv files).

    The runtime writes <cache>.preload.pack.new in the background and renames it over the pack at the next start,
    so a half-written .new shadows a refreshed cache exactly like the pack does (0.3.1 installs carry a 48.8 MB
    one). Both names go, beside the cache directory and inside it.
    """
    spirv = Path(spirv)
    removed = []
    for cand in (spirv.parent / "spirv.preload.pack", spirv / "spirv.preload.pack",
                 spirv.parent / "spirv.preload.pack.new", spirv / "spirv.preload.pack.new"):
        if cand.is_file():
            if not r.dry:
                try:
                    cand.unlink()
                except OSError:
                    continue
            if cand.name not in removed:
                removed.append(cand.name)
    if removed:
        r.log("  shaders: dropped stale %s so the runtime rebuilds it from refreshed .spv files" % ", ".join(removed))
    return removed


def _files_equal(a, b):
    """Stream-compare two files (length first, then 256 KiB chunks). Returns False on I/O errors."""
    try:
        sa = os.stat(a)
        sb = os.stat(b)
        if sa.st_size != sb.st_size:
            return False
        with open(a, "rb") as fa, open(b, "rb") as fb:
            while True:
                ba = fa.read(262144)
                bb = fb.read(262144)
                if ba != bb:
                    return False
                if not ba:
                    return True
    except OSError:
        return False


def check_package_manifest(repo, install, cpu_var=None, seed_legacy=False, package=False):
    """Compare an install folder against the current package's manifest inputs.

    Single source of truth used by the launcher's setup.rs gate (and update.rs) to decide whether
    an existing install is aligned with the current package or needs to run incremental Set up
    ("Finish upgrade"). Never modifies game data or shader caches; when `seed_legacy=True` and a
    legacy install without `install-manifest.json` is already aligned, records the manifest baseline
    in `<install>/build/install-manifest.json` so subsequent upgrades detect drift accurately.

    `repo` may be either the install root or <root>/app (issue #92 phase 2); the payload is looked up
    read-only, so this stays a query. `package=True` says the caller knows this is a release install,
    which turns an incomplete payload into `broken-package` instead of the checkout fallback.
    """
    repo = Path(repo)
    install = Path(install)
    payload = payload_root_of(repo)
    tools = package_tools(payload)
    if not tools:
        # A release install with a missing payload must never be reported as a healthy checkout: the launcher
        # would skip Set up and start a game that cannot run. The name says it too - after the split the launcher
        # passes <root>/app, and a folder called app with no payload is a damaged install, not a checkout.
        if package or payload.name.lower() == "app":
            return {
                "mode": "broken-package",
                "ok": False,
                "upgrade_needed": True,
                "stale_steps": ["done"],
                "reasons": ["the package payload is incomplete"],
                "reason": "the package payload is incomplete",
                "seeded": False,
            }
        return {
            "mode": "checkout",
            "ok": True,
            "upgrade_needed": False,
            "stale_steps": [],
            "reasons": [],
            "reason": "",
            "seeded": False,
        }
    repo = payload
    _, zig, rtlib = tools
    exe = install / "xc3_boot.exe"
    if not exe.is_file():
        return {
            "mode": "package",
            "ok": False,
            "upgrade_needed": False,
            "stale_steps": ["link"],
            "reasons": ["xc3_boot.exe is not built yet"],
            "reason": "xc3_boot.exe is not built yet",
            "seeded": False,
        }

    patched = install / "build" / "exefs-patched"
    exefs_dir = patched if (patched / "m3_state.json").is_file() and (patched / "main").is_file() else install / "exefs"
    manifest = load_install_manifest(install)
    stale_steps = []
    reasons = []

    # 1. Lift inputs (lifter + per-module sites + exefs)
    want_lift = lift_inputs_hash(repo, exefs_dir)
    prev_lift = manifest.get("lift")
    lift_dir = install / "build" / "lift"
    all_lifted = all((lift_dir / m / ("module_%s.cpp" % m)).is_file() for m in MODULES)
    if isinstance(prev_lift, dict) and prev_lift != want_lift:
        stale_steps.append("lift")
        if prev_lift.get("tool") != want_lift.get("tool"):
            reasons.append("lifter tool changed")
        else:
            prev_mods = prev_lift.get("modules") if isinstance(prev_lift.get("modules"), dict) else {}
            changed = [m for m in MODULES if prev_mods.get(m) != want_lift["modules"].get(m)]
            if changed:
                reasons.append("hook tables or exefs changed (%s)" % ", ".join(changed))
            else:
                reasons.append("lift inputs changed")

    # 2. Link inputs (xc3_rt.dll exported ABI + xc3_stub.cpp + lift + cpu) and runtime DLLs beside xc3_boot.exe
    cpu_v = cpu_var or cpu_variant(zig)
    want_link = link_inputs_hash(repo, install, rtlib, want_lift, cpu_v)
    prev_link = manifest.get("link")
    stamp = install / "build" / "link-stamp.json"
    sig = runtime_signature(rtlib)
    link_stale = False
    if want_link is not None:
        if prev_link is not None:
            if prev_link != want_link:
                link_stale = True
                reasons.append("boot exe inputs or runtime ABI changed")
        else:
            if not (link_stamp_matches(stamp, sig) or exe_abi_compatible(exe, repo, install, rtlib)):
                link_stale = True
                reasons.append("xc3_boot.exe ABI does not match runtime/xc3_rt.dll")

    cur_dlls = [dll.name for dll in sorted(Path(rtlib).parent.glob("*.dll"))]
    cur_dll_lower = {name.lower() for name in cur_dlls}
    out_of_sync_dlls = []
    for dll in sorted(Path(rtlib).parent.glob("*.dll")):
        dst = install / dll.name
        if not dst.is_file() or not _files_equal(dll, dst):
            out_of_sync_dlls.append(dll.name)
    if out_of_sync_dlls:
        link_stale = True
        reasons.append("runtime DLLs out of sync (%s)" % ", ".join(out_of_sync_dlls))
    prev_dlls = manifest.get("runtime_dlls")
    if isinstance(prev_dlls, list):
        obsolete_dlls = [
            name for name in prev_dlls
            if isinstance(name, str) and name.lower() not in cur_dll_lower and (install / name).is_file()
        ]
        if obsolete_dlls:
            link_stale = True
            reasons.append("obsolete runtime DLLs remain (%s)" % ", ".join(obsolete_dlls))
    if link_stale:
        stale_steps.append("link")

    # 3. Shader cache & prefill inputs
    spirv = install / "shader_cache" / "spirv"
    scanned = (spirv / "results.tsv").is_file() and any(spirv.glob("*.spv"))
    prefilled = install / "build" / "prefilled"
    prefill_stamp = install / "build" / "prefill-stamp.json"
    inst_sig = install_runtime_signature(install, repo)
    want_shaders = shader_inputs_hash(repo, install)
    want_prefill = prefill_inputs_hash(want_shaders)
    prev_shaders = manifest.get("shaders")
    prev_prefill = manifest.get("prefill")
    shaders_stale = False
    if not scanned or not prefilled.is_file():
        shaders_stale = True
        reasons.append("shader cache or prefill is incomplete")
    elif prev_shaders is not None and prev_shaders != want_shaders:
        shaders_stale = True
        reasons.append("shader translator or archive changed")
    elif prev_prefill is not None and prev_prefill != want_prefill:
        shaders_stale = True
        reasons.append("shader prefill inputs changed")
    elif prev_prefill is None and prefill_stamp.is_file() and inst_sig is not None and not link_stamp_matches(prefill_stamp, inst_sig):
        shaders_stale = True
        reasons.append("shader prefill stamp out of date")
    if shaders_stale:
        stale_steps.append("shaders")

    seeded = False
    if not stale_steps and seed_legacy:
        changed = False
        if prev_lift is None and all_lifted:
            manifest["lift"] = want_lift
            changed = True
        if prev_link is None and want_link is not None:
            manifest["link"] = want_link
            changed = True
        if prev_dlls is None:
            manifest["runtime_dlls"] = cur_dlls
            changed = True
        if prev_shaders is None and scanned:
            manifest["shaders"] = want_shaders
            changed = True
        if prev_prefill is None and prefilled.is_file():
            manifest["prefill"] = want_prefill
            changed = True
        if changed:
            try:
                save_install_manifest(install, manifest, dry=False)
                seeded = True
            except OSError as exc:
                # A read-only build/ or transient AV/sync-drive lock on .tmp must never turn a healthy install into a failure.
                sys.stderr.write("manifest: could not seed install-manifest.json: %s\n" % exc)

    ok = len(stale_steps) == 0
    return {
        "mode": "package",
        "ok": ok,
        "upgrade_needed": not ok,
        "stale_steps": stale_steps,
        "reasons": reasons,
        "reason": "; ".join(reasons),
        "seeded": seeded,
    }



# The lift writes the game's dynsym table into each module_<module>.cpp as C++ entries:
#   { "_ZN5movie12MediaDecoder4StopEv", 0x760001be70ULL, 0 },
# 0x0 means "imported, defined elsewhere" and is skipped. Same source and same format tools/build/guest-symbols.ps1 reads
# on a checkout; a package has no PowerShell, so the engine writes the sidecar itself.
GUEST_ENTRY_RE = re.compile(r'^\s*\{\s*"((?:[^"\\]|\\.)*)",\s*0x([0-9a-fA-F]+)ULL,\s*(\d+)\s*\},?\s*$')


def write_guest_names(r, repo, install, lift):
    """Write <install>/xc3_boot.names: the lift's dynsym tables, one "0x<guest VA> TAB <module> TAB <name>" line per
    exported symbol, ascending by address (the runtime binary-searches it, runtime/src/diag/symbols.cpp).

    A thread dump then reads "subsdk0!movie::MediaDecoder::Stop" instead of "f_760001be70". These names are the game's
    own, which is why the file is generated here, from the player's dump, and never shipped in a package.
    """
    entries = []
    seen = set()
    for m in MODULES:
        src = lift / m / ("module_%s.cpp" % m)
        if not src.is_file():
            continue
        n = 0
        with open(src, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                mt = GUEST_ENTRY_RE.match(line)
                if not mt:
                    continue
                addr = int(mt.group(2), 16)
                name = mt.group(1)
                if addr == 0 or not name:
                    continue
                key = (addr, name)
                if key in seen:
                    continue
                seen.add(key)
                entries.append((addr, m, name))
                n += 1
        if n:
            r.log("  guest names %-8s %d" % (m, n))
    if not entries:
        r.log("  guest names: no dynsym entries under %s (a dump will show f_<VA>)" % lift)
        return 0
    entries.sort()
    # Demangle in one batch, exactly as tools/build/guest-symbols.ps1 does on a checkout: llvm-cxxfilt --no-params keeps
    # "movie::MediaDecoder::Stop" and drops the parameter list, which is what a dump line has room for. Without the tool
    # the names stay mangled - still searchable, still better than f_<VA>.
    shown = {}
    mangled = sorted({name for _, _, name in entries if name.startswith("_Z")})
    cxxfilt = repo / "tools" / "cxxfilt" / "llvm-cxxfilt.exe"
    if mangled and cxxfilt.is_file():
        try:
            proc = subprocess.run([str(cxxfilt), "--no-params"], input="\n".join(mangled), capture_output=True,
                                  text=True, timeout=300)
            lines = proc.stdout.splitlines()
            if proc.returncode == 0 and len(lines) == len(mangled):
                shown = dict(zip(mangled, (x.strip() for x in lines)))
            else:
                r.log("  guest names: llvm-cxxfilt answered %d lines for %d names; keeping mangled"
                      % (len(lines), len(mangled)))
        except (OSError, subprocess.SubprocessError) as e:
            r.log("  guest names: llvm-cxxfilt failed (%s); keeping mangled" % e)
    elif mangled:
        r.log("  guest names: no tools/cxxfilt/llvm-cxxfilt.exe; keeping mangled names")
    if r.dry:
        return len(entries)
    dest = install / "xc3_boot.names"
    tmp = install / "xc3_boot.names.tmp"
    with open(tmp, "w", encoding="ascii", errors="replace", newline="\n") as fh:
        for addr, m, name in entries:
            text = shown.get(name, name)
            text = text.replace("\t", " ").replace("\r", " ").replace("\n", " ")
            fh.write("0x%016x\t%s\t%s\n" % (addr, m, text))
    os.replace(tmp, dest)
    r.log("  guest names: %d in %s" % (len(entries), dest.name))
    return len(entries)


def step_lift_package(r, repo, install, py, jobs):
    started = r.step("lift")
    exefs_dir = prepare_patched_exefs(r, repo, install)
    # Build products live with the game, not in the package: a player's install folder is theirs to fill, and the
    # package stays exactly as it was unpacked.
    lift = install / "build" / "lift"
    obj = install / "build" / "obj-zig"
    sites = repo / "xc3" / "sites"
    manifest = load_install_manifest(install)
    want_lift = lift_inputs_hash(repo, exefs_dir)
    prev_lift = manifest.get("lift")
    all_lifted = all((lift / m / ("module_%s.cpp" % m)).is_file() for m in MODULES)
    if prev_lift is None and all_lifted:
        # Legacy install seeding: do not force an existing install to re-lift on the first manifest-enabled upgrade.
        r.log("  manifest: seeded lift from existing build/lift (legacy install)")
        manifest["lift"] = want_lift
        save_install_manifest(install, manifest, dry=r.dry)
        write_guest_names(r, repo, install, lift)
        return r.end_step("lift", started, True, "the lifted code is already there")
    drop_stale_lift(r, prev_lift, want_lift, lift, obj)
    n = jobs if jobs > 0 else max(2, (os.cpu_count() or 4) - 1)
    done = 0
    tasks = []
    for m in MODULES:
        out = lift / m
        if (out / ("module_%s.cpp" % m)).is_file():
            r.log("  %s: already lifted" % m)
            done += 1
            continue
        s = sites / ("sites-%s.txt" % m)
        tasks.append({
            "name": m,
            "input": str(exefs_dir / m),
            "out": str(out),
            "base": BASES[m],
            "sites": str(s) if s.is_file() else None,
            "jobs": n,
            "bucket": PACKAGE_BUCKET,
        })
    if tasks:
        for t in tasks:
            r.log("  lift %s (bucket 0x%x)" % (t["name"], t["bucket"]))
        if not r.dry:
            lift.mkdir(parents=True, exist_ok=True)
            jobs_file = lift / "_lift_jobs.json"
            jobs_file.write_text(json.dumps(tasks), encoding="utf-8")
            # Lift every pending module inside a single Python process so interpreter + capstone startup happens once.
            script = (
                "import json,sys; from nxrecomp.program import lift_module\n"
                "for j in json.load(open(sys.argv[1], encoding='utf-8')):\n"
                "  k = 'nso' if open(j['input'],'rb').read(4)==b'NSO0' else 'static_elf'\n"
                "  spec = {'kind':k,'path':j['input'],'base':int(j['base'],16),'name':j['name'],'game':'xc3ns2',"
                "'patches':None,'sites':j['sites'],'census':None,'counters':None,'fps_sites':None,'index':None}\n"
                "  lift_module(spec, j['out'], jobs=j['jobs'], bucket=j['bucket'])\n"
                "  print('@lift_done ' + j['name'], flush=True)\n"
            )

            def on_lift_line(line):
                nonlocal done
                if line.startswith("@lift_done "):
                    m = line.split(" ", 1)[1].strip()
                    done += 1
                    r.note_progress("lift %s (%d/%d)" % (m, done, len(MODULES)), 100.0 * done / len(MODULES))

            rc = r.run([str(py), "-u", "-c", script, str(jobs_file)], cwd=repo, on_line=on_lift_line)
            try:
                jobs_file.unlink()
            except OSError:
                pass
            if rc != 0:
                return r.end_step("lift", started, False, "the lifter failed")
    manifest["lift"] = want_lift
    save_install_manifest(install, manifest, dry=r.dry)
    write_guest_names(r, repo, install, lift)
    return r.end_step("lift", started, True)


def copy_runtime_dlls(r, runtime_dir, install, prev_dlls=None):
    """Every DLL the package put in runtime/ goes beside the exe: xc3_rt.dll, and the FFmpeg shared libraries the film's
    hardware decoders load. Nothing in the copy depends on the exe having just been built, so an install that keeps its
    exe still gets them - an in-place upgrade used to skip this copy and then fail to start with 0xC0000135
    (avutil-61.dll / avcodec-63.dll missing, issue #2). A runtime folder without FFmpeg is not an error: the runtime
    then says "built without FFmpeg" and decodes films on the CPU.

    When `prev_dlls` (previously shipped runtime DLL names from install-manifest.json) is given, any obsolete shipped
    DLL no longer present in `runtime_dir` is removed beside the exe; player-added DLLs are never touched.

    The runtime's linker map travels with it the same way (xc3_rt.map): the crash report's host frames are inside the
    DLL, and the runtime only reads a map whose "Timestamp is" line is this DLL's, so a map left behind by an older
    build is refused rather than believed."""
    cur_paths = sorted(Path(runtime_dir).glob("*.dll"))
    cur_lower = {dll.name.lower() for dll in cur_paths}
    n = 0
    for dll in cur_paths:
        if not r.dry:
            shutil.copy2(str(dll), str(Path(install) / dll.name))
        n += 1
    maps = sorted(Path(runtime_dir).glob("*.map"))
    for m in maps:
        if not r.dry:
            shutil.copy2(str(m), str(Path(install) / m.name))
    removed = []
    if isinstance(prev_dlls, list):
        for old_name in prev_dlls:
            if not isinstance(old_name, str) or old_name.lower() in cur_lower:
                continue
            target = Path(install) / old_name
            if target.is_file():
                if not r.dry:
                    try:
                        target.unlink()
                    except OSError:
                        continue
                removed.append(old_name)
    if removed:
        r.log("  runtime DLLs: %d beside the exe (removed obsolete: %s)" % (n, ", ".join(removed)))
    else:
        r.log("  runtime DLLs: %d beside the exe" % n)
    if maps:
        r.log("  runtime maps: %s beside the exe" % ", ".join(m.name for m in maps))
    return n


def clear_high_entropy_va(exe):
    """Disable IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA (0x20) on xc3_boot.exe so Windows keeps bottom-up allocations
    low and out of the guest alias/module address ranges (issue #25). Zig's GNU linker omits /HIGHENTROPYVA:NO."""
    with open(exe, "r+b") as f:
        f.seek(0x3C)
        pe = int.from_bytes(f.read(4), "little")
        f.seek(pe + 24)
        if f.read(2) != b"\x0b\x02":
            return False
        off = pe + 24 + 70
        f.seek(off)
        dc = int.from_bytes(f.read(2), "little")
        if not (dc & 0x20):
            return False
        f.seek(off)
        f.write((dc & ~0x20).to_bytes(2, "little"))
        return True


def runtime_signature(rtlib):
    """What the exe was linked against. An upgrade replaces the runtime DLL and keeps the exe, so this is the only
    thing that says whether the pair still matches."""
    try:
        st = rtlib.stat()
        return {"size": st.st_size, "mtime": int(st.st_mtime)}
    except OSError:
        return None


def link_stamp_matches(stamp, sig):
    try:
        return sig is not None and json.loads(stamp.read_text(encoding="utf-8")) == sig
    except (OSError, ValueError):
        return False


def install_runtime_signature(install, payload=None):
    """The runtime an install runs: the DLL beside the exe first, then the package's own copy.

    The game loads <root>/xc3_rt.dll - it sits next to xc3_boot.exe, which is what the loader searches - so that
    is the file the prefill stamp has to describe. The package copy in <payload>/runtime/ is only a fallback: after
    the app/ split (issue #92) a leftover <root>/runtime/ from before the migration would otherwise shadow the
    real one and make every install look like it needs a full re-translation.
    """
    install = Path(install)
    payload = install if payload is None else Path(payload)
    for candidate in (install / "xc3_rt.dll", payload / "runtime" / "xc3_rt.dll"):
        if candidate.is_file():
            return runtime_signature(candidate)
    return None


def step_link_package(r, repo, install, zig, rtlib, jobs):
    started = r.step("link")
    exe = install / "xc3_boot.exe"
    stamp = install / "build" / "link-stamp.json"
    sig = runtime_signature(rtlib)
    manifest = load_install_manifest(install)
    cpu_var = cpu_variant(zig)
    want_link = link_inputs_hash(repo, install, rtlib, manifest.get("lift"), cpu_var)
    prev_link = manifest.get("link")
    # Keep the exe when the manifest's ABI+stub+lift hash still matches (routine xc3_rt.dll-only updates keep the
    # same 17 C exports and only need the new DLLs copied beside the exe). For legacy installs without a manifest,
    # seed the manifest when the existing exe already matches link-stamp.json or passes PE import/export ABI checks.
    exe_current = False
    if exe.is_file() and want_link is not None:
        if prev_link == want_link:
            exe_current = True
        elif prev_link is None and (link_stamp_matches(stamp, sig) or exe_abi_compatible(exe, repo, install, rtlib)):
            r.log("  manifest: seeded link from existing xc3_boot.exe (legacy install, ABI compatible)")
            manifest["link"] = want_link
            save_install_manifest(install, manifest, dry=r.dry)
            exe_current = True
    elif exe.is_file() and link_stamp_matches(stamp, sig):
        exe_current = True
    if exe_current:
        # Clear high-entropy ASLR on existing installs across upgrades without forcing a full Zig relink.
        if not r.dry and clear_high_entropy_va(exe):
            r.log("  patched %s: cleared HIGH_ENTROPY_VA" % exe.name)
        # The exe is kept across an upgrade; the DLLs still have to land next to it (issue #2).
        copy_runtime_dlls(r, rtlib.parent, install, prev_dlls=manifest.get("runtime_dlls"))
        cur_dlls = [dll.name for dll in sorted(Path(rtlib.parent).glob("*.dll"))]
        if manifest.get("runtime_dlls") != cur_dlls:
            manifest["runtime_dlls"] = cur_dlls
            save_install_manifest(install, manifest, dry=r.dry)
        if not r.dry and sig is not None:
            stamp.parent.mkdir(parents=True, exist_ok=True)
            stamp.write_text(json.dumps(sig), encoding="utf-8")
        return r.end_step("link", started, True, "the boot exe is already there")
    lift = install / "build" / "lift"
    obj = install / "build" / "obj-zig"
    inc = repo / "third_party" / "nxrecomp" / "recomp" / "include"
    stub = repo / "xc3" / "src" / "xc3_stub.cpp"
    if not stub.is_file():
        return r.end_step("link", started, False, "the package has no xc3/src/xc3_stub.cpp")
    mcpu = "-mcpu=" + cpu_variant(zig)
    # ZIG_FLAGS starts with -target <triple>; the processor goes right after the triple.
    flags = [str(zig), "c++", "-target", "x86_64-windows-gnu", mcpu] + ZIG_FLAGS[2:]
    srcs = sorted(lift.glob("*/*.cpp"))
    if not srcs:
        return r.end_step("link", started, False, "nothing was lifted")
    headers_stamp = obj / "headers.sha256"
    headers_hash = lift_headers_hash(repo)
    has_current_headers = headers_stamp.is_file() and headers_stamp.read_text(encoding="ascii") == headers_hash
    objs = []
    todo = []
    for s in srcs:
        o = obj / s.parent.name / (s.stem + ".o")
        o.parent.mkdir(parents=True, exist_ok=True)
        objs.append(o)
        if not has_current_headers or not o.is_file() or o.stat().st_mtime < s.stat().st_mtime:
            todo.append((s, o))
    if todo:
        n = jobs if jobs > 0 else max(2, (os.cpu_count() or 4) - 1)
        from concurrent.futures import ThreadPoolExecutor, as_completed

        # Precompile <nxrecomp/cxx.h> + "funcs.h" once per multi-shard module so Zig/Clang parses funcs.h once instead of 32x.
        cxx_h = inc / "nxrecomp" / "cxx.h"
        cxx_mtime = cxx_h.stat().st_mtime if cxx_h.is_file() else 0.0
        shard_counts = collections.Counter(s.parent.name for s, _ in todo if s.name.startswith("c_"))
        pch_jobs = []
        pch_map = {}
        for mod_name, count in sorted(shard_counts.items()):
            if count < 2:
                continue
            mod_dir = lift / mod_name
            funcs_h = mod_dir / "funcs.h"
            if not funcs_h.is_file():
                continue
            pch_dir = obj / mod_name
            pch_dir.mkdir(parents=True, exist_ok=True)
            pch_hdr = pch_dir / "nx_pch.h"
            pch_out = pch_dir / "nx_pch.h.pch"
            want_hdr = '#include <nxrecomp/cxx.h>\n#include "funcs.h"\n'
            if not pch_hdr.is_file() or pch_hdr.read_text(encoding="utf-8") != want_hdr:
                pch_hdr.write_text(want_hdr, encoding="utf-8", newline="\n")
            deps_mtime = max(funcs_h.stat().st_mtime, cxx_mtime)
            if has_current_headers and pch_out.is_file() and pch_out.stat().st_mtime >= deps_mtime:
                pch_map[mod_name] = pch_out
            else:
                pch_jobs.append((mod_name, mod_dir, pch_hdr, pch_out))
        if pch_jobs:
            def build_pch(item):
                mod_name, mod_dir, pch_hdr, pch_out = item
                p = subprocess.run(flags + ["-I" + str(inc), "-I" + str(mod_dir), "-x", "c++-header", str(pch_hdr), "-o", str(pch_out)],
                                   cwd=str(repo), capture_output=True, text=True, errors="replace")
                return mod_name, pch_out, p.returncode
            with ThreadPoolExecutor(max_workers=min(n, len(pch_jobs))) as ex:
                for mod_name, pch_out, rc in ex.map(build_pch, pch_jobs):
                    if rc == 0 and pch_out.is_file():
                        pch_map[mod_name] = pch_out

        # Longest-processing-time first keeps big main/sdk shards from forming a single-core tail.
        todo.sort(key=lambda item: item[0].stat().st_size, reverse=True)
        r.log("  compiling %d of %d file(s), %d at a time%s"
              % (len(todo), len(srcs), n, " (%d module PCH)" % len(pch_map) if pch_map else ""))

        def build(item):
            s, o = item
            extra = ["-include-pch", str(pch_map[s.parent.name])] if (s.name.startswith("c_") and s.parent.name in pch_map) else []
            p = subprocess.run(flags + extra + ["-I" + str(inc), "-I" + str(s.parent), "-c", str(s), "-o" + str(o)],
                               cwd=str(repo), capture_output=True, text=True, errors="replace")
            return s, p.returncode, (p.stderr or "")[-400:]

        done = 0
        with ThreadPoolExecutor(max_workers=n) as ex:
            futures = [ex.submit(build, t) for t in todo]
            for f in as_completed(futures):
                s, rc, err = f.result()
                done += 1
                r.note_progress("compile %d/%d" % (done, len(todo)), 100.0 * done / len(todo))
                if rc != 0:
                    r.log("  %s failed: %s" % (s.name, err.strip()[:300]))
                    return r.end_step("link", started, False, "compiling %s failed" % s.name)
        r.log("  compiled %d file(s)" % len(todo))
        if not r.dry:
            headers_stamp.write_text(headers_hash, encoding="ascii")
    rsp = obj / "objects.rsp"
    if not r.dry:
        obj.mkdir(parents=True, exist_ok=True)
        rsp.write_text("".join('"%s"\n' % o for o in objs), encoding="utf-8")
    # Skip generating xc3_boot.pdb (469 MB) since sweep_leftovers deletes it right after link.
    argv = ([str(zig), "c++", "-target", "x86_64-windows-gnu", "-O1", "-w", "-fno-exceptions", "-fno-rtti",
             "-Wl,--strip-debug", "-DXC3_MODULES_7", "@" + str(rsp), str(stub),
             "-I" + str(inc), "-I" + str(stub.parent), str(rtlib), "-o", str(exe)])
    if r.run(argv) != 0:
        return r.end_step("link", started, False, "the exe did not link")
    if not r.dry and exe.is_file() and clear_high_entropy_va(exe):
        r.log("  patched %s: cleared HIGH_ENTROPY_VA" % exe.name)
    copy_runtime_dlls(r, rtlib.parent, install, prev_dlls=manifest.get("runtime_dlls"))
    finalize_m3_state(r, install)
    manifest["runtime_dlls"] = [dll.name for dll in sorted(Path(rtlib.parent).glob("*.dll"))]
    if want_link is not None:
        manifest["link"] = want_link
    save_install_manifest(install, manifest, dry=r.dry)
    if not r.dry and sig is not None:
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(json.dumps(sig), encoding="utf-8")
    return r.end_step("link", started, True)

def _is_reparse_point(p):
    """True for a junction or a symlink. `exists()» cannot tell a broken one from nothing at all."""
    try:
        st = Path(p).lstat()
    except OSError:
        return False
    return bool(getattr(st, "st_file_attributes", 0) & 0x400)   # FILE_ATTRIBUTE_REPARSE_POINT


def junction(link, target, r):
    # A moved install leaves these junctions pointing at the old absolute path (mklink /J stores an absolute target).
    # `link.exists()» is then False - the target is gone - and `is_symlink()» is False, because a junction is not a
    # symlink, so the old code went on to mklink and that failed: the reparse point was still there. Setup then said
    # "could not link exefs" and could not repair an install that had only been renamed (issue #95).
    if link.exists() and not _is_reparse_point(link):
        return 0                                    # a real folder (a dump placed there by hand): leave it alone
    if _is_reparse_point(link):
        try:
            same = os.path.normcase(os.path.realpath(link)) == os.path.normcase(os.path.realpath(target))
        except OSError:
            same = False
        if same:
            return 0
        if not r.dry:
            try:
                link.rmdir()                        # removes the junction, never what it points at
            except OSError:
                pass
    r.log("  linking %s -> %s" % (link, target))
    if r.dry:
        return 0
    link.parent.mkdir(parents=True, exist_ok=True)
    return subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode


def link_boot_romfs(r, repo, install):
    """Give the dev profile the relative romfs path it looks for.

    The game runs from <repo>/xc3/build/boot with NXRT_FS_ROMFS=game/romfs - a path relative to that
    working directory, which is what keeps the tree portable. Nothing created it, so an install finished "ready to
    play" and the first launch died: "fs: RomFS folder 'game/romfs' cannot be served" -> svcBreak, exit 4.
    The relative path is the right shape, so the install supplies it rather than the launcher learning a new one.
    """
    romfs = install / "romfs"
    if not romfs.is_dir():
        r.log("  no %s; the game will not find a romfs" % romfs)
        return 0
    return junction(repo / "xc3" / "build" / "boot" / "game" / "romfs", romfs, r)


# The packages of the Xenoblade Chronicles 3 - Nintendo Switch 2 Edition .nup (title ids as the NUP lists them): the program
# (its ExeFS, with a placeholder romfs) and the add-on contents. The game's real data is add-on index 9; indices 1-4 are the
# DLC packs. An add-on's id is the application id 010074F013262000 + 0x1000 + its index, which is how the game mounts it.
XC3_PROGRAM_TID = "040074F013262001"
XC3_ADDON_INDICES = (1, 2, 3, 4, 9)
XC3_DATA_INDEX = 9
XC3_ADDON_GB = {1: 0.04, 2: 0.21, 3: 0.19, 4: 4.3, 9: 27.4}    # for the progress text only


def addon_tid(index):
    return "%016X" % (0x010074F013263000 + index)


def has_game_data(install):
    """The game's data is there: add-on 9 holds bf3.ard (its archive) and bf3.arh (the index)."""
    root = dlc_folder(install) / addon_tid(XC3_DATA_INDEX).lower() / "romfs"
    return (root / "bf3.ard").is_file() and (root / "bf3.arh").is_file()


def is_game_romfs(folder):
    """The program's own romfs: a placeholder (dummy.bin) in this game, so any non-empty folder."""
    return folder is not None and folder.is_dir() and any(folder.iterdir())


def find_romfs(dump, explicit):
    if explicit:
        return explicit if is_game_romfs(explicit) else None
    for candidate in (dump / "romfs", dump.parent / "romfs", dump):
        if candidate.is_dir() and is_game_romfs(candidate) and not (candidate / "main").is_file():
            return candidate
    return None


def find_dlc_romfs(dump_hint, index):
    """The RomFS of add-on `index` in a loose dump: <dump>/dlc/<id>/romfs, <dump>/<id>/romfs or under XC3_AOC_DIR."""
    roots = []
    env_src = os.environ.get("XC3_AOC_DIR", "")
    if env_src:
        roots.append(Path(env_src))
    if dump_hint is not None:
        hint = Path(dump_hint)
        roots.extend([hint / "dlc", hint, hint.parent / "dlc", hint.parent])
    tid = addon_tid(index)
    for root in roots:
        for cand in (root / tid.lower() / "romfs", root / tid / "romfs"):
            if cand.is_dir() and any(cand.iterdir()):
                return cand
    return None


def dlc_folder(install):
    return install / "game" / "dlc"


def _is_reparse_point(path):
    """True for a junction or a symlink (lstat sees the reparse bit, exists() cannot tell a broken one from nothing)."""
    try:
        st = Path(path).lstat()
    except OSError:
        return False
    return bool(getattr(st, "st_file_attributes", 0) & 0x400)


def dlc_present(install):
    """The add-on indices whose RomFS folder is in place, in order."""
    return [i for i in XC3_ADDON_INDICES
            if (dlc_folder(install) / addon_tid(i).lower() / "romfs").is_dir()
            and any((dlc_folder(install) / addon_tid(i).lower() / "romfs").iterdir())]


def write_dlc_index(install, r):
    """indices.txt tells the guest which add-on contents exist: one list index per line."""
    root = dlc_folder(install)
    if r.dry:
        return
    root.mkdir(parents=True, exist_ok=True)
    present = dlc_present(install)
    (root / "indices.txt").write_text("".join("%d\n" % i for i in present), encoding="ascii", newline="\n")


def dlc_data_id():
    """The 16-hex folder name of the game's data add-on: program id + 0x1000 + its index (misc.cpp)."""
    return addon_tid(XC3_DATA_INDEX).lower()


def link_dlc(install, r, dump_hint=None):
    """Make <install>/game/dlc/<id>/romfs point at each add-on RomFS, and write indices.txt.

    From a .nup the add-on packages are extracted straight to that place, from a loose dump the player's own folders are
    linked (a junction: no copy, the dump stays read-only).
    """
    for index in XC3_ADDON_INDICES:
        target = dlc_folder(install) / addon_tid(index).lower() / "romfs"
        if target.is_dir() and any(target.iterdir()):
            continue                          # extracted from the .nup, or linked on an earlier run
        source = find_dlc_romfs(dump_hint, index)
        if source is None:
            where = "<dump>/dlc/%s/romfs" % addon_tid(index).lower()
            if index == XC3_DATA_INDEX:
                r.log("  add-on %d: none found, this is the game's data (boot will stop at the aoc mount); expected files in %s" % (index, where))
            else:
                r.log("  add-on %d: none found, optional DLC pack skipped (your dump has no files in %s; add them there and run setup again to use it)" % (index, where))
            continue
        if junction(target, source, r) != 0:
            r.log("  add-on %d: could not link %s" % (index, target))
            continue
        r.log("  add-on %d: %s -> %s" % (index, target, source))
    write_dlc_index(install, r)


def step_ingest(r, repo, install, nup, dump, exefs_in, romfs_in):
    started = r.step("ingest")
    exefs = install / "exefs"
    romfs = install / "romfs"
    if have_modules(exefs) and is_game_romfs(romfs) and has_game_data(install):
        link_dlc(install, r, dump_hint=dump or exefs_in)
        return r.end_step("ingest", started, True, "the game files are already installed")
    py = PYTHON_EXE or resolve_python(repo)
    extract = repo / "tools" / "analysis" / "nup_extract.py"
    if nup:
        if not have_modules(exefs):
            r.note_progress("unpacking the ExeFS")
            if r.run([py, extract, "--nup", nup, "--tid", XC3_PROGRAM_TID, "--part", "exefs", "--out", exefs]) != 0:
                return r.end_step("ingest", started, False, "the exefs could not be unpacked (is this the game's .nup?)")
        if not is_game_romfs(romfs):
            if r.run([py, extract, "--nup", nup, "--tid", XC3_PROGRAM_TID, "--part", "romfs", "--out", romfs]) != 0:
                return r.end_step("ingest", started, False, "the program's romfs could not be unpacked")
        for index in XC3_ADDON_INDICES:
            out = dlc_folder(install) / addon_tid(index).lower() / "romfs"
            if out.is_dir() and any(out.iterdir()) and not (out / ".nup_partial").exists():
                continue
            r.note_progress("unpacking add-on content %d (about %.1f GB)" % (index, XC3_ADDON_GB[index]))
            if r.run([py, extract, "--nup", nup, "--tid", addon_tid(index), "--part", "romfs", "--out", out]) != 0:
                return r.end_step("ingest", started, False,
                                  "add-on %d could not be unpacked: the game needs it, is it in the .nup?" % index)
        link_dlc(install, r)
    elif exefs_in or dump:
        base = exefs_in or dump
        found = base if (base / "main").is_file() else base / "exefs"
        if not have_modules(found):
            return r.end_step("ingest", started, False, "no NSO modules in %s" % found)
        if junction(exefs, found, r) != 0:
            return r.end_step("ingest", started, False, "could not link exefs")
        rom = find_romfs(dump or exefs_in, romfs_in)
        if rom is not None:
            if junction(romfs, rom, r) != 0:
                return r.end_step("ingest", started, False, "could not link romfs")
        elif not r.dry:
            romfs.mkdir(parents=True, exist_ok=True)         # the program's romfs is only a placeholder in this game
            (romfs / "dummy.bin").write_bytes(b"")
        link_dlc(install, r, dump_hint=dump or exefs_in)
        if not has_game_data(install):
            return r.end_step("ingest", started, False,
                              "the game's data (add-on %d: bf3.ard and bf3.arh) is not in the dump" % XC3_DATA_INDEX)
    else:
        return r.end_step("ingest", started, False, "give --nup or --dump")
    return r.end_step("ingest", started, has_game_data(install))


# The switches the game needs before it runs at all. xc3/src/xc3_boot.cpp reads the first two - they arm hooks at
# fixed sdk offsets, which is why they stay opt-in rather than default-on - and the sdk reads the rest. tools/run/play.ps1
# takes the same list (--emit-env) for a checkout, and a package writes it to launch.env. A headless run without them
# dies in under a second and names no shader block.
GAME_ENV = {
    "XC3_301_BOOTPARAM": "1",
    "XC3_301_VAMM": "1",
    "XC3_301_OPUS": "1",
    "XC3_301_AUDIO": "1",
    "NXRT_PROCESS_SYSTEM_RESOURCE_SIZE": "0x6000000",
    "NXRT_TITLE_DISPLAY_VERSION": "3.0.0",
    # NXRT_SYSTEM_LANGUAGE is deliberately not here: an env value wins over [system] language in nxrt.ini, the launcher's
    # pick ([tweaks] language in controls.ini) and the Windows display language, so a pin rewritten on every setup put
    # every player back on English and broke mods that need another language (Unburger reads bdat/ub in place of bdat/jp,
    # issue #1). The launcher still hands nxrt.ini's [system] language over as the env value; the headless prefill pins
    # its own (PREFILL_LANGUAGE) so the run stays the same on every machine.
    "NXRT_IPC_STUB_RESULT": "0",
    "NXRT_MEMORY_LIMIT_GB": "24",
    "NXRT_NVN_QUAD_SPLIT": "16",
    # The light list's registration mask is derived after every list draw ([nvn] earlyz_mask, on by default) but only
    # for the shaders in [nvn] earlyz_fs, whose default is the eleven of the old list. The game's list now has more,
    # so those drew without a rebuilt mask and the black rectangle came back (measured 2026-11-18: "fs d3aa3541 writes
    # a storage image but is not in earlyz_fs, so the mask is not rebuilt"). auto = every shader, gated by the format
    # test inside the rebuild.
    "NXRT_NVN_EARLYZ_FS": "auto",
    # NXRT_NVN_PRESENT_AHEAD is deliberately not here: an env value wins over everything, and whether the guest may run a
    # frame ahead depends on the GPU ([nvn] present_ahead = auto, xc3_boot.cpp: only while [nvn] mirror_capture is on).
    "NXRT_NVN_EARLYZ_MASK": "1",
    # The deferred lighting pass is one full-screen triangle with cull BACK; with the wrong front face it is culled and
    # the whole frame stays at the G-buffer's albedo (flat, untextured, black-looking). the working value is 2;
    # the runtime default is 1, so a launcher that forgets this renders the scene wrong.
    "NXRT_NVN_FRONT_FACE_MODE": "2",
    # Only the languages the game has: American English / Latin American Spanish fall back to British / Spanish.
    "NXRT_TITLE_SUPPORTED_LANGUAGES": "Japanese,BritishEnglish,French,German,Italian,Spanish,"
                                       "Chinese,Taiwanese,Korean,SimplifiedChinese,TraditionalChinese",
    # NXRT_UPSCALE_RENDER_QUALITY is deliberately not here: an env value wins over nxrt.ini, so a pin would make the render
    # quality of the F1 menu and of [upscale] render_quality do nothing. Small GPUs choose Quality in F1 (see README).
}


# The language of the headless prefill. launch.env no longer pins one (see GAME_ENV), and the prefill should not follow
# whatever the machine running setup is set to; a caller's own NXRT_SYSTEM_LANGUAGE still wins.
PREFILL_LANGUAGE = "en-US"


def launch_env(install):
    """Write <install>/launch.env from GAME_ENV and hand it back.

    The launcher starts the game on its own (the package must not need anything outside itself), so the switches have
    to exist somewhere both it and the headless prefill can read. Keeping them in a file the engine writes avoids the
    second copy in Rust that would drift the first time one side changed.
    """
    path = install / "launch.env"
    text = ("# The switches the game needs. Written by tools/setup/xc3_setup.py from GAME_ENV on every\n"
            "# setup and read by the launcher (Play) and by the headless prefill, so there is one list, not two.\n")
    for k in sorted(GAME_ENV):
        text += "%s=%s\n" % (k, GAME_ENV[k])
    path.write_text(text, encoding="utf-8", newline="\n")
    return dict(GAME_ENV)


def step_shaders_package(r, repo, install, py, jobs):
    """Translate the game's shaders into the cache the runtime reads.

    The shaders sit inside the game's RomFS (and the add-on RomFS): in the plain shader containers and in groups embedded
    in ordinary resource files, often inside zlib "xbc1" records. tools/shader/cache/extract_xc3.py walks both RomFS trees
    and writes every distinct block; build_cache.py translates them with the harness and installs the cache in
    <install>/shader_cache/spirv, which is where [nvn] shader_cache points. A package ships no cache: it is derived from the
    player's own copy of the game. A handful of blocks exist in no file (the game builds them at run time); the headless
    prefill that follows collects exactly those.
    """
    started = r.step("shaders")
    spirv = install / "shader_cache" / "spirv"
    harness = repo / "tools" / "spirv_harness" / "spirv_harness.exe"
    # Two halves, two markers: results.tsv says the archive was walked, "prefilled" says the headless run named what no
    # file contains. They are separate on purpose - a setup that dies between them used to look finished (12,132 in the
    # cache, 5 missing, black title) and every later setup skipped the step entirely.
    scanned = (spirv / "results.tsv").is_file() and any(spirv.glob("*.spv"))
    prefilled = install / "build" / "prefilled"
    sig = install_runtime_signature(install, repo)
    prefill_stamp = install / "build" / "prefill-stamp.json"

    manifest = load_install_manifest(install)
    want_shaders = shader_inputs_hash(repo, install)
    want_prefill = prefill_inputs_hash(want_shaders)
    prev_shaders = manifest.get("shaders")
    prev_prefill = manifest.get("prefill")

    # Legacy seeding: an existing install without an install-manifest.json must not be forced to re-translate all
    # 12,132 archive shaders on its first manifest-enabled upgrade.
    if prev_shaders is None and scanned:
        r.log("  manifest: seeded shaders from existing cache (legacy install)")
        manifest["shaders"] = want_shaders
        prev_shaders = want_shaders
        if prefilled.is_file() and (not prefill_stamp.is_file() or link_stamp_matches(prefill_stamp, sig)):
            manifest["prefill"] = want_prefill
            prev_prefill = want_prefill
        save_install_manifest(install, manifest, dry=r.dry)

    need_refresh = scanned and (prev_shaders != want_shaders)
    if prev_prefill is not None:
        prefill_stale = prefilled.is_file() and (prev_prefill != want_prefill or need_refresh)
    else:
        # Legacy install whose prefill-stamp.json was already mismatched against the runtime (#83).
        prefill_stale = prefilled.is_file() and prefill_stamp.is_file() and not link_stamp_matches(prefill_stamp, sig)
    if prefill_stale:
        r.log("  shader prefill inputs changed; running the headless prefill pass again (the cache is kept)")
        if not r.dry:
            prefilled.unlink(missing_ok=True)
    if scanned and not need_refresh and not r.dry:
        translate_played_blocks(r, repo, install, py, harness, spirv, jobs=jobs)
    if scanned and not need_refresh and prefilled.is_file() and not prefill_stale:
        if not r.dry and sig is not None and not link_stamp_matches(prefill_stamp, sig):
            prefill_stamp.parent.mkdir(parents=True, exist_ok=True)
            prefill_stamp.write_text(json.dumps(sig), encoding="utf-8")
        return r.end_step("shaders", started, True, "the shader cache is already there")
    if not scanned or need_refresh:
        tool = first_file(repo / "tools" / "shader" / "cache" / "build_cache.py", repo / "tools" / "shader-cache" / "build_cache.py")
        extractor = tool.parent / "extract_xc3.py"
        addon_romfs = [dlc_folder(install) / addon_tid(i).lower() / "romfs" for i in dlc_present(install)]
        if not tool.is_file() or not extractor.is_file():
            return r.end_step("shaders", started, False, "the package has no tools/shader/cache/build_cache.py")
        if not harness.is_file():
            return r.end_step("shaders", started, False, "the package has no shader harness")
        if not has_game_data(install):
            return r.end_step("shaders", started, False, "no game data (add-on %d) under %s" % (XC3_DATA_INDEX, dlc_folder(install)))
        n = jobs if jobs > 0 else max(2, (os.cpu_count() or 4) - 1)
        if need_refresh:
            r.log("  shader translator or archive changed; re-translating archive shaders in-place (append-only; takes about as long as first-time setup)")
        else:
            r.log("  reading the archive and translating what the cache lacks; this is the long step")
        # The progress filter drops everything that is not a stage line, which also dropped the child's traceback:
        # a failing shader step used to say "the shader chain failed" and nothing else (issue #5, 2026-11-18). Keep the
        # tail and print it when the child exits non-zero.
        tail = collections.deque(maxlen=40)
        progress = shader_progress(r)

        def keep(line, tail=tail, progress=progress):
            tail.append(line)
            progress(line)

        blocks = install / "build" / "shader-blocks"
        programs_out = spirv.parent / "programs.bin"
        ex = [str(py), str(extractor)]
        for folder in addon_romfs:             # the game's shaders sit in its data (add-on 9) and in the DLC packs
            ex += ["--romfs", str(folder)]
        ex += ["--out", str(blocks), "--programs", str(programs_out), "--jobs", str(n)]
        r.note_progress("reading the game's shaders")
        rc = r.run(ex, cwd=repo, on_line=lambda line: r.note_progress(line.strip()[:140]) if "files" in line else None)
        if rc != 0:
            return r.end_step("shaders", started, False, "the shaders could not be read from the game files (exit %d)" % rc)
        cmd = [str(py), str(tool), "--blocks", str(blocks), "--cache", str(spirv), "--harness", str(harness),
               "--stage", str(install / "build" / "shader-cache"), "--jobs", str(n)]
        if need_refresh:
            cmd.append("--refresh")
        rc = r.run(cmd, cwd=repo, on_line=keep)
        if rc != 0:
            r.log("  the shader chain exited with code %d; its last lines:" % rc)
            for ln in tail:
                r.log("  | " + ln.rstrip()[:300])
            return r.end_step("shaders", started, False, "the shader chain failed (exit %d); see the lines above" % rc)
        r.log("  %d shader(s) from the game files" % len(list(spirv.glob("*.spv"))))
        if need_refresh:
            # spirv.preload.pack is read before loose .spv files; explicitly drop it after refreshing shaders.
            drop_preload_pack(r, spirv)
        manifest["shaders"] = want_shaders
        save_install_manifest(install, manifest, dry=r.dry)
    else:
        # Re-walking the archive only retries the 22 blocks the translator rejects, and build_cache.py treats "not one
        # shader came out" as a hard failure - measured 2026-11-18. The scan half is done; only the prefill is missing.
        r.log("  the archive scan is already there; only the headless prefill is missing")
    programs = spirv.parent / "programs.bin"
    cached = len(list(spirv.glob("*.spv")))
    skip_prefill, complete_at = prefill_gate(cached, manifest)
    if skip_prefill:
        # Nothing is missing, so a run here would spend the cap naming no block and be killed (upstream issue #205).
        note = ""
        r.log("  prefill: %d shader(s) in the cache, at or above the %d this install already completed at; nothing to collect"
              % (cached, complete_at))
        if not r.dry:
            prefilled.write_text("%d in the cache: nothing was missing\n" % cached, encoding="utf-8")
    else:
        note = prefill_package(r, repo, install, py, harness, spirv, jobs=jobs)
    r.log("  %d shader(s) in the cache" % len(list(spirv.glob("*.spv"))))
    if not prefilled.is_file():
        note = note or "the headless prefill named no block; the cache has the archive's share only"
        mods = code_patch_mods(install)
        if mods:
            note += ("; code patches from %s are compiled into this build - disable the mod and run Set up again "
                     "if the patch was written for another build" % ", ".join(mods))
        return r.end_step("shaders", started, False, note)
    manifest["shaders"] = want_shaders
    manifest["prefill"] = want_prefill
    manifest["shader_count"] = len(list(spirv.glob("*.spv")))   # what "complete" means on this install (issue #205)
    save_install_manifest(install, manifest, dry=r.dry)
    if not r.dry and sig is not None:
        prefill_stamp.parent.mkdir(parents=True, exist_ok=True)
        prefill_stamp.write_text(json.dumps(sig), encoding="utf-8")
    exe = install / "xc3_boot.exe"
    if exe.is_file() and programs.is_file():
        patched = install / "build" / "exefs-patched"
        exefs_dir = patched if (patched / "m3_state.json").is_file() and (patched / "main").is_file() else install / "exefs"
        env = launch_env(install)
        env["NXRT_NVN_SHADER_CACHE"] = str(spirv)
        r.log("  precompiling GPU pipeline cache from %s..." % programs.name)
        r.note_progress("precompiling GPU pipeline cache")
        rc = r.run([str(exe), "--exefs", str(exefs_dir), "--link", "host", "--gfx", "headless",
                    "--prepare-shaders", "--log", str(install / "setup" / "prepare.log")],
                   cwd=install, env=env)
        if rc != 0:
            r.log("  pipeline precompile returned exit %d (will retry automatically on launch)" % rc)
    return r.end_step("shaders", started, True)


# The runtime's words for a start-up that died, and the one thing the player can do about each. A GPU driver older than
# Vulkan 1.3 is the common one: the game needs 1.3, the driver refuses the instance, and before this table existed the
# setup page said "the headless run exited with code 1" and stopped there.
VULKAN_HINTS = (
    # markers in the runtime's log, a short form for the step's note, and the line the player reads
    (("VK_ERROR_INCOMPATIBLE_DRIVER", "vkCreateInstance failed (-9)", "Vulkan 1.3 is required"),
     "the GPU driver does not offer Vulkan 1.3",
     "the GPU driver does not offer Vulkan 1.3 and the game needs it: install the newest driver for the card and run the "
     "setup again (the Vulkan runtime comes with the driver)"),
    (("no Vulkan loader found",),
     "vulkan-1.dll is missing",
     "vulkan-1.dll is not on this machine: install the GPU driver - it ships the Vulkan loader"),
    (("no usable Vulkan 1.3 GPU",),
     "no GPU here offers Vulkan 1.3",
     "Vulkan starts, but no GPU here offers 1.3 with the features the renderer needs: install the newest driver for the card"),
    (("no Vulkan physical device",),
     "the driver lists no GPU",
     "the driver loaded but lists no GPU - a remote desktop session or a VM without GPU passthrough reports that"),
)


def log_tail(path, lines=400):
    """The last few hundred lines of a log the game wrote. It is written continuously, so it can be megabytes."""
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            f.seek(max(0, f.tell() - 128 * 1024))
            text = f.read().decode("utf-8", "replace")
    except OSError:
        return []
    return text.splitlines()[-lines:]


def log_message(line):
    """A runtime log line without its "[  1.234 I t5678 -]" prefix."""
    return line.split("] ", 1)[1].strip() if "] " in line else line.strip()


def log_seconds(tail):
    """The timestamp of the last line, or None: a run that stops at 1.2 s never reached the renderer."""
    for line in reversed(tail):
        m = re.match(r"\[\s*([\d.]+)\s", line)
        if m:
            try:
                return float(m.group(1))
            except ValueError:
                return None
    return None


def exit_text(code):
    """An exit code as the page should print it: a Windows crash code is hex, and reads as noise in base ten."""
    if code >= 0x80000000 or code < 0:
        return "it crashed (0x%08X)" % (code & 0xFFFFFFFF)
    return "it exited with code %d" % code


def prefill_failure(log_path):
    """(the line that explains the stop, its short form, what to do about it) for a prefill that collected nothing.

    Three things end a prefill with no block collected and only one of them is a finished prefill: start-up died (a GPU
    driver older than Vulkan 1.3 is the usual cause), the cap came before the renderer drew anything, or there really
    was nothing missing. The runtime writes its own log - the prefill's own output goes to NUL - so the reason has been
    in this file all along; a failed run reached the setup page as a bare exit code, which is what "stuck at the prefill
    step" looked like in the reports. Returns ("", "", "") when the log is silent, so the caller keeps the old answer.
    """
    tail = log_tail(log_path)
    if not tail:
        return "", "", ""
    text = "\n".join(tail)
    reason = ""
    for line in tail:
        if "device creation failed:" in line or "graphics device:" in line or "runtime start-up failed" in line:
            reason = log_message(line)
    if not reason:
        for line in reversed(tail):
            # "frame times: no frame was presented yet" is the gauge's summary of a run that never presented, not the reason
            # it never did - it was picked as the cause of a prefill failure and told the reporter the wrong thing (issue #25,
            # 2026-11-21). Skip report lines; the reason is an error above them.
            if "frame times:" in line or "no frame presented in the last" in line:
                continue
            if re.match(r"^\[\s*[\d.]+\s+[EF]\b", line):
                reason = log_message(line)
                break
    if not reason:
        stopped = log_seconds(tail)
        if stopped is not None and stopped < 5.0:
            reason = "the run stopped %.1f s in, before the renderer drew anything" % stopped
    short, hint = next(((s, h) for markers, s, h in VULKAN_HINTS if any(m in text for m in markers)), ("", ""))
    return reason, short, hint


def prefill_stderr_reason(path):
    """The last non-empty line the prefill wrote to stderr, for a run whose own log stops before naming a reason.

    die() prints there and exits, and nothing of it reaches the runtime's log file, so a start-up failure looked like
    "it crashed, no reason" - the shape issue #122 arrived in. Returns "" when the file is absent or empty.
    """
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    for line in reversed([l.strip() for l in text.splitlines()]):
        if line:
            return line[:200]
    return ""


COMPLETE_SHADER_CACHE = 0   # no documented size for XC3: only the size an install's own successful run recorded counts


def complete_shader_count(manifest):
    """The cache size this install was last seen complete at, or 0 when it has not recorded one yet."""
    try:
        seen = int(manifest.get("shader_count") or 0)
    except (TypeError, ValueError):
        seen = 0
    return seen if seen > 0 else COMPLETE_SHADER_CACHE


def translate_played_blocks(r, repo, install, py, harness, spirv, jobs=0):
    """Translate the shader blocks the game asked for while it was played and the cache lacked.

    The launcher starts every session with NXRT_NVN_DUMP_MISSING=<install>/work/missing, so a block that exists in no game
    file (the game builds it at run time) is written there the first time a scene needs it. The headless prefill only
    sees what the first seconds of the game ask for; this is the rest. It runs on every Set up, translates what is there
    into the cache, and empties the folder: a block that did not translate is asked for again by the next session, so
    nothing is lost by clearing it. The blocks stay in the install folder and are never shipped.
    Returns the number of blocks that were waiting.
    """
    folder = install / "work" / "missing"
    blocks = sorted(folder.glob("code_*.bin")) if folder.is_dir() else []
    if not blocks:
        return 0
    tool = first_file(repo / "tools" / "shader" / "cache" / "build_cache.py", repo / "tools" / "shader-cache" / "build_cache.py")
    if not tool.is_file() or not harness.is_file() or not (folder / "manifest.tsv").is_file():
        r.log("  %d shader block(s) recorded while playing; the translator is not here, they stay for the next Set up" % len(blocks))
        return len(blocks)
    # [nvn] live_translate already translates these during play; a block it installed has its .spv in the cache. Only the
    # rest needs the translator (build_cache exits 5, "not one shader came out", when every block was already there).
    done_live = sum(1 for b in blocks if (spirv / (b.name[len("code_"):-len(".bin")] + ".spv")).is_file())
    if done_live == len(blocks):
        r.log("  %d shader block(s) recorded while playing were already translated during play" % len(blocks))
        shutil.rmtree(folder, ignore_errors=True)
        return len(blocks)
    r.log("  %d shader block(s) recorded while playing (%d already translated during play); translating them into the cache"
          % (len(blocks), done_live))
    before = len(list(spirv.glob("*.spv")))
    n = jobs if jobs > 0 else max(2, (os.cpu_count() or 4) - 1)
    rc = r.run([str(py), str(tool), "--blocks", str(folder), "--cache", str(spirv), "--harness", str(harness), "--jobs", str(n)],
               cwd=repo, on_line=shader_progress(r))
    added = len(list(spirv.glob("*.spv"))) - before
    if rc != 0 and added <= 0:
        r.log("  the recorded blocks did not translate (exit %d); the game asks for them again if a scene needs them" % rc)
    else:
        r.log("  %d recorded block(s) added to the shader cache" % max(added, 0))
    shutil.rmtree(folder, ignore_errors=True)
    return len(blocks)


def prefill_gate(cached, manifest):
    """(skip, complete_at) for the headless prefill.

    The pass exists to collect the few blocks no file contains. On a cache that already holds them it starts,
    prepares every program, then names nothing for the rest of the cap and is killed - and the step reported that as a
    failure for a cache that was complete (upstream issue #205). The number to compare against is the one this
    install's own successful run recorded, so a cache that shrank still runs; an install that has not recorded one
    yet always runs the pass.
    """
    complete_at = complete_shader_count(manifest)
    return complete_at > 0 and cached >= complete_at, complete_at


# Give cold driver pipeline builds time to finish before ending discovery.
def prefill_package(r, repo, install, py, harness, spirv, seconds=120, jobs=0):
    """Run the game headless once and translate whatever the archive scan could not name.

    A handful of blocks are in no file at all - the game builds them at run time - so scanning the archive
    can never be complete on its own (measured: 12,154 from the archive, 5 more that exist nowhere). The runtime
    already knows which blocks it is missing, so one short headless run collects exactly those.
    """
    exe = install / "xc3_boot.exe"
    if not exe.is_file():
        r.log("  prefill: no xc3_boot.exe yet, skipping")
        return ""
    missing = install / "build" / "missing"
    prefilled = install / "build" / "prefilled"
    if missing.is_dir():
        shutil.rmtree(missing, ignore_errors=True)
    missing.mkdir(parents=True, exist_ok=True)
    env = {
        "NXRT_NVN_DUMP_MISSING": str(missing),
        # Names the samplers that read the stencil plane through a float one, one line per (shader, binding); the patcher
        # below turns those into legal uint samplers. A fresh cache has no such lines without this (handover 125).
        "NXRT_NVN_DS_DEBUG": "1",
        "NXRT_NVN_SHADER_CACHE": str(spirv),
        # <install>/romfs, not game/romfs: that junction is made by the done step, which runs *after* this one, so a
        # fresh install had nothing there and the game died on RomFS 0x7D402 five seconds in (measured 2026-11-18).
        "NXRT_FS_ROMFS": str(install / "romfs"),
        "NXRT_FS_SAVE_DIR": str(install / "save"),
        # The prefill is a real game run, only without a window: it initialises the audio device too, and the title
        # music then plays out of a "setup" that the player did not start (issue #105). Nothing here listens to it.
        # The clock-paced sink is silent but still paces audio callbacks.
        "NXRT_AUDIO_SINK": "paced",
    }
    log = install / "setup" / "prefill.log"
    errlog = install / "setup" / "prefill.err.txt"
    patched = install / "build" / "exefs-patched"
    exefs_dir = patched if (patched / "m3_state.json").is_file() and (patched / "main").is_file() else install / "exefs"
    argv = [str(exe), "--exefs", str(exefs_dir), "--link", "host", "--gfx", "headless", "--log", str(log)]
    # rtld and main are the two modules every build loads first; a copy that lost them (an upgrade that moved the
    # ExeFS, a half-finished junction) fails inside the loader, and the loader's message used to be discarded with
    # stderr - so the pass looked like a crash with no cause (issue #122). Say it here instead.
    absent = [m for m in ("rtld", "main") if not (exefs_dir / m).is_file()]
    if absent:
        r.log("  prefill: the ExeFS at %s is missing %s" % (exefs_dir, ", ".join(absent)))
        return "the ExeFS the prefill loads from is incomplete (%s missing in %s)" % (", ".join(absent), exefs_dir)
    r.log("  prefill: the game runs headless for up to %d s to name the blocks no file contains" % seconds)
    full = os.environ.copy()
    full.update(launch_env(install))
    full.setdefault("NXRT_SYSTEM_LANGUAGE", PREFILL_LANGUAGE)
    full.update(env)
    # The runtime writes its own log file; stderr carries what cannot reach it, which is exactly the fatal line a
    # start-up failure prints (die(): "module file not found: <exefs>\\rtld"). It used to go to DEVNULL, so a crash
    # reached the setup page as a bare exit code and the reason was lost (issue #122).
    try:
        errlog.parent.mkdir(parents=True, exist_ok=True)
        errfile = open(errlog, "wb")
    except OSError:
        errfile = subprocess.DEVNULL
    try:
        p = subprocess.Popen(argv, cwd=str(install), env=full,
                             stdout=subprocess.DEVNULL, stderr=errfile)
    except OSError as e:
        if hasattr(errfile, "close"):
            errfile.close()
        r.log("  prefill: could not start the game (%s); the cache stays as the archive left it" % e)
        return "the headless prefill could not start: %s" % e
    started_wait = time.time()
    deadline = started_wait + seconds
    seen = 0
    ds_count = 0
    log_pos = 0
    last_activity = started_wait
    while time.time() < deadline and p.poll() is None:
        n = len(list(missing.glob("code_*.bin")))
        if n != seen:
            seen = n
            last_activity = time.time()
            r.note_progress("prefill: %d block(s) collected" % n)
        if log.is_file():
            try:
                with open(log, "rb") as lf:
                    lf.seek(log_pos)
                    chunk = lf.read()
                    log_pos += len(chunk)
                hits = chunk.count(b"ds_debug:")
                if hits:
                    ds_count += hits
                    last_activity = time.time()
            except OSError:
                pass
        now_t = time.time()
        if (seen > 0 or ds_count > 0) and (now_t - started_wait >= 12.0) and (now_t - last_activity >= 6.0):
            r.log("  prefill: settled after %.1f s (%d block(s), %d ds line(s))" % (now_t - started_wait, seen, ds_count))
            break
        time.sleep(0.5)
    finished = p.poll()
    killed = finished is None
    if killed:
        p.kill()
        p.wait()
    if hasattr(errfile, "close"):
        errfile.close()
    blocks = sorted(missing.glob("code_*.bin"))
    r.log("  prefill: collected %d block(s)" % len(blocks))
    if not blocks:
        # Nothing missing is the normal second run, and a failed one must not look like it: that is how the missing
        # switches went unnoticed. The failure is the case the reports called "stuck at the prefill step" - the reason
        # is in the run's own log, and the page used to show only an exit code.
        reason, short, hint = prefill_failure(log)
        # stderr also contains regular warnings while a healthy run is still active.
        if not reason and not killed and finished != 0:
            reason = prefill_stderr_reason(errlog)
        if reason or hint or (not killed and finished != 0):
            r.log("  prefill: the headless run named no block - the cache stays as the archive left it")
            if finished is not None and finished != 0:
                r.log("  prefill: " + exit_text(finished))
            if reason:
                r.log("  prefill: " + reason)
            if hint:
                r.log("  prefill: " + hint)
            r.log("  prefill: the run's own log: %s" % log)
            how = "exited with code %d" % finished if (finished is not None and finished != 0) else "was stopped"
            # The cap is how long the pass may run, not how long it did: a run that died 2 s in was reported as
            # "after 40 s", which reads like a timeout and hides that it crashed on start-up (issue #75).
            ran = max(0.0, time.time() - started_wait)
            return "the headless prefill %s after %.0f s without naming a block: %s" % (how, ran, short or reason[:96] or hint[:96])
        retype_ds_samplers(r, repo, py, spirv, log)
        prefilled.write_text("0 collected: nothing was missing\n", encoding="utf-8")
        return ""
    n = jobs if jobs > 0 else max(2, (os.cpu_count() or 4) - 1)
    rc = r.run([str(py), str(first_file(repo / "tools" / "shader" / "cache" / "build_cache.py", repo / "tools" / "shader-cache" / "build_cache.py")), "--blocks", str(missing),
                "--cache", str(spirv), "--harness", str(harness), "--jobs", str(n)], cwd=repo,
               on_line=shader_progress(r))
    if rc != 0:
        r.log("  prefill: the collected blocks did not translate; the game will still run")
        return ""
    retype_ds_samplers(r, repo, py, spirv, log)
    prefilled.write_text("%d collected and translated\n" % len(blocks), encoding="utf-8")
    return ""

def retype_ds_samplers(r, repo, py, spirv, log):
    """Retype the stencil-plane samplers the prefill's ds_debug lines named (format-07753).

    A cache translated from the archive alone declares those samplers as float while the runtime binds an S8_UINT
    view, so the descriptor never matches and the deferred lighting's class mask reads black: characters and the
    background come out untextured. The old flow needed a second full play session to get these lines; the prefill
    run produces them, so the first launch is already correct.
    """
    patch = repo / "tools" / "shader" / "patch_ds_samplers.py"
    if not patch.is_file():
        r.log("  prefill: no tools/shader/patch_ds_samplers.py in the package; stencil samplers stay as they are")
        return
    rc = r.run([str(py), str(patch), "--cache", str(spirv), "--log", str(log)], cwd=repo)
    if rc == 0:
        r.log("  prefill: stencil-plane samplers retyped from the ds_debug lines")
    else:
        r.log("  prefill: no stencil sampler needed retyping (exit %d)" % rc)


def shader_progress(r):
    """build_cache.py reports stages and streamed counters; pass those on so the page shows movement."""
    stage = ""

    def on_line(line):
        nonlocal stage
        s = line.strip()
        if s[:1] == "[" and any(k in s for k in ("index", "extract", "plan", "stage", "translate", "install", "pack")):
            stage = s.split("]", 1)[0].lstrip("[")
            r.note_progress(s[:140])
            return
        m = re.match(r"^(\d+)/(\d+)\b", s)
        if m:
            done, total = int(m.group(1)), int(m.group(2))
            pct = (100.0 * done / total) if total > 0 else None
            label = stage or ("extract" if "groups=" in s else "translate")
            r.note_progress("%s %d/%d" % (label, done, total), pct)
    return on_line

def step_done_package(r, repo, install):
    """The package runs the exe from <install>, which looks for game/romfs there (not under a build folder)."""
    started = r.step("done")
    # Also here, not only in the shaders step: a package whose cache was already complete skips that step entirely,
    # and the launcher still needs the switches.
    launch_env(install)
    if not r.dry:
        gone = sweep_leftovers(install)
        if gone:
            r.log("  removed after the build: " + ", ".join(sorted(gone)))
        made = write_ini(install, repo)
        if made:
            r.log("  wrote nxrt.ini")
        seeded = seed_pipeline_keys(install, repo)
        if seeded:
            r.log("  seeded pipeline_keys.bin: %d pipelines added (the prewarm builds them at start-up)" % seeded)
        unshadowed = unshadow_ini(install)
        if unshadowed:
            r.log("  nxrt.ini: dropped " + ", ".join(unshadowed) + " (old defaults that override today's; see #57 / #73)")
    game = install / "game"
    if not r.dry:
        game.mkdir(parents=True, exist_ok=True)
    junction(game / "romfs", install / "romfs", r)
    link_dlc(install, r)
    if not r.dry:
        (install / "setup_state.tsv").write_text("mprs_setup_state\t1\nmeta\tfinished\t1\n", encoding="utf-8")
    r.write_status(state="done", note="ready to play")
    return r.end_step("done", started, True, "ready to play")


# The template used to seed keys that the F1 page owns, and nxrt.ini wins over controls.ini (play.cpp merge_env), so
# the player's choice was replaced on every launch: [hdr] mode = auto pinned HDR (#57), [gfx] window_width/height pinned
# the window size (#73). [xc3] fps = 60 held updated installs at 60 fps after the default became the display's rate.
# New installs no longer get them. An nxrt.ini written by an older template still holds them, so
# setup drops each one while it still carries exactly the old default - a value the player set is left alone.
SHADOWED_DEFAULTS = (("hdr", "mode", "auto"), ("gfx", "window_width", "1920"), ("gfx", "window_height", "1080"), ("xc3", "fps", "60"))


def _shadowed_key(section, line):
    body = line.split(";")[0].strip()
    if "=" not in body:
        return None
    name, _, value = body.partition("=")
    name = name.strip().lower()
    value = value.strip().strip('"').lower()
    for sec, key, default in SHADOWED_DEFAULTS:
        if section == sec and name == key and value == default:
            return sec + "/" + key
    return None


def seed_pipeline_keys(install, repo):
    """Give a fresh install the pipeline list the prewarm builds at start-up (pipeline_keys.bin).

    The runtime learns one by playing: every pipeline created at a draw is recorded and built ahead on the next run.
    Without a list, each effect met for the first time (the first fight above all) is compiled while the game waits,
    a stall of 0.3 s to 1 s. The seed holds the pipelines of the opening and the first fights, so a new player starts
    with them already built. It is only a head start: an existing pipeline_keys.bin is the player's and stays, and
    only the seed's pipelines it does not hold yet are added after its own (a player who set up with an older seed
    gets the ones a newer seed learned, without losing or reordering what the game recorded for them).
    Returns the number of pipelines added (0 when nothing changed).
    """
    dst = install / "pipeline_keys.bin"
    for cand in (repo / "engine" / "pipeline_keys.seed", repo / "config" / "pipeline_keys.seed"):
        if not cand.is_file():
            continue
        if not dst.is_file():
            shutil.copyfile(cand, dst)
            return len(read_pipeline_keys(cand)[1])
        return merge_pipeline_keys_into(dst, cand)
    return 0


PIPELINE_KEYS_MAGIC = b"NXPKEYS2"
PIPELINE_KEYS_HEADER = 16
PIPELINE_KEYS_FIXED = 32   # three u64 shader hashes + the u64 usampler mask; the plain key bytes follow


def read_pipeline_keys(path):
    """(size of the plain key bytes, [record bytes]) of an NXPKEYS2 file, or (None, []) when it is not one.

    The layout is the runtime's (nvn_prewarm.cpp): magic, u32 size, u32 pad, then records of 32 + size bytes. A torn last
    record (the game was killed while appending) is dropped, as the runtime does.
    """
    try:
        data = Path(path).read_bytes()
    except OSError:
        return None, []
    if len(data) < PIPELINE_KEYS_HEADER or data[:8] != PIPELINE_KEYS_MAGIC:
        return None, []
    size = int.from_bytes(data[8:12], "little")
    rec = PIPELINE_KEYS_FIXED + size
    n = (len(data) - PIPELINE_KEYS_HEADER) // rec
    h = PIPELINE_KEYS_HEADER
    return size, [data[h + i * rec:h + (i + 1) * rec] for i in range(n)]


def merge_pipeline_keys_into(dst, seed):
    """Append to the player's key file the seed's records it lacks. Returns how many were added.

    A file that is not a key file of the same layout is left alone (the runtime starts a new one by itself).
    """
    size_d, have = read_pipeline_keys(dst)
    size_s, extra = read_pipeline_keys(seed)
    if size_d is None or size_s is None or size_d != size_s:
        return 0
    known = set(have)
    add = []
    for r in extra:
        if r not in known:
            known.add(r)
            add.append(r)
    if not add:
        return 0
    # Rewrite from the parsed records: a torn tail would otherwise sit between the player's keys and the new ones.
    tmp = Path(str(dst) + ".new")
    with open(tmp, "wb") as f:
        f.write(PIPELINE_KEYS_MAGIC + size_d.to_bytes(4, "little") + (0).to_bytes(4, "little"))
        for r in have:
            f.write(r)
        for r in add:
            f.write(r)
    os.replace(tmp, dst)
    return len(add)


def unshadow_ini(install):
    """Drop the keys an older template seeded with their default, so today's default or the F1 page decides again."""
    ini = install / "nxrt.ini"
    if not ini.is_file():
        return []
    lines = ini.read_text(encoding="utf-8", errors="replace").splitlines(keepends=True)
    section = ""
    kept = []
    dropped = []
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            section = stripped[1:-1].strip().lower()
            kept.append(line)
            continue
        hit = _shadowed_key(section, line)
        if hit:
            dropped.append(hit)
        else:
            kept.append(line)
    if not dropped:
        return []
    ini.write_text("".join(kept), encoding="utf-8", newline="\n")
    return dropped


def ini_path_value(value, install):
    """A configured path as the ini should carry it: relative to the install folder when it lives inside it.

    Absolute paths pinned the install to one drive letter, so moving or renaming the folder left every path
    pointing at the old place (issue #95). The runtime resolves relative paths against its working directory,
    which the launcher sets to the install folder before it starts xc3_boot.exe, and Explorer does the same for
    a double-click. A path outside the install keeps its absolute form because there is nothing to be relative to.
    """
    try:
        rel = Path(value).resolve().relative_to(Path(install).resolve())
    except (ValueError, OSError):
        return str(value).replace("\\", "/")
    return rel.as_posix() or "."


def write_ini(install, repo):
    """Give a fresh install its nxrt.ini before anything runs: the launcher edits this file, it does not invent it.

    The template lives in the checkout (config/nxrt.ini.in) and in a package (engine/nxrt.ini.in), and every key
    in it is checked against config/keys.tsv by tools/ci/config_table.py --check. Paths are written relative to
    the install folder (see ini_path_value) so the whole tree can be moved or renamed (issue #95).
    """
    ini = install / "nxrt.ini"
    if ini.is_file():
        return None
    template = None
    for cand in (repo / "engine" / "nxrt.ini.in", repo / "config" / "nxrt.ini.in"):
        if cand.is_file():
            template = cand
            break
    if template is None:
        return None
    dlc = install / "dlc"
    for cand in (install / "game" / "dlc", install / "dlc"):
        if cand.is_dir():
            dlc = cand
            break
    values = {
        "exefs": install / "exefs",
        "romfs": install / "romfs",
        "mods": install / "mods",
        "dlc": dlc,
        "shader_cache": install / "shader_cache" / "spirv",
        "bc7_cache": install / "shader_cache" / "bc7",
    }
    text = template.read_text(encoding="utf-8")
    for key, value in values.items():
        text = text.replace("{%s}" % key, ini_path_value(value, install))
    ini.write_text(text, encoding="utf-8", newline="\n")
    return ini


def sweep_leftovers(install):
    """A link leaves a .pdb next to the exe and the cache builder keeps a results.tsv backup; neither ships.

    Measured on a fresh 0.1.3 install: xc3_boot.pdb was 469 MB of a 2.5 GB tree, and the backup 2.5 MB.
    """
    gone = []
    for path in list(install.glob("*.pdb")) + list((install / "shader_cache" / "spirv").glob("results.tsv.bak-*")):
        try:
            path.unlink()
            gone.append(path.name)
        except OSError:
            pass
    return gone


def step_done(r, repo, install):
    started = r.step("done")
    link_boot_romfs(r, repo, install)
    if not r.dry:
        gone = sweep_leftovers(install)
        if gone:
            r.log("  removed after the build: " + ", ".join(sorted(gone)))
        (install / "setup_state.tsv").write_text("mprs_setup_state\t1\nmeta\tfinished\t1\n", encoding="utf-8")
    r.write_status(state="done", note="ready to play")
    return r.end_step("done", started, True, "ready to play")


def _restart_argv(argv, repo):
    """The same command line with --repo pointing at repo (handles both `--repo X` and `--repo=X`)."""
    out = []
    replaced = False
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg == "--repo" and i + 1 < len(argv):
            out += ["--repo", str(repo)]
            i += 2
            replaced = True
            continue
        if arg.startswith("--repo="):
            out.append("--repo=" + str(repo))
            i += 1
            replaced = True
            continue
        out.append(arg)
        i += 1
    if not replaced:
        out += ["--repo", str(repo)]
    return out


def restart_from_payload(repo, argv):
    """Run the engine again from the migrated payload root; return the child's exit code (2 if it cannot start).

    A run that just migrated must not continue in this process. It was started from <root>/tools/python/python.exe,
    that folder moved into app/, and the interpreter's sys.path still holds absolute entries inside it
    (python313.zip), so the first lazily imported stdlib module after the move dies with FileNotFoundError - measured
    in step_link_package's `from concurrent.futures import ...` on the 0.3.1 package, 33 s into the run. Re-running
    costs one process and keeps the setup in an interpreter that still exists. stdout/stderr are inherited, so the
    caller sees the progress lines unchanged; subprocess.call (not os.execv) keeps this process alive to pass the
    exit code back.
    """
    py = resolve_python(repo)
    script = Path(repo) / "engine" / "xc3_setup.py"
    cmd = [str(py), str(script)] + _restart_argv(argv, repo)
    try:
        return subprocess.call(cmd)
    except OSError as exc:
        sys.stderr.write("setup: cannot restart from %s with %s: %s\n" % (repo, py, exc))
        return 2


def main():
    global PYTHON_EXE
    if "--emit-env" in sys.argv[1:]:
        # Prints GAME_ENV as KEY=VALUE lines. tools/run/play.ps1 sources this before launching, so a dev run gets the
        # same switches a package gets from launch.env - the profile no longer keeps a copy that can drift (2026-11-26:
        # a missing NXRT_NVN_EARLYZ_FS=auto turned distant geometry black and looked like a runtime regression).
        for key in sorted(GAME_ENV):
            print("%s=%s" % (key, GAME_ENV[key]))
        return 0
    if "--check-manifest" in sys.argv[1:]:
        cap = argparse.ArgumentParser(description="check install-manifest alignment for a package install")
        cap.add_argument("--check-manifest", action="store_true")
        cap.add_argument("--repo", required=True, help="the install root or its app/ folder")
        cap.add_argument("--install", required=True)
        cap.add_argument("--cpu", default=None)
        cap.add_argument("--seed-legacy", action="store_true")
        cap.add_argument("--package", action="store_true",
                         help="this is a release install: an incomplete payload is broken-package, not checkout")
        ca = cap.parse_args()
        # A pure query: it never migrates (issue #92 phase 2), it only knows where the payload lives.
        res = check_package_manifest(Path(ca.repo).resolve(), Path(ca.install).resolve(), cpu_var=ca.cpu,
                                     seed_legacy=ca.seed_legacy, package=ca.package)
        print(json.dumps(res, sort_keys=True))
        return 0
    if "--migrate-layout" in sys.argv[1:]:
        # Moves a flat release package into <repo>/app and nothing else. Prints one JSON object on stdout; the
        # launcher calls it on start when it finds the payload at the root (issue #92 phase 2), so a failure here
        # has to leave the install exactly as it was and let the launcher keep running in legacy mode.
        mlp = argparse.ArgumentParser(description="move a flat release package into <repo>/app")
        mlp.add_argument("--migrate-layout", action="store_true")
        mlp.add_argument("--repo", required=True, help="the install root (echoed back verbatim in the answer)")
        ma = mlp.parse_args()
        # "repo" in the answer is the path the caller passed, verbatim: it keeps its own state on that string, and
        # resolve() would rewrite it (drive case, 8.3 names, symlinks) for no gain. The work uses the resolved path.
        repo_arg = ma.repo
        repo = Path(ma.repo).resolve()
        before = set(_payload_dirs_in(repo))
        payload = ensure_app_layout(repo)
        after = set(_payload_dirs_in(repo))
        moved = [d for d in package_payload_dirs() if d in before and d not in after]
        # ok means "the payload sits in an app/ folder now": a migration this run did, one an earlier run did, or
        # the caller handed us that folder itself. A flat root that could not be migrated is NOT ok - the install
        # still runs that way, which is why the launcher reads ok=false as "stay in the legacy layout".
        ok = (package_tools(repo / "app") is not None
              or (repo.name.lower() == "app" and package_tools(repo) is not None))
        # "version" is what this run recorded in <app>/.payload, or None when it recorded nothing (the install was
        # already migrated, or the marker could not be written). Added field only: the Rust side reads the answer
        # with serde(default), so an older launcher sees the same object it always did.
        out = {"repo": repo_arg, "app": str(payload), "moved": moved, "ok": ok,
               "version": PAYLOAD_MARKER_WRITTEN}
        if not ok:
            if package_tools(repo) is not None:
                out["reason"] = "the payload is still in the flat layout: the migration did not finish"
            else:
                out["reason"] = ("not a release package: tools/python/python.exe, tools/build/zig/zig.exe "
                                 "or runtime/xc3_rt.lib is missing")
            # stdout carries the JSON the launcher parses; a human watching the console gets the same line.
            sys.stderr.write("migrate-layout: %s\n" % out["reason"])
        print(json.dumps(out, sort_keys=True))
        return 0 if ok else 2
    ap = argparse.ArgumentParser(description="first run of the XC3 NS2 recompilation")
    ap.add_argument("--repo", required=True)
    ap.add_argument("--install", required=True)
    ap.add_argument("--package", action="store_true",
                    help="--repo is a release package; never fall back to the checkout path")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--nup")
    g.add_argument("--dump")
    g.add_argument("--exefs", help="a folder that already holds the modules (romfs given with --romfs)")
    ap.add_argument("--romfs", help="the romfs folder when it is not next to the dump")
    ap.add_argument("--jobs", type=int, default=0,
                    help="parallel compiles for the lift; 0 keeps the build script's own default")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--skip", default="", help="comma separated steps to skip")
    a = ap.parse_args()

    repo = Path(a.repo).resolve()
    install = Path(a.install).resolve()
    nup = Path(a.nup).resolve() if a.nup else None
    dump = Path(a.dump).resolve() if a.dump else None
    exefs_in = Path(a.exefs).resolve() if a.exefs else None
    romfs_in = Path(a.romfs).resolve() if a.romfs else None
    r = Runner(install, a.dry_run)
    skip = {s.strip() for s in a.skip.split(",") if s.strip()}
    r.log("repo    %s" % repo)
    r.log("install %s" % install)
    r.log("input   %s" % (nup or dump or exefs_in))

    # The zip is flat so the 0.3.1 launcher keeps installing it; the five payload folders move into app/ here, and
    # everything below addresses repo = <root>/app (or the checkout root when this is a checkout). --install never
    # changes: build products, the shader cache and the player's files stay at the root.
    repo_in = repo
    repo = ensure_app_layout(repo, r)
    if repo != repo_in:
        # This process just moved the payload out from under its own interpreter, so it cannot run the steps
        # (see restart_from_payload). Only this line is logged: no status.json, no announce, no step - the child
        # starts the run from the beginning, and its --repo is already app/, so it will not migrate again.
        r.log("layout  %s (restarting with the interpreter that lives there now)" % repo)
        return restart_from_payload(repo, sys.argv[1:])
    r.log("layout  %s" % repo)
    PYTHON_EXE = resolve_python(repo)
    if (repo / "tools" / "python" / "python.exe").is_file():
        # The launcher exports <root>/tools/python/python.exe on every start, so an install that was migrated by an
        # earlier run still hands this process a dead path. Children inherit the variable; point it at the real one.
        os.environ["XC3_PYTHON"] = str(PYTHON_EXE)

    # Two shapes of the same tree. A package carries runtime/xc3_rt.dll and tools/{python,build/zig}, so nothing is
    # built here and no toolchain has to exist; a checkout builds the runtime with cmake and clang-cl.
    tools = package_tools(repo)
    if tools:
        r.log("mode    package: the runtime and the compilers travel with it")
        steps = [
            ("doctor", lambda: step_doctor_package(r, repo, tools)),
            ("ingest", lambda: step_ingest(r, repo, install, nup, dump, exefs_in, romfs_in)),
            ("lift", lambda: step_lift_package(r, repo, install, tools[0], a.jobs)),
            ("link", lambda: step_link_package(r, repo, install, tools[1], tools[2], a.jobs)),
            ("shaders", lambda: step_shaders_package(r, repo, install, tools[0], a.jobs)),
            ("done", lambda: step_done_package(r, repo, install)),
        ]
    else:
        # A release install whose payload is incomplete must not slide into the checkout path: a player machine has
        # no cmake and no clang-cl, so every step would fail one at a time with a misleading message instead of
        # "unpack the package again".
        if a.package or repo.name.lower() == "app":
            r.log("ERROR   %s is a release install but the package payload is incomplete" % repo)
            r.log("        expected tools/python/python.exe, tools/build/zig/zig.exe and runtime/xc3_rt.lib")
            r.log("        unpack the release package again over this folder; nothing was changed")
            r.write_status(state="error", note="the package payload is incomplete")
            return 2
        r.log("mode    checkout: the runtime is built here")
        import_toolchain(r)
        steps = [
            ("doctor", lambda: step_doctor(r, repo)),
            ("sources", lambda: step_sources(r, repo)),
            ("runtime", lambda: step_runtime(r, repo)),
            ("ingest", lambda: step_ingest(r, repo, install, nup, dump, exefs_in, romfs_in)),
            ("lift", lambda: step_lift(r, repo, install, a.jobs)),
            ("link", lambda: step_link(r, repo, install)),
            ("done", lambda: step_done(r, repo, install)),
        ]
    r.total_steps = len(steps)
    r.announce()
    for name, fn in steps:
        if name in skip:
            r.end_step(name, time.time(), True, "skipped")
            continue
        if not fn():
            r.write_status(state="error")
            r.log("stopped at %s" % name)
            return 1
    r.write_status(state="done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
