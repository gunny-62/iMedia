@echo off
setlocal EnableExtensions
cd /d "%~dp0"

echo ==================================================
echo   iMedia v1.6.0 Installer
echo ==================================================
echo.

set "IMEDIA_BAT=%~f0"
set "IMEDIA_SRC=%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$raw = [IO.File]::ReadAllText($env:IMEDIA_BAT); $parts = $raw -split '(?m)^::PS_START::\r?\n', 2; if ($parts.Count -lt 2) { exit 1 }; Invoke-Expression $parts[1]"
set "RC=%ERRORLEVEL%"

echo.
if not "%RC%"=="0" (
    pause
    exit /b %RC%
)

echo [OK] Installed iMedia v1.6.0 (ViceHook ASI)!
echo You can now launch the game normally.
echo.
pause
exit /b 0

::PS_START::
$ErrorActionPreference = 'Stop'

$srcRoot   = $env:IMEDIA_SRC.TrimEnd('\')
$srcMods   = Join-Path $srcRoot 'mods'
$srcAsi    = Join-Path $srcMods 'iMedia.asi'
$srcVh     = Join-Path $srcMods 'ViceHook.dll'
$srcData   = Join-Path $srcMods 'iMedia'
$srcLoader = Join-Path $srcRoot 'optional-loader\xinput1_4.dll'
if (-not (Test-Path -LiteralPath $srcLoader)) {
    $altLoader = Join-Path $srcRoot 'xinput1_4.dll'
    if (Test-Path -LiteralPath $altLoader) { $srcLoader = $altLoader }
}

if (-not (Test-Path -LiteralPath $srcAsi)) {
    Write-Host '[ERROR] mods\iMedia.asi not found next to Install-iMedia.bat.'
    Write-Host '        Extract the full zip first, then run Install-iMedia.bat.'
    exit 1
}

$running = Get-Process -Name vodka,larp,victory,darner,MiniXS,bandaid -ErrorAction SilentlyContinue
if ($running) {
    Write-Host '[ERROR] The game is currently running! Please close the game first and re-run Install-iMedia.bat.'
    exit 1
}

Get-Process -Name 'imedia-companion' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

# Detect target launcher directory and any configured custom mods directory
$target = ''
$customMods = ''
$nativeModsOff = $false

$cfg = Join-Path $env:APPDATA 'app.skuza.vodka\launcher-config.json'
if (Test-Path -LiteralPath $cfg) {
    try {
        $j = Get-Content -LiteralPath $cfg -Raw | ConvertFrom-Json
        if ($j.paths -and $j.paths.larpExe) {
            $p = Split-Path -Path $j.paths.larpExe -Parent
            if ($p -and (Test-Path -LiteralPath $p)) { $target = $p }
        }
        if ($j.paths -and $j.paths.modsDir -and $j.paths.modsDir.Trim() -ne '') {
            $customMods = $j.paths.modsDir.Trim().TrimEnd('\')
        }
        if ($j.launch -and $j.launch.disableNativeMods -eq $true) {
            $nativeModsOff = $true
        }
    } catch {}
}

if (-not $target) {
    $candidates = @(
        (Join-Path $env:LOCALAPPDATA 'VODKA'),
        (Join-Path $env:LOCALAPPDATA 'larp'),
        (Join-Path $env:LOCALAPPDATA 'victory'),
        (Join-Path $env:LOCALAPPDATA 'darner')
    )
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c) { $target = $c; break }
    }
}
if (-not $target) {
    $target = Join-Path $env:LOCALAPPDATA 'VODKA'
}

$target = [IO.Path]::GetFullPath($target).TrimEnd('\')
if (-not (Test-Path -LiteralPath $target)) {
    New-Item -ItemType Directory -Force -Path $target | Out-Null
}

$defaultMods = Join-Path $target 'mods'
if (Test-Path -LiteralPath (Join-Path $target 'runtime\bin\larp.exe')) {
    $defaultMods = Join-Path $target 'runtime\mods'
}

$extraMods = ''
if ($customMods) {
    try { $cm = [IO.Path]::GetFullPath($customMods).TrimEnd('\') } catch { $cm = $customMods.TrimEnd('\') }
    if ($cm -and ($cm -ine $defaultMods)) { $extraMods = $cm }
}

function Test-HasOtherAsi([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir)) { return $false }
    $others = @(Get-ChildItem -LiteralPath $dir -Filter '*.asi' -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -ine 'iMedia.asi' })
    return ($others.Count -gt 0)
}

function Test-HasAnyViceHook([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir)) { return $false }
    foreach ($n in @('ViceHook.dll', 'ViceHook.dll.disabled', 'ViceHook.dll.off')) {
        if (Test-Path -LiteralPath (Join-Path $dir $n)) { return $true }
    }
    return $false
}

