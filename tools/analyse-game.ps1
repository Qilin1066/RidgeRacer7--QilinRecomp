# Builds the qilin tool and runs the first analysis on your copy of the game.
#
#   powershell -ExecutionPolicy Bypass -File tools\analyse-game.ps1 [-Game <path>] [-ChooseGame] [-Pull]
#
# On Windows, "Analyse game.bat" in the project's folder runs it for you:
# double-click it. It needs Visual Studio 2022 17.10 or newer (with "Desktop
# development with C++") and finds its CMake and Git itself, from any window.
# -Game is your copy: the disc's folder (the one holding PS3_GAME), or
# EBOOT.BIN or EBOOT.elf in its USRDIR. With no -Game it uses the one it used
# last (build\game-path.txt), else asks with a folder picker. Everything it
# writes goes to analysis-out\ (never committed): the disc's description,
# what the headers of the sound banks and films say, what EBOOT.BIN's header
# leaves plain, and, once the decrypted program (EBOOT.elf) is beside
# EBOOT.BIN, the program's summary, its imports and its code's profile.
#
# Keep this file ASCII-only and Windows PowerShell 5.1-compatible.
param(
    [string]$Game = "",
    [switch]$ChooseGame,
    [switch]$Pull
)
$ErrorActionPreference = "Stop"
# qilin writes UTF-8: read as the OEM code page, the Japanese disc's title and any path with accents came out garbled.
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding $false
trap {   # any failure: say what in one red line, and end with an error code
    Write-Host ""
    Write-Host "Stopped: $_" -ForegroundColor Red
    exit 1
}
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build"
$out = Join-Path $root "analysis-out"
$gameFile = Join-Path $build "game-path.txt"
$onWindows = ($PSVersionTable.PSEdition -eq "Desktop") -or $IsWindows   # Windows PowerShell 5.1 has no $IsWindows

function Invoke-Step([string]$what, [string]$exe, [string[]]$arguments) {
    Write-Host "== $what" -ForegroundColor Cyan
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE)" }
}

# qilin's output to a file and to the screen. Its messages (stderr) stay on the screen.
# -Warn: an exit code of 1 is said, not stopped at (shaders: 1 when a program is refused, and the steps after it still run).
function Save-Output([string]$what, [string]$exe, [string[]]$arguments, [string]$file, [switch]$Show, [switch]$Warn) {
    Write-Host "== $what" -ForegroundColor Cyan
    $lines = & $exe @arguments
    $code = $LASTEXITCODE
    # (Written even when empty: a step that printed nothing left the last run's file there, looking current.)
    if ($lines) { Set-Content -LiteralPath $file -Value $lines -Encoding UTF8 } else { Set-Content -LiteralPath $file -Value @() -Encoding UTF8 }
    if ($Show -and $lines) { $lines | ForEach-Object { Write-Host $_ } }
    if ($Warn -and $code -eq 1) { Write-Host "$what said some of it can't be done yet (exit code 1): $file has the details" -ForegroundColor Yellow; return }
    if ($code -ne 0) { throw "$what stopped (exit code $code): the message above says why" }
}

