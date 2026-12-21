#
# Build every plugin under this directory on Windows, from Command Prompt or
# PowerShell -- no bash. This is the Windows counterpart of build.sh (macOS and
# Linux). Run it through build.bat, which takes care of the execution policy,
# or directly:  powershell -ExecutionPolicy Bypass -File build.ps1
#
# Discovery rule (per subdirectory, in order of preference):
#   1. <plugin>\build.ps1       -- run with the forwarded flags.
#   2. <plugin>\CMakeLists.txt  -- configured and built directly with cmake.
# Directories with neither are skipped silently (include\, src\, the Python
# plugins and services, ...).
#
# A plugin with a vcpkg.json beside its CMakeLists.txt (llm_bridge: libcurl;
# agent_receptacle: libcurl and sqlite3) is configured with the vcpkg
# toolchain and the static triplet, so its .exe needs no DLL. The others need
# the compiler only.
#
# Each plugin is configured in <plugin>\build\windows-<arch>\ and its programs
# are then copied to <plugin>\build\ -- where its installer
# (scripts\install-windows.ps1) and `yagent run` look for a build of your own
# before the prebuilt one in the package's bin\.
#
# Usage (the same flags as build.sh, plus --arch):
#   build.bat                          # build and test every plugin
#   build.bat --clean                  # wipe each plugin's build\ first
#   build.bat --debug                  # the Debug configuration
#   build.bat --release                # the Release configuration (default)
#   build.bat --keep-going             # don't stop on the first failure
#   build.bat --only template          # build only this plugin (repeatable)
#   build.bat --skip llm_bridge        # skip this plugin (repeatable)
#   build.bat --skip-tests             # don't compile or run plugin tests
#   build.bat --list                   # print discovered plugins and exit
#   build.bat --arch x86_64            # x86_64 or arm64 (default: this PC's)
#
# This file is ASCII only: Windows PowerShell 5.1 reads a BOM-less script in
# the ANSI code page.

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$script_dir = $PSScriptRoot

$cfg = 'Release'
$clean_build = $false
$keep_going = $false
$list_only = $false
$run_tests = $true
$win_arch = ''
$only_set = @()
$skip_set = @()

# The CMake options that gate each plugin's tests, set ON or OFF together on
# every configure: they are cached, so an earlier --skip-tests run would
# otherwise keep tests off in that build tree. -Wno-unused-cli silences the
# names a given plugin does not define (the template has no tests at all).
$test_options = @('BUILD_TESTING', 'BRIDGE_BUILD_TESTS', 'RECEPT_BUILD_TESTS', 'YRUN_BUILD_TESTS',
    'AGENT_BUILD_TESTS')

# A build directory longer than this gets a path-length hint when its
# configure fails (see Build-Plugin).
$long_path_warn = 140

function Show-Help {
    @'
Build every plugin under this directory on Windows (Command Prompt or
PowerShell, no bash needed): each subdirectory with its own build.ps1 runs
it, and each with a CMakeLists.txt is configured, built and tested with CMake.

Usage: build.bat [options]

Options:
    --clean           Remove each plugin's build directory before configuring.
    --debug           Build the Debug configuration.
    --release         Build the Release configuration (default).
    --keep-going      Do not stop after the first plugin failure; report all
                      failures and exit non-zero at the end if any failed.
    --only NAME       Only build plugin NAME. Repeatable.
    --skip NAME       Skip plugin NAME. Repeatable.
    --skip-tests      Do not compile or run plugin tests.
    --list            Print the discovered plugin list (with their build
                      strategy) and exit without building.
    --arch ARCH       x86_64 or arm64 (default: this PC's). Either can be
                      built on either kind of Windows PC.
    -h, --help        Show this help.

Each plugin is configured in <plugin>\build\windows-<arch>\ and its programs
are copied to <plugin>\build\, where its installer and `yagent run` find
them before the prebuilt ones in bin\.

It needs Visual Studio's C++ tools (the "Desktop development with C++"
workload brings CMake). llm_bridge and agent_receptacle also need vcpkg, for
libcurl and sqlite3: Visual Studio's "vcpkg package manager" component, or a
clone of https://github.com/microsoft/vcpkg with VCPKG_ROOT set. The first
build of each downloads and compiles them, and the tests download Catch2.

Examples:
    build.bat --clean
    build.bat --debug --only template
    build.bat --keep-going --skip llm_bridge
'@ | Write-Output
}