# Pick EXACTLY ONE active mods folder so ViceHook.dll and iMedia.asi are never duplicated/shadowed across folders
$activeMods = $defaultMods
$otherMods  = ''
if ($extraMods) {
    $vhDef = Test-HasAnyViceHook $defaultMods
    $vhExt = Test-HasAnyViceHook $extraMods
    if ($vhExt -and -not $vhDef) {
        $activeMods = $extraMods
        $otherMods  = $defaultMods
    } elseif ($vhDef -and -not $vhExt) {
        $activeMods = $defaultMods
        $otherMods  = $extraMods
    } elseif ($vhDef -and $vhExt) {
        if ((Test-HasOtherAsi $defaultMods) -and -not (Test-HasOtherAsi $extraMods)) {
            $activeMods = $defaultMods
            $otherMods  = $extraMods
        } else {
            $activeMods = $extraMods
            $otherMods  = $defaultMods
        }
    } else {
        $activeMods = $extraMods
        $otherMods  = $defaultMods
    }
}

Write-Host ('Target launcher directory: ' + $target)
Write-Host ('Active mods directory:     ' + $activeMods)
if (-not (Test-Path -LiteralPath $activeMods)) {
    New-Item -ItemType Directory -Force -Path $activeMods | Out-Null
}

function Remove-ConflictFile([string]$path, [string]$note) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
        Write-Host ('  [CLEAN] Removed ' + $note + ': ' + $path)
    }
}

function Clean-LegacyIMedia([string]$dir, [bool]$removeAsi) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir)) { return }
    $patterns = @(
        'iMedia.dll', 'iMedia.dll.disabled', 'iMedia.dll.off', 'iMedia.dll.old*',
        'iMedia.asi.disabled', 'iMedia.asi.off', 'iMedia.asi.old*',
        'custom-radio.dll', 'custom-radio.dll.disabled', 'custom-radio.dll.off',
        'custom_radio.dll', 'custom_radio.dll.disabled', 'custom_radio.dll.off',
        'imedia-companion.exe', 'imedia.ini'
    )
    if ($removeAsi) { $patterns += 'iMedia.asi' }
    foreach ($pat in $patterns) {
        Get-ChildItem -LiteralPath $dir -Filter $pat -File -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-ConflictFile $_.FullName 'legacy/conflicting iMedia file'
        }
    }
}

function Test-IsViceHookCopy([string]$filePath) {
    try {
        $bytes = [IO.File]::ReadAllBytes($filePath)
        $text  = [Text.Encoding]::ASCII.GetString($bytes)
        return $text.Contains('no .asi plugins in the ViceHook folder')
    } catch { return $false }
}

# 1. Remove legacy iMedia.dll and disabled/duplicate iMedia files everywhere
Clean-LegacyIMedia $activeMods $false
Clean-LegacyIMedia $target $true
if ($otherMods) { Clean-LegacyIMedia $otherMods $true }

# 2. Remove stray ViceHook.dll accidentally placed in the launcher root
foreach ($stray in @('ViceHook.dll', 'ViceHook.dll.disabled', 'ViceHook.dll.off')) {
    Remove-ConflictFile (Join-Path $target $stray) 'stray root ViceHook file'
}

# 3. Ensure exactly one clean ViceHook.dll in activeMods (re-enable if only .disabled/.off exists, remove duplicate disabled copies)
$dstVh = Join-Path $activeMods 'ViceHook.dll'
if (-not (Test-Path -LiteralPath $dstVh)) {
    foreach ($dis in @('ViceHook.dll.disabled', 'ViceHook.dll.off')) {
        $disPath = Join-Path $activeMods $dis
        if (Test-Path -LiteralPath $disPath) {
            Rename-Item -LiteralPath $disPath -NewName 'ViceHook.dll' -Force
            Write-Host ('  [FIX] Re-enabled existing ViceHook.dll (from ' + $dis + ')')
            break
        }
    }
}
foreach ($vhOld in @('ViceHook.dll.disabled', 'ViceHook.dll.off', 'ViceHook.dll.old*')) {
    Get-ChildItem -LiteralPath $activeMods -Filter $vhOld -File -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-ConflictFile $_.FullName 'conflicting disabled/old ViceHook file'
    }
}
Get-ChildItem -LiteralPath $activeMods -Filter '*.dll' -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -ine 'ViceHook.dll' } | ForEach-Object {
    if (Test-IsViceHookCopy $_.FullName) {
        Remove-ConflictFile $_.FullName 'renamed duplicate ViceHook copy'
    }
}

# 4. Clean duplicate ViceHook.dll in the non-active mods folder if no other ASI mods depend on it
if ($otherMods -and (Test-Path -LiteralPath $otherMods)) {
    foreach ($vhOld in @('ViceHook.dll.disabled', 'ViceHook.dll.off', 'ViceHook.dll.old*')) {
        Get-ChildItem -LiteralPath $otherMods -Filter $vhOld -File -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-ConflictFile $_.FullName 'conflicting disabled ViceHook file'
        }
    }
    $otherVh = Join-Path $otherMods 'ViceHook.dll'
    if (Test-Path -LiteralPath $otherVh) {
        if (-not (Test-HasOtherAsi $otherMods)) {
            Remove-ConflictFile $otherVh 'duplicate ViceHook.dll across mods folders'
        } else {
            Write-Host ('  [WARN] Another ViceHook.dll with other ASI mods exists in: ' + $otherMods)
        }
    }
}

