@echo off
rem Fetches the pinned third-party build dependencies into .deps\ (default)
rem or the directory given as %1, matching the layout build.cmd expects.
rem Idempotent: existing target folders are skipped. Downloads are cached
rem under _cache\ inside the target. Requires curl.exe and tar.exe
rem (both ship with Windows 10 1803+).
rem
rem Notes:
rem - ImGuiColorTextEdit has no upstream tag, and no commit in
rem   BalazsJako/ImGuiColorTextEdit's history matches the copy this mod
rem   was verified against, so that dependency is vendored in the repo
rem   under .deps\ImGuiColorTextEdit-1.2.0\ instead (force-tracked, MIT).
rem - RE-UE4SS's submodules (UEPseudo, patternsleuth) are not needed:
rem   the first-party GUI/Tab stub in .deps\stubs\ replaces what they
rem   would have provided, and build.cmd never includes them.
setlocal
cd /d "%~dp0"
set "DEST=%~1"
if not defined DEST set "DEST=%~dp0.deps"
if not exist "%DEST%" mkdir "%DEST%"
set "CACHE=%DEST%\_cache"
if not exist "%CACHE%" mkdir "%CACHE%"

if not exist "%DEST%\ImGuiColorTextEdit-1.2.0\TextEditor.h" echo WARNING: ImGuiColorTextEdit-1.2.0 missing - it is tracked in the repo; restore with git checkout.

call :fetch RE-UE4SS https://github.com/UE4SS-RE/RE-UE4SS/archive/refs/tags/v4.0.0.tar.gz RE-UE4SS || exit /b 1
call :fetch imgui https://github.com/ocornut/imgui/archive/refs/tags/v1.92.1.tar.gz imgui-1.92.1 || exit /b 1
call :fetch fmt https://github.com/fmtlib/fmt/archive/refs/tags/11.2.0.tar.gz fmt-11.2.0 || exit /b 1
echo DEPS OK
exit /b 0

rem fetch <name> <url> <target-folder>
:fetch
if exist "%DEST%\%~3\" (
  echo SKIP %~3 already present
  exit /b 0
)
echo FETCH %~1
if not exist "%CACHE%\%~1" mkdir "%CACHE%\%~1"
curl -fsSL "%~2" -o "%CACHE%\%~1.tar.gz" || exit /b 1
tar -xzf "%CACHE%\%~1.tar.gz" -C "%CACHE%\%~1" || exit /b 1
rem GitHub archives contain one top-level directory; move it into place
rem under the versioned name regardless of the archive's internal prefix.
for /d %%d in ("%CACHE%\%~1\*") do move "%%d" "%DEST%\%~3"
if exist "%DEST%\%~3\" (
  echo OK %~3
) else (
  echo FAILED to place %~3
  exit /b 1
)
exit /b 0
