<#
.SYNOPSIS
    Provision the y-echo example plugin against a running yagentd (Windows).

.DESCRIPTION
    The Windows counterpart of register.sh:
      1. Finds the yagent CLI (-Yagent, else PATH, else a source
         tree's agent\build\yagent.exe, else the package's bin\yagent.exe).
      2. Runs `yagent plugin register y-echo` to mint a fresh token (it
         replaces the token of an entry that already exists).
      3. Writes the token and plugin id to
         %LOCALAPPDATA%\Y-agent\y-echo\config.json, where echo.py looks.
         With -Socket, the plugin socket goes in too (daemon_socket).
      4. Prints the paired sessions and the commands to type next.
      5. With -Run, starts echo.py in the foreground.

    Against a daemon installed as a service, pass both sockets, e.g. for the
    default service name `yagentd`:
      -DaemonSocket "$env:ProgramData\Y-agent\run\yagentd\yagentd.sock"
      -Socket       "$env:ProgramData\Y-agent\run\yagentd\plugins\yagentd-plugins.sock"
    (the installer also sets YAGENT_SOCKET machine-wide, so a new prompt
    usually needs only -Socket).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File register.ps1 -Run
#>
[CmdletBinding()]
param(
    [switch]$Run,
    [string]$Yagent,
    [string]$DaemonSocket,
    [string]$Socket
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$PluginId = "y-echo"
$PluginSkill = "echo"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$pythonPlugin = Join-Path $scriptDir "echo.py"

function Stop-Register([string]$Message) {
    Write-Host "error: $Message" -ForegroundColor Red
    exit 1
}

# The yagent CLI.
if (-not $Yagent) { $Yagent = $env:YAGENT }
if (-not $Yagent) {
    $onPath = Get-Command yagent.exe -ErrorAction SilentlyContinue
    if ($onPath) {
        $Yagent = $onPath.Source
    } else {
        $root = Split-Path -Parent (Split-Path -Parent $scriptDir)
        foreach ($c in @((Join-Path $root "agent\build\yagent.exe"), (Join-Path $root "bin\yagent.exe"))) {
            if (Test-Path -LiteralPath $c -PathType Leaf) { $Yagent = $c; break }
        }
    }
}
if (-not $Yagent -or -not (Test-Path -LiteralPath $Yagent -PathType Leaf)) {
    Stop-Register "yagent.exe not found. Pass -Yagent C:\path\to\yagent.exe, or build the agent first."
}
Write-Host "using yagent: $Yagent"
if ($DaemonSocket) { $env:YAGENT_SOCKET = $DaemonSocket }

# A Python 3.9+ to run echo.py with: the py launcher, else python on PATH.
$python = @()
if (Get-Command py.exe -ErrorAction SilentlyContinue) { $python = @("py.exe", "-3") }
elseif (Get-Command python.exe -ErrorAction SilentlyContinue) { $python = @("python.exe") }

# Provision (or re-provision: register replaces an existing entry's token).
Write-Host ""
Write-Host "==> Registering plugin '$PluginId' with the daemon..."
$output = & $Yagent plugin register $PluginId --desc "echo example plugin" 2>&1 | Out-String
if ($LASTEXITCODE -ne 0) { Stop-Register ("yagent plugin register failed:`n" + $output.Trim()) }
Write-Host $output.TrimEnd()

# The token is the first non-blank line after the line that says "Token".
$token = $null
$lines = $output -split "`r?`n"
for ($i = 0; $i -lt $lines.Count -and -not $token; $i++) {
    if ($lines[$i] -notmatch "Token") { continue }
    for ($j = $i + 1; $j -lt $lines.Count; $j++) {
        if ($lines[$j].Trim()) { $token = $lines[$j].Trim(); break }
    }
}
if (-not $token) { Stop-Register "could not parse the token from yagent's output" }

# The config, in the per-user profile (private to this account by inheritance).
$base = $env:LOCALAPPDATA
if (-not $base) { $base = $env:TEMP }
$configDir = Join-Path $base "Y-agent\$PluginId"
$configFile = Join-Path $configDir "config.json"
New-Item -ItemType Directory -Force -Path $configDir | Out-Null
$cfg = [ordered]@{ id = $PluginId; token = $token }
if ($Socket) { $cfg["daemon_socket"] = $Socket }
# UTF-8 without a byte-order mark.
[System.IO.File]::WriteAllText($configFile, (($cfg | ConvertTo-Json) + "`n"),
    (New-Object System.Text.UTF8Encoding($false)))
Write-Host "==> Wrote $configFile"

Write-Host ""
Write-Host "==> Current sessions:"
& $Yagent session list
$global:LASTEXITCODE = 0

$runCmd = if ($python.Count) { ($python -join " ") + " `"$pythonPlugin`"" } else { "python `"$pythonPlugin`"" }
Write-Host @"

==> Next steps

Start the plugin in another window (or re-run this script with -Run):

    $runCmd

Then, from the paired peer, type any of these:

    /skills              - see /$PluginSkill in the available skills
    /bind $PluginSkill           - bind this session to use /$PluginSkill
    /$PluginSkill hello!          - the plugin replies "hello!"
    /unbind              - remove this session's bindings

You can also manage bindings from the daemon side:

    yagent session list
    yagent session bind <session-id> $PluginId --skill $PluginSkill
    yagent session unbind <session-id>
    yagent plugin show $PluginId
    yagent plugin token rotate $PluginId   # then re-run this script

"@

if ($Run) {
    if (-not $python.Count) { Stop-Register "no Python found (install Python 3.9+ or the py launcher)" }
    Write-Host "==> Starting $PluginId (Ctrl+C to stop)..."
    $exe = $python[0]
    $pyArgs = @()
    if ($python.Count -gt 1) { $pyArgs += $python[1..($python.Count - 1)] }
    $pyArgs += $pythonPlugin
    & $exe @pyArgs
    exit $LASTEXITCODE
}
