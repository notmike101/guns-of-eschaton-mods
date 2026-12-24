@echo off
rem Builds the UE4SS C++ mod against the installed UE4SS v4.0.0 headers and
rem generates an import lib from the shipped UE4SS.dll exports.
setlocal
cd /d "%~dp0"
if not defined VCVARS set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined GAMEBIN set "GAMEBIN=C:\Games\steam\steamapps\common\GunsOfEschaton\DG\Binaries\Win64"
call "%VCVARS%" >nul || exit /b 1
set "RE=%~dp0..\..\.deps\RE-UE4SS"
set "IMGUI=%~dp0..\..\.deps\imgui-1.92.1"
set "TEXTEDIT=%~dp0..\..\.deps\ImGuiColorTextEdit-1.2.0"
set "FMT=%~dp0..\..\.deps\fmt-11.2.0"
set "MODDIR=%GAMEBIN%\ue4ss\Mods\FreeTextMessages\dlls"

dumpbin /exports "%GAMEBIN%\ue4ss\UE4SS.dll" > exports.txt || exit /b 1
if exist names.txt del names.txt
rem Import every decorated (C++) export, not just CppUserModBase: the mod also
rem links UE4SS bridge functions (ProcessEvent, FindAllOf, FMemory, ...).
setlocal enabledelayedexpansion
for /f "tokens=4" %%a in (exports.txt) do (
  set "sym=%%a"
  if "!sym:~0,1!"=="?" echo !sym!>>names.txt
)
endlocal
findstr /B /C:"?" names.txt >nul || (echo NO DECORATED EXPORT NAMES FOUND & exit /b 1)
(
  echo LIBRARY UE4SS
  echo EXPORTS
  type names.txt
) > ue4ss.def
lib /MACHINE:X64 /def:ue4ss.def /out:UE4SS.lib || exit /b 1

cl /nologo /W3 /O2 /MD /EHsc /std:c++20 /utf-8 /LD FreeTextMessages.cpp ^
  /I "%~dp0..\..\.deps\stubs" ^
  /I "%RE%\UE4SS\include" ^
  /I "%RE%\deps\first\String\include" ^
  /I "%RE%\deps\first\File\include" ^
  /I "%RE%\deps\first\Input\include" ^
  /I "%RE%\deps\first\Helpers\include" ^
  /I "%RE%\deps\first\DynamicOutput\include" ^
  /I "%IMGUI%" ^
  /I "%TEXTEDIT%" ^
  /I "%FMT%\include" ^
  UE4SS.lib user32.lib || exit /b 1

if not exist "%MODDIR%" mkdir "%MODDIR%"
copy /Y FreeTextMessages.dll "%MODDIR%\main.dll" || exit /b 1
echo BUILD OK