# 5. Install iMedia.asi and data folder (preserving user music/wallpapers/settings)
Copy-Item -LiteralPath $srcAsi -Destination (Join-Path $activeMods 'iMedia.asi') -Force
Write-Host '  [OK] Installed iMedia.asi'

if (Test-Path -LiteralPath $srcData) {
    $dstData = Join-Path $activeMods 'iMedia'
    if (-not (Test-Path -LiteralPath $dstData)) {
        New-Item -ItemType Directory -Force -Path $dstData | Out-Null
    }
    Get-ChildItem -LiteralPath $srcData -Recurse | ForEach-Object {
        $rel = $_.FullName.Substring($srcData.Length).TrimStart('\')
        $dst = Join-Path $dstData $rel
        if ($_.PSIsContainer) {
            if (-not (Test-Path -LiteralPath $dst)) { New-Item -ItemType Directory -Force -Path $dst | Out-Null }
        } else {
            $parent = Split-Path -Path $dst -Parent
            if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
            Copy-Item -LiteralPath $_.FullName -Destination $dst -Force
        }
    }
    Write-Host '  [OK] Installed iMedia data folder'
}

# 6. Keep existing ViceHook.dll if present, otherwise install bundled copy
if (Test-Path -LiteralPath $dstVh) {
    Write-Host '  [OK] Kept existing ViceHook.dll (no conflict/overwrite)'
} elseif (Test-Path -LiteralPath $srcVh) {
    Copy-Item -LiteralPath $srcVh -Destination $dstVh -Force
    Write-Host '  [OK] Installed ViceHook.dll'
}

# 7. Handle optional xinput1_4.dll proxy without breaking native mod loaders or VISE
$hasNativeLoader = $false
$vodkaExe = Join-Path $target 'vodka.exe'
if (Test-Path -LiteralPath $vodkaExe) {
    try {
        $exeText = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($vodkaExe))
        if ($exeText.Contains('LARP_NO_MODS')) { $hasNativeLoader = $true }
    } catch {}
}
if ((-not (Test-Path -LiteralPath (Join-Path $target 'bin\larp.exe'))) -and
    ($activeMods -ieq (Join-Path $env:LOCALAPPDATA 'larp\mods') -or
     $activeMods -ieq (Join-Path $env:LOCALAPPDATA 'victory\mods') -or
     $activeMods -ieq (Join-Path $env:LOCALAPPDATA 'darner\mods'))) {
    $hasNativeLoader = $true
}

if ($hasNativeLoader) {
    $existingXi = Join-Path $target 'xinput1_4.dll'
    if ((Test-Path -LiteralPath $existingXi) -and (Test-Path -LiteralPath $srcLoader)) {
        $hExisting = (Get-FileHash -LiteralPath $existingXi -Algorithm SHA256).Hash
        $hBundled  = (Get-FileHash -LiteralPath $srcLoader -Algorithm SHA256).Hash
        if ($hExisting -eq $hBundled) {
            Remove-Item -LiteralPath $existingXi -Force -ErrorAction SilentlyContinue
            Write-Host '  [CLEAN] Removed redundant xinput1_4.dll proxy (launcher loads ViceHook.dll natively)'
        } else {
            Write-Host '  [OK] Left existing third-party xinput1_4.dll untouched'
        }
    }
    if ($nativeModsOff) {
        Write-Host '  [NOTE] Native mods are currently disabled in your launcher settings. Enable Native Mods in the launcher Mods tab.'
    }
} elseif (Test-Path -LiteralPath $srcLoader) {
    $loaderDir = $target
    if (Test-Path -LiteralPath (Join-Path $target 'bin\larp.exe')) {
        $loaderDir = Join-Path $target 'bin'
    } elseif (Test-Path -LiteralPath (Join-Path $target 'runtime\bin\larp.exe')) {
        $loaderDir = Join-Path $target 'runtime\bin'
    }
    $existingProxies = @('xinput1_4.dll', 'xinput1_4.dll.disabled', 'xinput1_4.dll.off') | Where-Object {
        Test-Path -LiteralPath (Join-Path $loaderDir $_)
    }
    if ($existingProxies.Count -eq 0) {
        Copy-Item -LiteralPath $srcLoader -Destination (Join-Path $loaderDir 'xinput1_4.dll') -Force
        Write-Host ('  [OK] Installed optional ViceHook loader to ' + (Join-Path $loaderDir 'xinput1_4.dll'))
    } else {
        Write-Host '  [OK] Kept existing xinput1_4.dll proxy'
    }
}

exit 0
