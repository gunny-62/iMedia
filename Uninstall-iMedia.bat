@echo off
setlocal EnableExtensions
cd /d "%~dp0"

echo ==================================================
echo   iMedia Uninstaller
echo ==================================================
echo.

for /f "usebackq delims=" %%I in (`powershell -NoProfile -Command ^
  "$target = Join-Path $env:LOCALAPPDATA 'larp';" ^
  "$modsTarget = '';" ^
  "if (-not (Test-Path $target)) { $alt = Join-Path $env:LOCALAPPDATA 'VODKA'; if (Test-Path $alt) { $target = $alt } }" ^
  "$cfg = Join-Path $env:APPDATA 'app.skuza.vodka\launcher-config.json';" ^
  "if (Test-Path $cfg) {" ^
  "  try {" ^
  "    $j = Get-Content $cfg -Raw | ConvertFrom-Json;" ^
  "    if ($j.paths.larpExe -and (Test-Path (Split-Path $j.paths.larpExe -Parent))) { $target = Split-Path $j.paths.larpExe -Parent }" ^
  "    if ($j.paths.modsDir -and $j.paths.modsDir.Trim() -ne '') { $modsTarget = $j.paths.modsDir.Trim() }" ^
  "  } catch {}" ^
  "}" ^
  "Write-Output $target;" ^
  "Write-Output $modsTarget"`) do (
    if not defined TARGET_DIR (set "TARGET_DIR=%%I") else (set "CUSTOM_MODS_DIR=%%I")
)

if not defined TARGET_DIR set "TARGET_DIR=%LOCALAPPDATA%\larp"
echo Detected install directory: "%TARGET_DIR%"
if defined CUSTOM_MODS_DIR if not "%CUSTOM_MODS_DIR%"=="" echo Detected custom mods directory: "%CUSTOM_MODS_DIR%"
echo.

powershell -NoProfile -Command "if (Get-Process vodka,larp,victory,darner,MiniXS,bandaid -ErrorAction SilentlyContinue) { exit 1 } else { exit 0 }"
if errorlevel 1 (
    echo [ERROR] The game is currently running! Please close the game first and re-run Uninstall-iMedia.bat.
    pause
    exit /b 1
)

taskkill /F /IM imedia-companion.exe >nul 2>&1

set "REMOVE_DATA=N"
set /p "REMOVE_DATA=Also delete saved music, playlists, wallpapers, and settings in mods\iMedia? [y/N]: "

call :CleanModsDir "%TARGET_DIR%\mods"
call :CleanModsDir "%TARGET_DIR%"
if defined CUSTOM_MODS_DIR if not "%CUSTOM_MODS_DIR%"=="" (
    if /I not "%CUSTOM_MODS_DIR%"=="%TARGET_DIR%\mods" call :CleanModsDir "%CUSTOM_MODS_DIR%"
)

echo.
echo [OK] iMedia has been uninstalled.
echo Note: ViceHook files (ViceHook.dll / xinput1_4.dll) were left in place for any other ASI mods.
echo.
pause
exit /b 0

:CleanModsDir
set "MDIR=%~1"
if not exist "%MDIR%" exit /b 0
echo Cleaning "%MDIR%" ...
for %%F in (iMedia.asi iMedia.asi.disabled iMedia.asi.off iMedia.asi.old* iMedia.dll iMedia.dll.disabled iMedia.dll.off iMedia.dll.old* custom-radio.dll custom-radio.dll.disabled custom-radio.dll.off custom_radio.dll custom_radio.dll.disabled custom_radio.dll.off iMedia.log imedia-companion.exe imedia.ini) do (
    if exist "%MDIR%\%%F" del /F /Q "%MDIR%\%%F" >nul 2>&1
)
if /I "%REMOVE_DATA%"=="Y" (
    if exist "%MDIR%\iMedia" (
        rmdir /S /Q "%MDIR%\iMedia" >nul 2>&1
        echo   Removed "%MDIR%\iMedia"
    )
)
exit /b 0
