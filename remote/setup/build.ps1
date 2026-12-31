# Packs ..\app\ronindesk.exe into one setup file. -Trial makes the harmless copy used for testing.
param([string]$Out = "$PSScriptRoot\..\..\RoninDesk Setup.exe", [switch]$Trial)
$ErrorActionPreference = 'Stop'; Set-Location $PSScriptRoot
$rc = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\rc.exe' | Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1 -ExpandProperty FullName
if (!$rc) { throw 'rc.exe not found: install the Windows SDK' }
$cc = if ($env:BLOOD_CC) { $env:BLOOD_CC } else { (Get-Command clang).Source }
$res = Join-Path $env:TEMP 'remote-setup.res'; $d = @(); if ($Trial) { $d = @('-DTRIAL') }
$r = @('/nologo'); if ($Trial) { $r += '/dTRIAL' }
& $rc @r /fo $res setup.rc; if ($LASTEXITCODE) { throw 'resources failed' }
& $cc -std=c11 -O2 -Wall -Wextra -D_CRT_SECURE_NO_WARNINGS -DUNICODE -D_UNICODE @d setup.c $res -o $Out '-Wl,/SUBSYSTEM:WINDOWS,/MANIFEST:NO' -luser32 -lgdi32 -lshell32 -lole32 -luuid -ladvapi32 -lcomctl32; if ($LASTEXITCODE) { throw 'build failed' }
Remove-Item $res
