<#
.SYNOPSIS
    Install the y-news MCP service on Windows.

.DESCRIPTION
    The Windows counterpart of scripts/install.sh --system. Needs an elevated
    PowerShell ("Run as administrator") and Python 3.11+. Idempotent: run it
    again to upgrade - it stops the service, replaces the package, refreshes
    the virtualenv's dependencies and keeps the installed config.

    A Python program cannot be a Windows service by itself, so y-news runs as
    a scheduled task (\Y-agent\y-news) that starts at boot, before anyone
    logs on, and is restarted when it fails. It runs as -RunAsUser (default:
    you) without storing a password (logon type S4U): the account whose
    Python built the virtualenv, so the interpreter is always readable.

      Package     %ProgramFiles%\Y-agent\y-news\      y_news\, requirements.txt, .venv\
      Config      %ProgramData%\Y-agent\y-news\config.json
      Archive     %ProgramData%\Y-agent\y-news\data\ynews.db
      Logs        %ProgramData%\Y-agent\y-news\logs\y-news.err.log, .out.log

    It listens on 127.0.0.1:<port> (default 8091); the bridge reaches it at
    http://127.0.0.1:<port>/mcp.

.PARAMETER Python
    The interpreter to build the virtualenv with. Default: the newest of
    3.13, 3.12, 3.11, 3.14 the py launcher knows, then `python` on PATH.

.PARAMETER Port
    mcp.port. Default: the installed config's, else 8091.

.PARAMETER Config
    A complete config.json to install. Without it the installed one is kept,
    and a first install starts from the package's config.example.json.

.PARAMETER RunAsUser
    The account the task runs as. Default: whoever runs this.

.PARAMETER NoStart
    Install and enable, but do not start it now.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\y-news\scripts\install-windows.ps1
#>
[CmdletBinding()]
param(
    [string]$Python = "",
    [int]$Port = 0,
    [string]$Config = "",
    [string]$RunAsUser = "",
    [switch]$NoStart
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$newsDir = Split-Path -Parent $PSScriptRoot
$common = Join-Path (Split-Path -Parent (Split-Path -Parent $newsDir)) "agent\scripts\_common.ps1"
if (-not (Test-Path -LiteralPath $common)) {
    Write-Host "[install] missing $common (agent\scripts of the same tree or package)" -ForegroundColor Red
    exit 1
}
. $common

Assert-Elevated
if (-not $RunAsUser) { $RunAsUser = [Security.Principal.WindowsIdentity]::GetCurrent().Name }

$TaskPath = "\Y-agent\"
$TaskName = "y-news"
$layout = Get-YAgentLayout -ServiceName "yagentd"
$appDir = Join-Path $layout.InstallDir "y-news"
$venvDir = Join-Path $appDir ".venv"
$venvPython = Join-Path $venvDir "Scripts\python.exe"
$dataDir = Join-Path $layout.Root "y-news"
$logDir = Join-Path $dataDir "logs"
$configPath = Join-Path $dataDir "config.json"
$dbPath = Join-Path $dataDir "data\ynews.db"

# The package: config.example.json in an SDK archive, config.json in the
# source tree (the build renames it when it stages the archive).
$example = Join-Path $newsDir "config.example.json"
if (-not (Test-Path -LiteralPath $example)) { $example = Join-Path $newsDir "config.json" }
foreach ($p in @((Join-Path $newsDir "y_news\main.py"), (Join-Path $newsDir "requirements.txt"), $example)) {
    if (-not (Test-Path -LiteralPath $p)) { Stop-Install "missing $p - run this from the y-news package" }
}
if ($Config -and -not (Test-Path -LiteralPath $Config)) { Stop-Install "no such file: $Config" }

# ---------------------------------------------------------------------------
# Python: 3.11+ with venv. The newest wheels-complete versions first: a
# release newer than its dependencies' wheels would build them from source.
# ---------------------------------------------------------------------------
function Test-Python([string]$Exe, [string[]]$Prefix = @()) {
    try {
        $out = & $Exe @Prefix -c "import sys, venv, ensurepip; print('%d.%d|%s' % (sys.version_info[0], sys.version_info[1], sys.executable))" 2>$null
    } catch { return $null }
    if ($LASTEXITCODE -ne 0 -or -not $out) { return $null }
    $parts = ([string]$out).Trim().Split('|')
    $v = [version]$parts[0]
    if ($v -lt [version]"3.11") { return $null }
    return [pscustomobject]@{ Version = $parts[0]; Path = $parts[1] }
}
$found = $null
if ($Python) {
    $found = Test-Python $Python
    if (-not $found) { Stop-Install "-Python $Python is not a Python 3.11+ with the venv module" }
} else {
    if (Get-Command py.exe -ErrorAction SilentlyContinue) {
        foreach ($v in @("3.13", "3.12", "3.11", "3.14")) {
            $found = Test-Python "py.exe" @("-$v")
            if ($found) { break }
        }
    }
    if (-not $found -and (Get-Command python.exe -ErrorAction SilentlyContinue)) {
        $found = Test-Python "python.exe"
    }
    if (-not $found) {
        Stop-Install ("no Python 3.11+ found. Install one (winget install Python.Python.3.13) " +
            "and run this again, or pass -Python <path to python.exe>")
    }
}
Write-Log "Python $($found.Version): $($found.Path)"

# ---------------------------------------------------------------------------
# 1. Stop a running instance, then stage the package.
# ---------------------------------------------------------------------------
function Stop-YNews {
    $task = Get-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($task -and $task.State -eq "Running") {
        Write-Log "stopping the y-news task"
        Stop-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    }
    # The venv's python.exe is a launcher; the interpreter it starts dies with
    # it, but wait until nothing runs from the package any more.
    for ($i = 0; $i -lt 20; $i++) {
        $left = @(Get-CimInstance Win32_Process -Filter "Name='python.exe'" |
                Where-Object { $_.CommandLine -and $_.CommandLine -like "*y_news.main*" -and
                               $_.CommandLine -like "*$configPath*" })
        if ($left.Count -eq 0) { return }
        if ($i -eq 10) { $left | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue } }
        Start-Sleep -Milliseconds 500
    }
}
Stop-YNews

