# Builds everything and leaves "RoninDesk Setup.exe" next to this file.
$ErrorActionPreference = 'Stop'; Set-Location $PSScriptRoot
foreach ($tool in 'cargo', 'blood') { if (!(Get-Command $tool -ErrorAction SilentlyContinue)) { throw "$tool is not on PATH" } }
if (!$env:BLOOD_CC) { $env:BLOOD_CC = (Get-Command clang).Source }

# 1. The network part. A short build folder, because long paths stop the linker.
$env:CARGO_TARGET_DIR = Join-Path $env:TEMP 'rdb'
Push-Location remote\link; cargo build --release --locked -j 4; $bad = $LASTEXITCODE; Pop-Location
if ($bad) { throw 'the network part did not build' }
New-Item -ItemType Directory -Force remote\app\vendor\lib | Out-Null
Copy-Item "$env:CARGO_TARGET_DIR\release\remote_link.lib" remote\app\vendor\lib\ -Force

# 2. The app.
Push-Location remote\app; blood build remote.main.main -o ronindesk.exe; $bad = $LASTEXITCODE; Pop-Location
if ($bad) { throw 'the app did not build' }

# 3. The setup file, with the app inside.
& .\remote\setup\build.ps1
'Done: RoninDesk Setup.exe'
