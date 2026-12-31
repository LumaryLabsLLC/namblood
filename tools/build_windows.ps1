# Builds NAM Blood for Windows x64: the engine library (vendor\lib\namb.lib), the app
# (build\namblood.exe) and a portable folder and zip (build\release).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 [-ClientId t3k_pub_...] [-Version 0.1.0]
#
# Needs Visual Studio Build Tools 2022 (C++ desktop workload, a Windows SDK and its
# "C++ Clang tools" component) and Blood (blood.exe on PATH). Run from the repository.
param(
  [string]$ClientId = "",
  [string]$Version = "",
  [switch]$LibOnly
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Set-Location (Split-Path -Parent $PSScriptRoot)
$root = (Get-Location).Path

if ($ClientId -like 't3k_cs_*') { throw "That is a secret key: use a publishable t3k_pub_ key." }

# The x64 build environment, from Visual Studio's own script.
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
if (-not $vs) { throw "Visual Studio Build Tools not found" }
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
  if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] }
}
$llvm = "$vs\VC\Tools\Llvm\x64\bin"
if (-not (Test-Path "$llvm\clang++.exe")) { throw "Clang not found: add Visual Studio's C++ Clang tools" }
$env:PATH = "$llvm;$env:PATH"
if (-not $env:BLOOD_CC) { $env:BLOOD_CC = "$llvm\clang.exe" }

$nam = "third_party/NeuralAmpModelerCore"
$obj = "build/obj-win"
$cxxflags = @(
  '-std=c++20', '-O3', '-DNDEBUG', '-fno-math-errno', '-march=x86-64-v3', '-fms-runtime-lib=dll',
  '-DNAM_ENABLE_A2_FAST', '-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN', '-D_CRT_SECURE_NO_WARNINGS', '-D_USE_MATH_DEFINES',
  "-isystem$nam/Dependencies/eigen", "-I$nam/Dependencies/nlohmann", "-I$nam", '-Inative',
  '-Wno-deprecated-declarations', '-Wno-unused-command-line-argument'
)

$sources = @()
$sources += Get-ChildItem "$nam/NAM" -Recurse -Filter *.cpp | ForEach-Object { $_.FullName }
$sources += @('native/namb_engine.cpp', 'native/namb_dialog.cpp', 'native/namb_update.cpp', 'native/namb_link.cpp', 'native/t3k.cpp', 'native/t3k_plat_win.cpp')

New-Item -ItemType Directory -Force $obj, 'vendor/lib', 'build' | Out-Null
$jobs = @()
$objs = @()
foreach ($src in $sources) {
  $rel = (Resolve-Path -Relative $src) -replace '^[.\\/]+', '' -replace '[\\/]', '_'
  $o = "$obj/$rel.o"
  $objs += $o
  if ((Test-Path $o) -and ((Get-Item $o).LastWriteTime -gt (Get-Item $src).LastWriteTime) -and ($src -notmatch 't3k\.cpp$')) { continue }
  $args = $cxxflags + @('-c', $src, '-o', $o)
  if ($src -match 't3k\.cpp$' -and $ClientId) { $args += '-DT3K_DEFAULT_CLIENT_ID=\"' + $ClientId + '\"' }
  $p = Start-Process -FilePath "$llvm\clang++.exe" -ArgumentList $args -NoNewWindow -PassThru -RedirectStandardError "$o.log"
  $null = $p.Handle # keeps the exit code readable once it has exited
  $jobs += $p
  while (($jobs | Where-Object { -not $_.HasExited }).Count -ge [Environment]::ProcessorCount) { Start-Sleep -Milliseconds 200 }
}
# The miniaudio implementation is C.
$ma = "$obj/miniaudio_impl.o"
$objs += $ma
if (-not (Test-Path $ma)) {
  $p = Start-Process -FilePath "$llvm\clang.exe" -ArgumentList @('-std=c11', '-O3', '-DNDEBUG', '-march=x86-64-v3', '-fms-runtime-lib=dll', '-Inative', '-c', 'native/miniaudio_impl.c', '-o', $ma) -NoNewWindow -PassThru -RedirectStandardError "$ma.log"
  $null = $p.Handle
  $jobs += $p
}
$jobs | ForEach-Object { $_.WaitForExit() }
$failed = $jobs | Where-Object { $_.ExitCode -ne 0 }
Get-ChildItem "$obj/*.log" | Where-Object { $_.Length -gt 0 } | ForEach-Object { Get-Content $_ | Select-String -Pattern 'error' | Select-Object -First 20 }
if ($failed) { throw "$($failed.Count) file(s) did not compile (see $obj/*.log)" }