# CMake and Git: on the PATH, else the ones Visual Studio installs, else the usual places.
function Add-Tool([string]$name, [string[]]$folders) {
    if (Get-Command $name -ErrorAction SilentlyContinue) { return $true }
    foreach ($f in $folders) {
        if ($f -and (Test-Path (Join-Path $f "$name.exe"))) {
            $env:PATH = "$f;$env:PATH"
            return $true
        }
    }
    return $false
}
if ($onWindows) {
    $vs = ""
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    # Visual Studio 2022 with its C++ tools, as the generator below names: -latest alone could find a newer release
    # (or one without C++), and the configuration then failed with CMake's own message instead of the one below.
    if (Test-Path $vswhere) { $vs = & $vswhere -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1 }
    $ide = if ($vs) { Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft" } else { "" }
    $haveCmake = Add-Tool "cmake" @($(if ($ide) { Join-Path $ide "CMake\CMake\bin" }), (Join-Path $env:ProgramFiles "CMake\bin"))
    $haveGit = Add-Tool "git" @((Join-Path $env:ProgramFiles "Git\cmd"), $(if ($ide) { Join-Path $ide "TeamFoundation\Team Explorer\Git\cmd" }))
    if (-not $vs) { throw "Visual Studio 2022 wasn't found. Install it (the free Community edition) with 'Desktop development with C++'." }
    if (-not $haveCmake) { throw "CMake wasn't found. In the Visual Studio Installer, add 'C++ CMake tools for Windows'." }
    if ($Pull -and -not $haveGit) { throw "Git wasn't found. Install Git for Windows (git-scm.com), or add 'Git for Windows' in the Visual Studio Installer." }
} elseif (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake isn't installed."
}

if ($Pull) {
    Write-Host "== Getting the latest code" -ForegroundColor Cyan
    & git -C $root pull --ff-only
    if ($LASTEXITCODE -ne 0) { throw "git pull failed (exit code $LASTEXITCODE). If you changed files in the project folder, that's why." }
}

# Your copy of the game: the one used last, else ask. (Paths are taken literally, -LiteralPath: a disc's folder is often
# named with its product code in brackets, "Ridge Racer 7 [BLUS30001]", which -Path reads as a wildcard that matches
# nothing, so the copy was asked for again on every run.)
if (-not $Game -and -not $ChooseGame -and (Test-Path -LiteralPath $gameFile -PathType Leaf)) { $Game = ([string](Get-Content -LiteralPath $gameFile -Raw)).Trim() }
if (-not $Game -or -not (Test-Path -LiteralPath $Game)) {
    if ($Game) { Write-Host "$Game isn't there any more: choose your copy again." -ForegroundColor Yellow }
    if (-not $onWindows) { throw "give your copy of the game with -Game <path>" }
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
    $dialog.Description = "Choose your copy of Ridge Racer 7: the disc's folder, the one holding PS3_GAME"
    $dialog.ShowNewFolderButton = $false
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { throw "no game chosen" }
    $Game = $dialog.SelectedPath
}

$configure = @("-S", $root, "-B", $build)
if ($onWindows -and -not (Test-Path -LiteralPath (Join-Path $build "CMakeCache.txt"))) { $configure += @("-G", "Visual Studio 17 2022", "-A", "x64") }
if (-not $onWindows) { $configure += "-DCMAKE_BUILD_TYPE=Release" }
Invoke-Step "Configuring" "cmake" $configure
Set-Content -LiteralPath $gameFile -Value $Game -Encoding UTF8
Invoke-Step "Building the qilin tool" "cmake" @("--build", $build, "--config", "Release", "--target", "qilin", "--parallel")
$exe = if ($onWindows) { ".exe" } else { "" }
$qilin = @((Join-Path $build "Release/qilin$exe"), (Join-Path $build "qilin$exe")) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $qilin) { throw "built, but qilin$exe isn't where it should be" }

New-Item -ItemType Directory -Force -Path $out | Out-Null
Save-Output "The disc's description" $qilin @("sfo", $Game) (Join-Path $out "sfo.txt") -Show
Save-Output "The game's files" $qilin @("data", $Game) (Join-Path $out "data.txt") -Show
# With only EBOOT.BIN this prints what its header leaves plain, then stops and
# says how to make the decrypted program.
Save-Output "The program" $qilin @("info", $Game, "--json", (Join-Path $out "info.json")) (Join-Path $out "info.txt") -Show
Save-Output "Its imports" $qilin @("imports", $Game) (Join-Path $out "imports.txt")
Save-Output "Its exports" $qilin @("exports", $Game) (Join-Path $out "exports.txt")
Save-Output "Its SPU programs" $qilin @("spu", $Game) (Join-Path $out "spu.txt") -Show
Save-Output "Its shaders" $qilin @("shaders", $Game) (Join-Path $out "shaders.txt") -Warn
Save-Output "The archive's directory" $qilin @("archive", $Game, "--files") (Join-Path $out "archive.txt")
Save-Output "Its control flow" $qilin @("cfg", $Game) (Join-Path $out "cfg.txt")
Save-Output "Its SPU programs' control flow" $qilin @("spu-cfg", $Game) (Join-Path $out "spu-cfg.txt")
Save-Output "Its SPU programs' profile" $qilin @("spu-profile", $Game) (Join-Path $out "spu-profile.txt")
Save-Output "What the lifter covers" $qilin @("lift", $Game) (Join-Path $out "lift.txt")
Save-Output "Its code's profile" $qilin @("profile", $Game) (Join-Path $out "profile.txt")

Write-Host ""
Write-Host "Done. The results are in $out" -ForegroundColor Green
Write-Host "They are derived from the game: keep them on this PC (the folder is never committed)."
