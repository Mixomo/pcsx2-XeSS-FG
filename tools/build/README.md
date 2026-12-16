# Local build (Windows x64)

This fork is built with `build.bat`, from the repository root. It no longer uses GitHub Actions.

```bat
build.bat                 :: Incremental Release (also runs on double-click)
build.bat devel -Run      :: Devel, and launch pcsx2-qt when done
build.bat debug -Clean    :: Debug from scratch
build.bat -Tests          :: build and run the unit tests
build.bat -UpdateDeps     :: download the precompiled dependencies again
build.bat -SetupOnly      :: only prepare the environment
build.bat -Help           :: all options
```

Extra CMake options: `build.bat -Reconfigure -CMakeArgs "-DENABLE_GSRUNNER=ON"`.

## Updating from official PCSX2

`update.bat` brings the new commits from `PCSX2/pcsx2` (`master`) into the current branch with a *merge*, without losing the fork's changes:

```bat
update.bat -DryRun        :: what would come in and which files could conflict, without changing anything
update.bat                :: merges (asks what to do with uncommitted changes: commit or stash)
update.bat -Build         :: merges and builds with -Reconfigure (add -UpdateDeps if the dependencies changed)
update.bat -Stash         :: stashes uncommitted changes, merges, and restores them
update.bat -Commit        :: commits uncommitted changes before merging
```

Before merging, it creates the branch `backup/<branch>-<date>`; to go back: `git reset --hard backup/...`. The `upstream` remote stays read-only (push disabled). GitHub workflows that upstream modifies are deleted again automatically. Any other conflicts (`.ts` translations, `GSState.cpp`, `GSDevice12.cpp`, etc.) are resolved by hand, or undone with `git merge --abort`.

## What `tools/build/build.ps1` does

1. Looks for Visual Studio 2022 17.10+ (or 2026) with MSVC x64 using `vswhere`, and loads `vcvars64`.
2. Uses CMake ≥ 3.25, Ninja and the system 7-Zip. If any is missing, it downloads a portable copy to `.local/tools`.
3. Prepares `deps/`:
   - By default it downloads the official `PCSX2/pcsx2-windows-dependencies` package and verifies its SHA256 using the GitHub API.
   - With `-DepsFromSource`, it builds them from source with `tools/scripts/windows/build-dependencies.bat`. This takes more than an hour and needs 7-Zip and Git for Windows.
4. Downloads the Intel XeSS SDK 3.0.2 (XeFG, which uses XeLL internally) to `.local/sdk/xess-3.0.2`, pinned by version and SHA256. CMake detects it automatically, defines `ENABLE_XEFG`, and copies `libxess_fg.dll` and `libxell.dll` to `bin/`.
5. Downloads `bin/resources/patches.zip` if it is missing. It can be skipped with `-SkipPatches`.
6. Configures with CMake + Ninja in `build/<config>`. It only reconfigures when the arguments change. Then it builds and runs `cmake --install`, which copies the exe, DLLs and Qt to `bin/`.

Everything downloaded is stored in `.local/` and `deps/`, which are ignored by git. To start from scratch, delete those two folders and `build/`.

## Layout

- `build.bat`: entry point.
- `tools/build/`: bootstrap and build script.
- `tools/scripts/`: scripts that used to live in `.github/workflows/scripts`: Windows, Linux and macOS dependencies, AppImage, Flatpak, etc.