# ---------------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------------
function Say([string]$msg) {
    Write-Host '[plugins]' -ForegroundColor Blue -NoNewline
    Write-Host " $msg"
}
function Ok([string]$msg) {
    Write-Host '[plugins]' -ForegroundColor Green -NoNewline
    Write-Host " $msg"
}
function Write-Stderr([string]$msg, [string]$color) {
    $old = [Console]::ForegroundColor
    try {
        [Console]::ForegroundColor = $color
        [Console]::Error.Write('[plugins]')
    } finally {
        [Console]::ForegroundColor = $old
    }
    [Console]::Error.WriteLine(" $msg")
}
function Warn([string]$msg) { Write-Stderr $msg 'Yellow' }
function Err([string]$msg) { Write-Stderr $msg 'Red' }

# A failure: the message, then a non-zero exit (or the next plugin, with
# --keep-going).
class BuildFailure : System.Exception {
    BuildFailure([string]$m) : base($m) {}
}
function Die([string]$msg) {
    throw [BuildFailure]::new($msg)
}

# ---------------------------------------------------------------------------
# Arguments
# ---------------------------------------------------------------------------
$i = 0
while ($i -lt $args.Count) {
    $a = [string]$args[$i]
    switch -CaseSensitive ($a) {
        '--clean' { $clean_build = $true }
        '--debug' { $cfg = 'Debug' }
        '--release' { $cfg = 'Release' }
        '--keep-going' { $keep_going = $true }
        '--skip-tests' { $run_tests = $false }
        '--list' { $list_only = $true }
        { $_ -in '--only', '--skip', '--arch' } {
            if ($i + 1 -ge $args.Count) {
                [Console]::Error.WriteLine("missing value for $a"); exit 1
            }
            $i++
            $v = [string]$args[$i]
            if ($a -eq '--only') { $only_set += $v }
            elseif ($a -eq '--skip') { $skip_set += $v }
            else { $win_arch = $v }
        }
        { $_ -in '-h', '--help', '/?' } { Show-Help; exit 0 }
        default {
            [Console]::Error.WriteLine("unknown flag: $a"); exit 1
        }
    }
    $i++
}

# The target architecture is always explicit: named with --arch, or this PC's
# own, from the machine's environment in the registry -- not from this
# process's, which may run emulated (an x64 PowerShell on an arm64 PC reports
# AMD64).
if (-not $win_arch) {
    try {
        $win_arch = (Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' `
                -Name PROCESSOR_ARCHITECTURE).PROCESSOR_ARCHITECTURE
    } catch { $win_arch = '' }
    if (-not $win_arch) { $win_arch = $env:PROCESSOR_ARCHITEW6432 }
    if (-not $win_arch) { $win_arch = $env:PROCESSOR_ARCHITECTURE }
}
switch ($win_arch.ToLowerInvariant()) {
    { $_ -in 'x86_64', 'amd64', 'x64' } { $win_arch = 'x86_64'; $vs_arch = 'x64'; $triplet = 'x64-windows-static' }
    { $_ -in 'arm64', 'aarch64' } { $win_arch = 'arm64'; $vs_arch = 'ARM64'; $triplet = 'arm64-windows-static' }
    default {
        [Console]::Error.WriteLine("unsupported architecture '$win_arch' (use --arch x86_64 or --arch arm64)")
        exit 1
    }
}
$build_subdir = if ($win_arch -eq 'arm64') { 'windows-arm64' } else { 'windows-x64' }

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Retried: an executable that has just run (or been written) can stay locked
# for a moment -- typically by the virus scanner -- and cannot be deleted yet.
function Remove-Tree([string]$path) {
    for ($attempt = 1; Test-Path -LiteralPath $path; $attempt++) {
        try {
            Remove-Item -LiteralPath $path -Recurse -Force
        } catch {
            if ($attempt -ge 10) { throw }
            Start-Sleep -Milliseconds 500
        }
    }
}