& "$llvm\llvm-lib.exe" /OUT:vendor/lib/namb.lib $objs
if ($LASTEXITCODE -ne 0) { throw "llvm-lib failed" }
"built vendor/lib/namb.lib"
if ($LibOnly) { return }

& blood build namblood.main -o build/namblood.exe
if ($LASTEXITCODE -ne 0) { throw "blood build failed" }

# Puts an .ico file into an .exe as its icon (what Explorer and the taskbar show): the icon images
# as RT_ICON resources and their directory as RT_GROUP_ICON 1, through the Win32 resource API.
function Set-ExeIcon([string]$exe, [string]$ico) {
  if (-not ('NambIcon' -as [type])) {
    Add-Type -TypeDefinition @"
using System; using System.IO; using System.Runtime.InteropServices;
public static class NambIcon {
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern IntPtr BeginUpdateResource(string f, bool del);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, uint size);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool EndUpdateResource(IntPtr h, bool discard);
  public static void Set(string exe, string ico) {
    byte[] b = File.ReadAllBytes(ico);
    int n = BitConverter.ToUInt16(b, 4);
    IntPtr h = BeginUpdateResource(exe, false);
    if (h == IntPtr.Zero) throw new Exception("BeginUpdateResource " + Marshal.GetLastWin32Error());
    var grp = new MemoryStream(); var w = new BinaryWriter(grp);
    w.Write((ushort)0); w.Write((ushort)1); w.Write((ushort)n);
    for (int i = 0; i < n; i++) {
      int e = 6 + 16 * i;
      int size = BitConverter.ToInt32(b, e + 8), off = BitConverter.ToInt32(b, e + 12);
      byte[] img = new byte[size]; Array.Copy(b, off, img, 0, size);
      if (!UpdateResource(h, (IntPtr)3, (IntPtr)(i + 1), 0, img, (uint)size)) throw new Exception("RT_ICON " + Marshal.GetLastWin32Error());
      w.Write(b, e, 12); w.Write((ushort)(i + 1));
    }
    byte[] g = grp.ToArray();
    if (!UpdateResource(h, (IntPtr)14, (IntPtr)1, 0, g, (uint)g.Length)) throw new Exception("RT_GROUP_ICON " + Marshal.GetLastWin32Error());
    if (!EndUpdateResource(h, false)) throw new Exception("EndUpdateResource " + Marshal.GetLastWin32Error());
  }
}
"@
  }
  [NambIcon]::Set((Resolve-Path $exe).Path, (Resolve-Path $ico).Path)
}

# The portable folder: the app, its drum kit and icon, and the C++ runtime it needs.
if (-not $Version) { $Version = (Select-String -Path package.blood -Pattern 'version: "([^"]+)"').Matches[0].Groups[1].Value }
$name = "NAM-Blood-$Version-Windows-x64"
$out = "build/release/$name"
Remove-Item -Recurse -Force "build/release" -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item build/namblood.exe "$out/NAM Blood.exe"
Set-ExeIcon "$out/NAM Blood.exe" icon/NAM-Blood-icon.ico
Copy-Item -Recurse assets/drums "$out/drums"
Copy-Item -Recurse assets/riffs "$out/riffs"
Copy-Item icon/NAM-Blood-icon.png "$out/NAMBlood-icon.png"
$redist = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC143.CRT" -Directory | Sort-Object FullName | Select-Object -Last 1
if ($redist) { Copy-Item "$($redist.FullName)\*.dll" $out }
Compress-Archive -Path $out -DestinationPath "build/release/$name.zip" -Force
"built build/release/$name.zip"
