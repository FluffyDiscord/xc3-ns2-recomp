# Xenoblade Chronicles 3 Recomp launcher

Tauri 2 launcher for the Xenoblade Chronicles 3 (Nintendo Switch 2 Edition) static recompilation. It ships no game
files and never writes to your .nup. It unpacks your own `.nup` into the install folder (`nup_dump/`), runs the setup engine
(`xc3_setup.py`) on your PC, and starts `xc3_boot.exe` with the game's `game/romfs` and `game/dlc` folders.

- Build: `npm install`, then `npm run tauri build -- --no-bundle`; the exe is `src-tauri/target/release/xc3-launcher.exe`.
- Development: `npm run tauri dev`; `cargo test` in `src-tauri` runs the unit tests.
- Setup state is read from `<install>/setup/status.json`, so a paused setup continues where it stopped. The full log is `setup.log`
  in the same folder.
- Settings edit `nxrt.ini` in the install folder (graphics, upscaler, frame rate); `launch.env` is read at Play.
- Updates: at start the launcher asks GitHub for the latest release of this repository (switch it off on the About page: `skip_update_check` in `launcher.json`), and the About page installs it: `XC3-package-dist-*.zip` is downloaded with `curl.exe`, checked against the SHA-256 GitHub lists for the asset, unpacked with `tar.exe` and moved over the install folder (the previous version is kept in `update/old` until the next start and put back if a step fails; your saves, settings and built game are never touched). Build-time `XC3_UPDATE_REPO` / `XC3_BUILD_ID` point a fork's launcher at the fork; `XC3_LAUNCHER_PRETEND_VERSION` makes a launcher look older to test the path.
- The icon is drawn by `icon/make_icon.py` (no outside artwork); `npx tauri icon icon/icon.png -o src-tauri/icons` makes the sizes.
