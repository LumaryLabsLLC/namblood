# Builds NAM Blood for Windows x64: the engine library (vendor\lib\namb.lib), the app
# (build\namblood.exe), the VST3 and CLAP plugins (build\plugin\plugins) and a portable folder and
# zip with all of them (build\release).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 [-ClientId t3k_pub_...] [-Version 0.1.0]
#     -LibOnly      stops after the engine library
#     -PluginOnly   builds only the plugins
#     -Test         builds the plugins, then runs their tests, Steinberg's validator and blood test
#
# The plugins need the SDKs `make plugin-deps` fetches, in third_party.
#
# Needs Visual Studio Build Tools 2022 (C++ desktop workload, a Windows SDK and its
# "C++ Clang tools" component) and Blood (blood.exe on PATH). Run from the repository.
param(
  [string]$ClientId = "",
  [string]$Version = "",
  [switch]$LibOnly,
  [switch]$PluginOnly,
  [switch]$Test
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

New-Item -ItemType Directory -Force 'vendor/lib', 'build' | Out-Null

# Compiles C and C++ files into $dir, as many at once as there are processors, and returns their
# objects. One newer than its source and every header of the project is kept. $extra: more flags for a
# source by a pattern of its name.
$headers = Get-ChildItem 'native', 'plugin' -Filter *.h | Sort-Object LastWriteTime | Select-Object -Last 1
function Build-Objects([string]$dir, $sources, $flags, $extra = @{}) {
  New-Item -ItemType Directory -Force $dir | Out-Null
  $jobs = @(); $objs = @()
  foreach ($src in $sources) {
    $rel = (Resolve-Path -Relative $src) -replace '^[.\\/]+', '' -replace '[\\/]', '_'
    $o = "$dir/$rel.o"
    $objs += $o
    $own = $rel -notmatch '^third_party'
    if ((Test-Path $o) -and ((Get-Item $o).LastWriteTime -gt (Get-Item $src).LastWriteTime) -and
        (-not $own -or (Get-Item $o).LastWriteTime -gt $headers.LastWriteTime) -and ($src -notmatch 't3k\.cpp$')) { continue }
    $c = $src -match '\.c$'
    $list = $flags | Where-Object { -not ($c -and $_ -like '-std=c++*') }
    if ($c) { $list += '-std=c11' }
    foreach ($k in $extra.Keys) { if ($src -match $k) { $list += $extra[$k] } }
    $list += @('-c', "`"$src`"", '-o', "`"$o`"")
    $p = Start-Process -FilePath "$llvm\$(if ($c) { 'clang.exe' } else { 'clang++.exe' })" -ArgumentList $list -NoNewWindow -PassThru -RedirectStandardError "$o.log"
    $null = $p.Handle # keeps the exit code readable once it has exited
    $jobs += [pscustomobject]@{ P = $p; O = $o }
    while (($jobs | Where-Object { -not $_.P.HasExited }).Count -ge [Environment]::ProcessorCount) { Start-Sleep -Milliseconds 50 }
  }
  $jobs | ForEach-Object { $_.P.WaitForExit() }
  $failed = @($jobs | Where-Object { $_.P.ExitCode -ne 0 })
  foreach ($f in $failed) {
    Get-Content "$($f.O).log" | Select-String -Pattern 'error' | Select-Object -First 5 | Out-Host
    Remove-Item $f.O -ErrorAction SilentlyContinue
  }
  if ($failed) { throw "$($failed.Count) file(s) did not compile (see $dir/*.log)" }
  return $objs
}

# The plugins: the effect and the synth, as VST3 and CLAP. The C++ runtime is inside them, so they
# load on a PC without Visual C++'s; the engine is compiled for that a second time, and without the
# TONE3000 client and the updater, which only the app has. The lists follow plugin/CMakeLists.txt
# and clap-wrapper's cmake/wrap_vst3.cmake.
$plugflags = ($cxxflags | Where-Object { $_ -ne '-fms-runtime-lib=dll' }) + @('-fms-runtime-lib=static', '-Ithird_party/clap/include', '-Ithird_party/clap-wrapper/include')
$vst = 'third_party/vst3sdk'
$wrap = 'third_party/clap-wrapper'
$sdkflags = @('-std=c++20', '-O2', '-DNDEBUG', '-DRELEASE=1', '-march=x86-64-v3', '-fms-runtime-lib=static', '-fno-char8_t', '-D_CRT_SECURE_NO_WARNINGS', '-DNOMINMAX',
  '-DUNICODE', '-D_UNICODE', "-I$vst", "-I$vst/public.sdk", "-I$vst/pluginterfaces", '-w')
$plugout = 'build/plugin/plugins'
$systemlibs = @('ws2_32', 'user32', 'gdi32', 'gdiplus', 'ole32', 'oleaut32', 'shell32', 'shlwapi', 'comdlg32', 'winmm', 'advapi32', 'uuid') | ForEach-Object { "-l$_" }

function Link-Objects([string]$out, $objs, $more = @()) {
  New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
  $rsp = "build/obj-win-plugin/$(Split-Path -Leaf $out).rsp"
  ($objs + $more | ForEach-Object { "`"$($_ -replace '\\', '/')`"" }) -join "`n" | Set-Content -Encoding ascii $rsp
  & "$llvm\clang++.exe" -fuse-ld=lld -fms-runtime-lib=static "@$rsp" $systemlibs -o $out
  if ($LASTEXITCODE -ne 0) { throw "linking $out failed" }
}

function Build-Plugin {
  foreach ($d in 'clap/include', 'clap-wrapper/src', 'vst3sdk/pluginterfaces') { if (-not (Test-Path "third_party/$d")) { throw "third_party/$d is missing: fetch the plugin SDKs first (make plugin-deps)" } }
  $engine = @(Get-ChildItem "$nam/NAM" -Recurse -Filter *.cpp | ForEach-Object { $_.FullName }) + @('native/namb_engine.cpp', 'native/namb_link.cpp', 'native/miniaudio_impl.c')
  $script:engineobjs = Build-Objects 'build/obj-win-plugin/engine' $engine $plugflags
  $impl = Build-Objects 'build/obj-win-plugin/plugin' @('plugin/nam_blood_clap.cpp', 'plugin/plugin_gui.cpp', 'plugin/plugin_gui_win.cpp', 'plugin/nam_blood_entry.cpp') $plugflags
  $sdk = @(Get-ChildItem "$vst/base/source/*.cpp", "$vst/base/thread/source/*.cpp", "$vst/public.sdk/source/common/*.cpp", "$vst/pluginterfaces/base/*.cpp" | Where-Object { $_.Name -notmatch '_linux' } | ForEach-Object { $_.FullName })
  $sdk += @('main/dllmain', 'main/pluginfactory', 'main/moduleinit', 'vst/vstinitiids', 'vst/vstnoteexpressiontypes', 'vst/vstsinglecomponenteffect', 'vst/vstaudioeffect', 'vst/vstcomponent',
    'vst/vstcomponentbase', 'vst/vstbus', 'vst/vstparameters', 'vst/utility/stringconvert') | ForEach-Object { "$vst/public.sdk/source/$_.cpp" }
  $script:sdkobjs = Build-Objects 'build/obj-win-plugin/sdk' $sdk $sdkflags
  $wrapper = @('clap_proxy', 'detail/shared/sha1', 'detail/shared/util', 'detail/clap/fsutil', 'detail/clap/preset_discovery', 'detail/os/windows', 'wrapasvst3', 'wrapasvst3_entry', 'wrapasvst3_export_entry',
    'detail/vst3/parameter', 'detail/vst3/plugview', 'detail/vst3/process', 'detail/vst3/categories', 'detail/vst3/channelmap') | ForEach-Object { "$wrap/src/$_.cpp" }
  $wrapflags = ($sdkflags | Where-Object { $_ -notmatch 'UNICODE' }) + @('-DWIN=1', '-DCLAP_WRAPPER_VERSION=\"0.18.0\"', '-DCLAP_WRAPPER_BUILD_FOR_VST3=1', '-DCLAP_SUPPORTS_ALL_NOTE_EXPRESSIONS=0',
    '-Ithird_party/clap/include', "-I$wrap/include", "-I$wrap/src", "-I$wrap/libs/fmt", "-I$wrap/libs/psl")
  $wrapobjs = Build-Objects 'build/obj-win-plugin/wrapper' $wrapper $wrapflags

  # A CLAP is one file: it goes in a folder of its own, with its sounds beside it.
  $clap = "$plugout/CLAP/NAM Blood"; $vst3 = "$plugout/NAM Blood.vst3/Contents"
  Link-Objects "$clap/NAM Blood.clap" ($impl + $script:engineobjs) @('-shared')
  Link-Objects "$vst3/x86_64-win/NAM Blood.vst3" ($impl + $wrapobjs + $script:sdkobjs + $script:engineobjs) @('-shared')
  Get-ChildItem $plugout -Recurse -Include *.lib, *.exp, *.pdb | Remove-Item
  New-Item -ItemType Directory -Force "$vst3/Resources" | Out-Null
  foreach ($to in $clap, "$vst3/Resources") {
    foreach ($a in 'drums', 'riffs') {
      Remove-Item -Recurse -Force "$to/$a" -ErrorAction SilentlyContinue
      Copy-Item -Recurse "assets/$a" "$to/$a"
    }
    Copy-Item plugin/resources/NAMBlood-icon.png $to
  }
  "built $plugout"
}

# The plugins' tests, the synth's, and Steinberg's validator and editorhost (a small host that shows
# a plugin's window), all from build\plugin\test.
function Build-Tests {
  $out = 'build/plugin/test'
  foreach ($t in 'plugin/test_host.cpp', 'plugin/link_test.cpp', 'native/synth_test.cpp', 'native/synth_rig_test.cpp') {
    $o = Build-Objects 'build/obj-win-plugin/test' @($t) $plugflags
    $with = if ($t -match 'link_test|rig_test') { $script:engineobjs } else { @() }
    Link-Objects "$out/$([IO.Path]::GetFileNameWithoutExtension($t)).exe" (@($o) + $with)
  }
  $toolflags = $sdkflags | Where-Object { $_ -ne '-fno-char8_t' } # (the SDK's host side uses std::u8string)
  $pub = "$vst/public.sdk/source"; $samples = "$vst/public.sdk/samples/vst-hosting"
  # The tools, not a plugin: no DllMain, no factory.
  $base = $script:sdkobjs | Where-Object { $_ -notmatch 'main_(dllmain|pluginfactory)' }
  $hosting = @(Get-ChildItem "$pub/vst/hosting/*.cpp" | Where-Object { $_.Name -notmatch '_linux' } | ForEach-Object { $_.FullName }) + @("$pub/vst/moduleinfo/moduleinfoparser.cpp", "$pub/vst/utility/testing.cpp", "$pub/vst/vstpresetfile.cpp")
  $hostobjs = Build-Objects 'build/obj-win-plugin/hosting' $hosting $toolflags
  $validator = @(Get-ChildItem "$pub/vst/testsuite" -Recurse -Filter *.cpp | ForEach-Object { $_.FullName }) + @(Get-ChildItem "$pub/vst/hosting/test/*.cpp" | ForEach-Object { $_.FullName }) + @(Get-ChildItem "$samples/validator/source/*.cpp" | ForEach-Object { $_.FullName })
  Link-Objects "$out/validator.exe" ((Build-Objects 'build/obj-win-plugin/validator' $validator $toolflags) + $hostobjs + $base)
  $editor = @(Get-ChildItem "$samples/editorhost/source/*.cpp", "$samples/editorhost/source/platform/win32/*.cpp" | ForEach-Object { $_.FullName })
  Link-Objects "$out/editorhost.exe" ((Build-Objects 'build/obj-win-plugin/editorhost' $editor $toolflags) + $hostobjs + ($base | Where-Object { $_ -notmatch 'main_moduleinit' })) @('-Wl,/subsystem:windows')
}

# The app's own tests. They need the engine library, which a whole build makes, and Blood.
function Run-BloodTests {
  if (-not (Get-Command blood -ErrorAction SilentlyContinue)) { 'blood test: skipped, no blood in PATH'; return }
  if (-not (Test-Path vendor/lib/namb.lib)) { 'blood test: skipped, no vendor\lib\namb.lib (run a whole build first)'; return }
  # The test binary has no sounds beside it.
  $env:NAMB_DRUMS_DIR = "$root\assets\drums"; $env:NAMB_RIFFS_DIR = "$root\assets\riffs"
  & blood test --engine native
  if ($LASTEXITCODE -ne 0) { throw 'blood test failed' }
}

function Run-Tests {
  $out = 'build/plugin/test'
  $nam1 = (Resolve-Path "$nam/example_models/wavenet.nam").Path
  $own = "$root\build\plugin\test\home"
  Remove-Item -Recurse -Force $own -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force $own | Out-Null
  $runs = @(
    @{ N = 'test_host'; A = @("`"$root\$($plugout -replace '/', '\')\CLAP\NAM Blood\NAM Blood.clap`"", "`"$nam1`"") },
    @{ N = 'link_test'; A = @("`"$nam1`"") },
    @{ N = 'validator'; A = @("`"$root\$($plugout -replace '/', '\')\NAM Blood.vst3`"") },
    @{ N = 'synth_test'; A = @('-') },
    @{ N = 'synth_rig_test'; A = @('-') })
  # The rig test keeps its files where these point. (The other two make a home of their own.)
  foreach ($v in 'HOME', 'USERPROFILE', 'APPDATA', 'LOCALAPPDATA') { Set-Item "env:$v" $own }
  # The engine's own tests have no sounds beside them; a plugin finds its own first.
  $env:NAMB_DRUMS_DIR = "$root\assets\drums"; $env:NAMB_RIFFS_DIR = "$root\assets\riffs"
  $jobs = foreach ($r in $runs) {
    $p = Start-Process -FilePath "$out/$($r.N).exe" -ArgumentList $r.A -NoNewWindow -PassThru -RedirectStandardOutput "$out/$($r.N).txt" -RedirectStandardError "$out/$($r.N).err"
    $null = $p.Handle
    [pscustomobject]@{ N = $r.N; P = $p }
  }
  $bad = 0
  foreach ($j in $jobs) {
    if (-not $j.P.WaitForExit(180000)) { $j.P.Kill(); "$($j.N): stopped after three minutes"; $bad++; continue }
    if ($j.P.ExitCode -ne 0) { $bad++; Get-Content "$out/$($j.N).txt" | Select-String -Pattern 'FAIL|Failed' | Select-Object -First 20 }
    "$($j.N): $(if ($j.P.ExitCode -eq 0) { 'passed' } else { "failed ($($j.P.ExitCode))" }), $(Get-Content "$out/$($j.N).txt" | Where-Object { $_ -match 'passed|failed' } | Select-Object -Last 1)"
  }
  if ($bad) { throw "$bad of the plugins' tests failed" }
}

if ($PluginOnly -or $Test) {
  Build-Plugin
  if ($Test) { Build-Tests; Run-BloodTests; Run-Tests }
  return
}

$extra = @{}
if ($ClientId) { $extra['t3k\.cpp$'] = '-DT3K_DEFAULT_CLIENT_ID=\"' + $ClientId + '\"' }
$objs = Build-Objects $obj ($sources + 'native/miniaudio_impl.c') $cxxflags $extra

& "$llvm\llvm-lib.exe" /OUT:vendor/lib/namb.lib $objs
if ($LASTEXITCODE -ne 0) { throw "llvm-lib failed" }
"built vendor/lib/namb.lib"
if ($LibOnly) { return }

& blood build namblood.main -o build/namblood.exe
if ($LASTEXITCODE -ne 0) { throw "blood build failed" }
Build-Plugin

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
# The plugins, and what puts them where DAWs look.
New-Item -ItemType Directory -Force "$out/Plugins" | Out-Null
Copy-Item -Recurse "$plugout/*" "$out/Plugins"
Copy-Item tools/windows/install-plugins.cmd "$out/Install plugins.cmd"
Compress-Archive -Path $out -DestinationPath "build/release/$name.zip" -Force
"built build/release/$name.zip"