Write-Log "package -> $appDir"
New-Item -ItemType Directory -Force -Path $appDir | Out-Null
$pkgTarget = Join-Path $appDir "y_news"
if (Test-Path -LiteralPath $pkgTarget) { Remove-Item -LiteralPath $pkgTarget -Recurse -Force }
Copy-Item -Recurse -LiteralPath (Join-Path $newsDir "y_news") -Destination $pkgTarget
Get-ChildItem -LiteralPath $pkgTarget -Recurse -Directory -Filter "__pycache__" |
    Remove-Item -Recurse -Force
Copy-Item -Force -LiteralPath (Join-Path $newsDir "requirements.txt") -Destination $appDir
Copy-Item -Force -LiteralPath $example -Destination (Join-Path $appDir "config.example.json")

# ---------------------------------------------------------------------------
# 2. The virtualenv (rebuilt when the interpreter's version changed).
# ---------------------------------------------------------------------------
$rebuild = -not (Test-Path -LiteralPath $venvPython)
if (-not $rebuild) {
    $have = Test-Python $venvPython
    if (-not $have -or $have.Version -ne $found.Version) { $rebuild = $true }
}
if ($rebuild) {
    if (Test-Path -LiteralPath $venvDir) { Remove-Item -LiteralPath $venvDir -Recurse -Force }
    Write-Log "creating the virtualenv (Python $($found.Version))"
    & $found.Path -m venv $venvDir
    if ($LASTEXITCODE -ne 0) { Stop-Install "python -m venv failed" }
}
Write-Log "installing dependencies (needs network access; a minute or two)"
& $venvPython -m pip install --disable-pip-version-check --quiet --prefer-binary `
    -r (Join-Path $appDir "requirements.txt")
if ($LASTEXITCODE -ne 0) { Stop-Install "pip install failed (see above)" }

# ---------------------------------------------------------------------------
# 3. Data directory and config.
# ---------------------------------------------------------------------------
Write-Log "data    -> $dataDir (account: $RunAsUser)"
Set-PrivateDirectory -Path $dataDir -ServiceAccount $RunAsUser
New-Item -ItemType Directory -Force -Path (Join-Path $dataDir "data") | Out-Null
New-Item -ItemType Directory -Force -Path $logDir | Out-Null

if ($Config) {
    if (Test-Path -LiteralPath $configPath) {
        Copy-Item -Force -LiteralPath $configPath -Destination "$configPath.bak"
        Write-Warn "existing config backed up to $configPath.bak"
    }
    Copy-Item -Force -LiteralPath $Config -Destination $configPath
} elseif (-not (Test-Path -LiteralPath $configPath)) {
    Copy-Item -LiteralPath $example -Destination $configPath
    Write-Log "seeded config from $example"
} else {
    Write-Log "keeping the installed config $configPath"
}
# Port and an absolute archive path, edited with Python's json module: it
# keeps the file's text as it is, which ConvertTo-Json in PowerShell 5.1
# does not.
$edit = @'
import json, sys
path, port, db = sys.argv[1], int(sys.argv[2]), sys.argv[3]
with open(path, encoding="utf-8") as fh:
    cfg = json.load(fh)
mcp = cfg.setdefault("mcp", {})
if port:
    mcp["port"] = port
store = cfg.setdefault("store", {})
import os
if not os.path.isabs(str(store.get("db_path") or "")):
    store["db_path"] = db
with open(path, "w", encoding="utf-8", newline="\n") as fh:
    json.dump(cfg, fh, indent=2, ensure_ascii=False)
    fh.write("\n")
print(mcp.get("port", 8091))
'@
# Through a file: Windows PowerShell 5.1 does not escape the double quotes
# inside an argument it passes to a native program.
$editScript = Join-Path ([System.IO.Path]::GetTempPath()) ("y-news-config-" + [guid]::NewGuid() + ".py")
[System.IO.File]::WriteAllText($editScript, $edit, (New-Object System.Text.UTF8Encoding($false)))
try {
    $effectivePort = & $venvPython -I $editScript $configPath $Port $dbPath
    if ($LASTEXITCODE -ne 0) { Stop-Install "could not update $configPath" }
} finally {
    Remove-Item -LiteralPath $editScript -Force -ErrorAction SilentlyContinue
}
$effectivePort = [int]([string]$effectivePort).Trim()
Write-Log "config  -> $configPath (port $effectivePort)"

# ---------------------------------------------------------------------------
# 4. The scheduled task: at boot, as $RunAsUser without a stored password,
#    no time limit, restarted after a failure.
# ---------------------------------------------------------------------------
$arguments = "-u -m y_news.main --config `"$configPath`" --log-dir `"$logDir`""
$action = New-ScheduledTaskAction -Execute $venvPython -Argument $arguments -WorkingDirectory $appDir
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId $RunAsUser -LogonType S4U -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) `
    -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -Action $action -Trigger $trigger `
    -Principal $principal -Settings $settings -Force `
    -Description "Y-agent y-news MCP service (http://127.0.0.1:$effectivePort/mcp)" | Out-Null
Write-Log "registered the scheduled task $TaskPath$TaskName (runs as $RunAsUser at boot)"

if (-not $NoStart) {
    Start-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    Write-Log "started; waiting for 127.0.0.1:$effectivePort"
    $up = $false
    for ($i = 0; $i -lt 60; $i++) {
        $client = New-Object System.Net.Sockets.TcpClient
        try {
            $client.Connect("127.0.0.1", $effectivePort)
            $up = $true
        } catch {
        } finally {
            $client.Close()
        }
        if ($up) { break }
        Start-Sleep -Seconds 1
    }
    if ($up) { Write-Log "y-news is serving MCP on http://127.0.0.1:$effectivePort/mcp" }
    else { Write-Warn "y-news is not listening yet - see $logDir\y-news.err.log" }
}

Write-Host ""
Write-Host "y-news installed: scheduled task $TaskPath$TaskName, account $RunAsUser."
Write-Host ""
Write-Host "    Status :  Get-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName"
Write-Host "    Stop   :  Stop-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName   (elevated)"
Write-Host "    Start  :  Start-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName  (elevated)"
Write-Host "    Logs   :  Get-Content -Wait `"$logDir\y-news.err.log`""
Write-Host "    Config :  $configPath"
Write-Host "    MCP    :  http://127.0.0.1:$effectivePort/mcp"
Write-Host ""