# Run a native program with its output on the console; dies on failure.
function Invoke-Checked([string]$what, [string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { Die "$what failed (exit $LASTEXITCODE)" }
}

# Run a native program with stdin closed; returns @{ Code; Output } with
# stdout and stderr merged. (Windows PowerShell turns a redirected native
# stderr into error records, which $ErrorActionPreference = 'Stop' throws on;
# a Process does not.)
function Invoke-Captured([string]$exe, [string[]]$arguments) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.Arguments = ($arguments | ForEach-Object { ConvertTo-ArgString $_ }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $p = [System.Diagnostics.Process]::Start($psi)
    $p.StandardInput.Close()
    $errTask = $p.StandardError.ReadToEndAsync()
    $out = $p.StandardOutput.ReadToEnd()
    $p.WaitForExit()
    $err = $errTask.Result
    $code = $p.ExitCode
    $p.Dispose()
    return @{ Code = $code; Output = ($out + $err) }
}

# One argument, quoted for the Windows command line (CommandLineToArgvW rules).
function ConvertTo-ArgString([string]$s) {
    if ($s -ne '' -and $s -notmatch '[\s"]') { return $s }
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.Append('"')
    $backslashes = 0
    foreach ($c in $s.ToCharArray()) {
        if ($c -eq '\') { $backslashes++; continue }
        if ($c -eq '"') {
            [void]$sb.Append('\' * ($backslashes * 2 + 1)); [void]$sb.Append('"')
        } else {
            [void]$sb.Append('\' * $backslashes); [void]$sb.Append($c)
        }
        $backslashes = 0
    }
    [void]$sb.Append('\' * ($backslashes * 2))
    [void]$sb.Append('"')
    return $sb.ToString()
}

# CMake takes forward slashes in paths everywhere.
function ConvertTo-CMakePath([string]$p) { return ($p -replace '\\', '/') }

# ---------------------------------------------------------------------------
# The tools: cmake/ctest (PATH, else Visual Studio's), and vcpkg (VCPKG_ROOT,
# else Visual Studio's) for the plugins that carry a vcpkg.json.
# ---------------------------------------------------------------------------
$cmake_bin = ''
$ctest_bin = ''
$vs_dir_cache = $null

# Visual Studio's installation directory, or '' -- vswhere has one fixed home,
# whatever the edition.
function Get-VsDir {
    if ($null -ne $script:vs_dir_cache) { return $script:vs_dir_cache }
    $script:vs_dir_cache = ''
    $pf86 = ${env:ProgramFiles(x86)}
    if (-not $pf86) { $pf86 = "$env:SystemDrive\Program Files (x86)" }
    $vswhere = Join-Path $pf86 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $d = & $vswhere -latest -products '*' -property installationPath | Select-Object -First 1
        if ($d) { $script:vs_dir_cache = $d.Trim() }
    }
    return $script:vs_dir_cache
}

function Find-CMake {
    $cmd = Get-Command cmake -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) {
        $script:cmake_bin = $cmd.Source
        $ct = Get-Command ctest -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        $script:ctest_bin = if ($ct) { $ct.Source } else { Join-Path (Split-Path $cmd.Source) 'ctest.exe' }
        return
    }
    $vs_dir = Get-VsDir
    if (-not $vs_dir) {
        Die "cmake is not on PATH and Visual Studio was not found. Install Visual Studio with the 'Desktop development with C++' workload."
    }
    $candidate = Join-Path $vs_dir 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'
    if (-not (Test-Path -LiteralPath (Join-Path $candidate 'cmake.exe'))) {
        Die "Visual Studio at $vs_dir has no CMake; add the 'C++ CMake tools for Windows' component"
    }
    $script:cmake_bin = Join-Path $candidate 'cmake.exe'
    $script:ctest_bin = Join-Path $candidate 'ctest.exe'
}

# The vcpkg toolchain file, or '': $VCPKG_ROOT first, then the copy Visual
# Studio installs with its "vcpkg package manager" component.
function Find-VcpkgToolchain {
    $roots = @()
    if ($env:VCPKG_ROOT) { $roots += $env:VCPKG_ROOT }
    $vs_dir = Get-VsDir
    if ($vs_dir) { $roots += (Join-Path $vs_dir 'VC\vcpkg') }
    foreach ($r in $roots) {
        $f = Join-Path $r 'scripts\buildsystems\vcpkg.cmake'
        if (Test-Path -LiteralPath $f) { return $f }
    }
    return ''
}

# ---------------------------------------------------------------------------
# Discovery: direct subdirectories with a build.ps1 or a CMakeLists.txt.
# ---------------------------------------------------------------------------
$discovered = @()
foreach ($d in Get-ChildItem -LiteralPath $script_dir -Directory | Sort-Object Name) {
    $strategy = ''
    if (Test-Path -LiteralPath (Join-Path $d.FullName 'build.ps1')) {
        $strategy = 'script'
    } elseif (Test-Path -LiteralPath (Join-Path $d.FullName 'CMakeLists.txt')) {
        $strategy = 'cmake'
        if (Test-Path -LiteralPath (Join-Path $d.FullName 'vcpkg.json')) { $strategy = 'cmake + vcpkg' }
    }
    if ($strategy) { $discovered += , @($d.Name, $strategy) }
}

if ($discovered.Count -eq 0) {
    Warn "no plugins discovered (no *\build.ps1 and no *\CMakeLists.txt under $script_dir)"
    exit 0
}

# Typo guard: every --only / --skip name must name a discovered plugin, or a
# typo in --only would silently select nothing.
$names = @($discovered | ForEach-Object { $_[0] })
foreach ($pair in @(@('--only', $only_set), @('--skip', $skip_set))) {
    foreach ($want in $pair[1]) {
        if ($names -notcontains $want) {
            Err "$($pair[0]) ${want}: no such plugin (use --list to see candidates)"
            exit 1
        }
    }
}

$selected = @()
foreach ($p in $discovered) {
    if ($only_set.Count -gt 0 -and $only_set -notcontains $p[0]) { continue }
    if ($skip_set -contains $p[0]) { continue }
    $selected += , $p
}

if ($list_only) {
    Say 'discovered plugins:'
    foreach ($p in $selected) { Write-Output ('    {0,-24}  {1}' -f $p[0], $p[1]) }
    exit 0
}

if ($selected.Count -eq 0) {
    Warn 'no plugins selected after --skip filtering'
    exit 0
}

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------

# Flags for a plugin's own build.ps1.
$forwarded = @()
if ($clean_build) { $forwarded += '--clean' }
$forwarded += "--$($cfg.ToLowerInvariant())"
if (-not $run_tests) { $forwarded += '--skip-tests' }
$forwarded += @('--arch', $win_arch)

function Build-Plugin([string]$name, [string]$strategy) {
    $plugin_dir = Join-Path $script_dir $name
    Say "-> $name  ($strategy)"

    if ($strategy -eq 'script') {
        # Honour the plugin's own build.ps1: it may do more than a bare cmake
        # invocation would. Its own process, like build.sh's subshell.
        Push-Location $plugin_dir
        try {
            & powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File (Join-Path $plugin_dir 'build.ps1') @forwarded
            if ($LASTEXITCODE -ne 0) { Die "$name\build.ps1 failed (exit $LASTEXITCODE)" }
        } finally { Pop-Location }
        return
    }

    $publish_dir = Join-Path $plugin_dir 'build'
    $build_dir = Join-Path $publish_dir $build_subdir
    if ($clean_build) { Remove-Tree $publish_dir }

    $configure = @('-S', (ConvertTo-CMakePath $plugin_dir), '-B', (ConvertTo-CMakePath $build_dir),
        '-A', $vs_arch, '-Wno-unused-cli')
    $state = if ($run_tests) { 'ON' } else { 'OFF' }
    foreach ($o in $test_options) { $configure += "-D$o=$state" }
    if ($strategy -eq 'cmake + vcpkg') {
        $toolchain = Find-VcpkgToolchain
        if (-not $toolchain) {
            Die ("$name needs vcpkg (its vcpkg.json lists libcurl/sqlite3) and none was found. Install " +
                "Visual Studio's 'vcpkg package manager' component, or clone https://github.com/microsoft/vcpkg, " +
                'run its bootstrap-vcpkg.bat and set VCPKG_ROOT.')
        }
        $configure += "-DCMAKE_TOOLCHAIN_FILE=$(ConvertTo-CMakePath $toolchain)"
        $configure += "-DVCPKG_TARGET_TRIPLET=$triplet"
    }
    & $cmake_bin @configure
    if ($LASTEXITCODE -ne 0) {
        # MSBuild and the compiler cannot use a path over 260 characters, even
        # with Windows' long paths on, and CMake's first compiler check builds
        # some 100 characters below the build directory. It then reports only
        # "No CMAKE_CXX_COMPILER could be found".
        $hint = ''
        if ($build_dir.Length -gt $long_path_warn) {
            $hint = " -- the build directory's path is $($build_dir.Length) characters long, and the " +
                'compiler fails on paths over 260: move the package to a shorter folder, e.g. C:\y-agent-sdk'
        }
        Die "$name cmake configure failed (exit $LASTEXITCODE)$hint"
    }
    Invoke-Checked "$name cmake build" $cmake_bin @('--build', $build_dir, '--config', $cfg,
        '--', '-m', '-nologo', '-v:m')

    # Publish the programs (not the test runners) where the installers and
    # `yagent run` look for a local build.
    $out_dir = Join-Path $build_dir $cfg
    $programs = @(Get-ChildItem -LiteralPath $out_dir -File -Filter '*.exe' -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -notlike 'test_*' })
    foreach ($exe in $programs) {
        try {
            Copy-Item -LiteralPath $exe.FullName -Destination (Join-Path $publish_dir $exe.Name) -Force
        } catch {
            Die "could not copy $($exe.Name) to $publish_dir (is it running?): $($_.Exception.Message)"
        }
        Say "  $name\build\$($exe.Name)"
    }

    if (-not $run_tests) {
        Say "  (tests skipped for $name)"
        return
    }
    # ctest says "No tests were found!!!" and fails on a build tree without
    # tests (the template has none): list them first.
    $listed = Invoke-Captured $ctest_bin @('--test-dir', $build_dir, '-C', $cfg, '-N')
    if ($listed.Output -match '(?m)^\s+Test\s+#') {
        Invoke-Checked "$name ctest" $ctest_bin @('--test-dir', $build_dir, '-C', $cfg, '--output-on-failure')
    } else {
        Say "  (no tests registered for $name; skipping ctest)"
    }
}

$failed = @()
$succeeded = @()
try {
    Find-CMake
    $tests_word = if ($run_tests) { 'on' } else { 'off' }
    Say "config=$cfg arch=$win_arch clean=$clean_build keep_going=$keep_going tests=$tests_word plugins=$($selected.Count)"
    Say "cmake: $cmake_bin"

    foreach ($p in $selected) {
        $name = $p[0]
        try {
            Build-Plugin $name $p[1]
            $succeeded += $name
        } catch {
            $msg = if ($_.Exception -is [BuildFailure]) { $_.Exception.Message } else { "unexpected error: $($_.Exception.Message)" }
            $failed += $name
            if ($keep_going) {
                Warn "  $name failed ($msg) -- continuing because --keep-going"
            } else {
                Err "$name failed ($msg); aborting. Re-run with --keep-going to attempt the rest."
                exit 1
            }
        }
    }
} catch [BuildFailure] {
    Err $_.Exception.Message
    exit 1
}

Write-Output ''
Say 'summary'
foreach ($n in $succeeded) { Ok "  ok      $n" }
foreach ($n in $failed) { Err "  FAILED  $n" }
if ($failed.Count -gt 0) {
    Err "$($failed.Count) plugin(s) failed"
    exit 1
}
Ok "all $($succeeded.Count) plugin(s) built"
exit 0
