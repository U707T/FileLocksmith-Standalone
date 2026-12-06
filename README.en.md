# FileLocksmith Standalone

**[中文](README.md)** · [Download](https://github.com/U707T/FileLocksmith-Standalone/releases) · [Changelog](CHANGELOG.md) · [Details (中文)](docs/details-zh.md)

[![ci](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml/badge.svg)](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml)
[![release](https://img.shields.io/github/v/release/U707T/FileLocksmith-Standalone?include_prereleases)](https://github.com/U707T/FileLocksmith-Standalone/releases)

"Who is locking this file?" — Microsoft PowerToys' FileLocksmith, extracted into a **single exe**:
see what's holding a file, kill the process, force-unlock it, or delete it. ~550 KB, system DLLs only
(no PowerToys, no Windows App SDK, no .NET, no VC++ runtime).

## Quick start

**GUI**: download `FileLocksmith-x64.exe` from Releases → double-click → **drag a file or folder into the window**
(or drop it onto the exe icon, or use the Explorer context menu).

**CLI** (the common ones):

| Command | What it does |
| --- | --- |
| `FileLocksmith.exe report.docx` | list whoever holds the file |
| `FileLocksmith.exe report.docx --json` | machine-readable output (stdout is exactly one JSON line; errors go to stderr) |
| `FileLocksmith.exe report.docx --unlock` | force-unlock: close their handles, **do not kill the process** (each handle is re-checked first) |
| `FileLocksmith.exe report.docx --kill` | kill the holding processes (image path + creation time are verified first, so a reused PID is never killed) |
| `FileLocksmith.exe app.lnk --kill` | kill **all running instances** of that app plus their children (the Chrome / VS Code case; same-named exe instances are included) |
| `FileLocksmith.exe report.docx --delete` | delete it (to the Recycle Bin; asks before force-closing handles) |
| `FileLocksmith.exe report.docx --delete --no-unlock` | same, but never closes anyone else's handles |
| `FileLocksmith.exe report.docx --kill --dry-run` | **rehearsal**: print which processes would be killed / handles closed / paths fail — **without doing anything** (zero side effects) |
| `FileLocksmith.exe --register` | add an Explorer context-menu entry (HKCU, no admin needed) |

> Passing a **directory** recurses into every file under it. `--unlock` / `--kill` on a directory
> therefore acts on *all* files inside it, and requires an explicit `--yes`.
>
> Exit codes: `0` success; `1` failure or partial failure (query/enumeration failure, a path that was never checked,
> refused/failed action).

Everything else: `FileLocksmith.exe --help`.

## Features

- Culprit list: process / PID / user / how it holds the file (`handle ×N` or `module mapping`) / files,
  with multi-select and a right-click menu;
- **Click a column header to sort** (click again to toggle ascending/descending; the active column shows an
  arrow, survives rescans, and the selection is kept by PID);
- **Paste paths (Ctrl+V / File → Paste paths from clipboard)**: paste paths from build logs, Explorer's
  "Copy as path", or chat text — split by line, outer quotes tolerated, appended to the current check;
- **See what is being checked**: with multiple paths the subtitle shows "first path (and N more)", the full
  list is in the hover tooltip and File → View checked paths…; unreadable paths are no longer just a number —
  the status bar names one or two and File → View unchecked paths… lists them all;
- **Help → Copy diagnostics**: one click puts version/OS/elevation/integration state plus the current paths
  and result counts on the clipboard (paste it into a bug report);
- `Force unlock`: close other processes' file handles without killing them (with a risk prompt; scoped to the
  selection; every handle is re-checked before closing, reused/stale handle values are skipped);
- `Delete`: up to three confirmations (delete → force-close handles → delete on reboot) — works on locked files;
  multiple paths are deleted **one by one**, so one failure no longer aborts the rest;
- Drop a `.lnk` / `.exe`: expand **all running instances** of that app plus their children and kill them in one go
  (a shortcut's launch arguments do not participate in matching, so same-named instances are included; rows carry the PID);
- Explorer context menu + "Send to" entry; **drag & drop works in elevated mode too** (since 2.0.4);
  the right-click menu can also open **the process's own location** (distinct from "Open checked file location");
- Action results (how many processes killed / handles closed / paths deleted) stay visible in the status bar;
- **Closing the window during a scan now asks once** and explains that it waits for the current scan to finish;
- Remembers window position/size and column widths; a saved position on a now-missing monitor falls back to default;
- No config file, no logs, no telemetry.

## Requirements

Windows 10 / 11 x64 (Win7 SP1+ per API declarations); verified on Windows 10 22H2 and Server 2022;
no runtime dependencies.

## Build

```bat
build-msvc.bat        :: Windows + VS 2022
```
```bash
# Cross-compile from Linux (this is how the mingw asset in each Release is built)
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=toolchain-mingw.cmake -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

## Local tests (the same 21 cases as CI)

```powershell
# run from the repo root; the built exe lives under build\Release\ or dist\ (no exe in the repo)
pwsh -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\build\Release\FileLocksmith.exe
```

## Known limitations

- Without admin rights some system processes stay invisible / untouchable (the UI offers "restart as administrator");
- Force unlock is like yanking a USB drive from a running program: the holder may error out, crash or lose
  unsaved data — you get a confirmation, but it's your call;
- Killing a process is a hard kill; there is no "save your work" graceful shutdown;
- The GUI has no automated tests (CI covers the CLI paths only) — report drag & drop / button issues as an issue;
- Closing the window during a scan asks once, but still waits for that scan to finish (can be tens of seconds on
  busy machines; the window disappears first). Cancelling mid-scan is not supported.

## More

Internals (handle enumeration + hang protection), repo layout, compatibility rationale, CI details and the
full test checklist → **[details (in Chinese)](docs/details-zh.md)**.

Derived from Microsoft PowerToys (MIT, see `LICENSE-PowerToys-MIT.txt`); full license in `LICENSE`.
