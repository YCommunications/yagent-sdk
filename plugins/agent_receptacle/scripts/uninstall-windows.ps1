<#
.SYNOPSIS
    Uninstall y-agent-receptacle (the Vault's capability router) on Windows.

.DESCRIPTION
    The Windows counterpart of scripts/uninstall.sh. Needs an elevated
    PowerShell. Stops and removes the scheduled task, the binary and the
    installed handlers (%ProgramFiles%\Y-agent\handlers, virtualenvs
    included), and takes the task's account back off the daemon's plugin
    socket directory when the installer was the one that added it. The data
    directory (config.json with the plugin token, handlers.d, alerts.db) is
    kept unless -PurgeConfig is given; the logs go either way. The plugin
    stays provisioned with the daemon: remove it with
    `yagent plugin unregister y-agent-receptacle` (YAGENT_SOCKET set to the
    Vault daemon's CLI socket).

.PARAMETER PluginId
    Which instance. Default: y-agent-receptacle.

.PARAMETER DaemonService
    The yagentd service it was connected to. Default: what the installer
    recorded, else yagentd-vault.

.PARAMETER PurgeConfig
    Also delete %ProgramData%\Y-agent\<plugin id> (config, handlers.d,
    alerts.db).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\agent_receptacle\scripts\uninstall-windows.ps1 -PurgeConfig
#>
[CmdletBinding()]
param(
    [string]$PluginId = "y-agent-receptacle",
    [string]$DaemonService = "",
    [switch]$PurgeConfig
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$recepDir = Split-Path -Parent $PSScriptRoot
$common = Join-Path (Split-Path -Parent (Split-Path -Parent $recepDir)) "agent\scripts\_common.ps1"
if (-not (Test-Path -LiteralPath $common)) {
    Write-Host "[install] missing $common (agent\scripts of the same tree or package)" -ForegroundColor Red
    exit 1
}
. $common

Assert-Elevated

$TaskPath = "\Y-agent\"
$TaskName = "y-agent-receptacle"
$root = (Get-YAgentLayout -ServiceName "yagentd").Root
$dataDir = Join-Path $root $PluginId
$statePath = Join-Path $dataDir "install-state.json"

# What the installer recorded.
$runAsUser = ""
$grantedSocket = $false
if (Test-Path -LiteralPath $statePath) {
    try {
        $state = Get-Content -LiteralPath $statePath -Raw -Encoding UTF8 | ConvertFrom-Json
        $runAsUser = [string]$state.run_as_user
        $grantedSocket = [bool]$state.granted_socket_access
        if (-not $DaemonService) { $DaemonService = [string]$state.daemon_service }
    } catch {
        Write-Warn "could not read $statePath - the socket directory's access list is left as it is"
    }
}
if (-not $DaemonService) { $DaemonService = "yagentd-vault" }
Assert-ServiceName $DaemonService
$layout = Get-YAgentLayout -ServiceName $DaemonService
$binExe = Join-Path $layout.BinDir "y-agent-receptacle.exe"

# 1. The task, and the process if it is still running.
$task = Get-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -ErrorAction SilentlyContinue
if ($task) {
    if ($task.State -eq "Running") {
        Write-Log "stopping the $TaskName task"
        Stop-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    }
    Unregister-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -Confirm:$false
    Write-Log "removed the scheduled task $TaskPath$TaskName"
} else {
    Write-Log "no scheduled task $TaskPath$TaskName"
}
for ($i = 0; $i -lt 20; $i++) {
    $left = @(Get-CimInstance Win32_Process -Filter "Name='y-agent-receptacle.exe'" |
            Where-Object { $_.ExecutablePath -and $_.ExecutablePath -ieq $binExe })
    if ($left.Count -eq 0) { break }
    if ($i -eq 10) { $left | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue } }
    Start-Sleep -Milliseconds 500
}

# 2. The socket directory: only an entry the installer added (the daemon's
#    CLI user had one of its own, and keeps it).
$pluginSocket = $layout.PluginSocket
$daemonKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$DaemonService"
if (Test-Path -LiteralPath $daemonKey) {
    $props = Get-ItemProperty -LiteralPath $daemonKey
    if ($props.PSObject.Properties.Name -contains "Environment") {
        foreach ($line in @($props.Environment)) {
            if ($line -match '^YAGENTD_PLUGIN_SOCKET=(.+)$') { $pluginSocket = $Matches[1] }
        }
    }
}
if ($grantedSocket -and $runAsUser) {
    Revoke-DirectoryAccess -Path (Split-Path -Parent $pluginSocket) -Account $runAsUser
    Write-Log "removed $runAsUser from $(Split-Path -Parent $pluginSocket)"
}

# 3. The binary and the installed handlers.
Remove-Item -LiteralPath $binExe -Force -ErrorAction SilentlyContinue
Write-Log "removed $binExe"
$handlerRoot = Join-Path $layout.InstallDir "handlers"
if (Test-Path -LiteralPath $handlerRoot) {
    Remove-Item -LiteralPath $handlerRoot -Recurse -Force
    Write-Log "removed $handlerRoot"
}

# 4. The data directory. Its handlers.d junctions point into the handlers
#    removed above; take them out one by one first (cmd's rmdir removes a
#    junction only, never what it points to).
$handlersD = Join-Path $dataDir "handlers.d"
foreach ($sub in @($handlersD, (Join-Path $dataDir "handlers.d.disabled"))) {
    if (-not (Test-Path -LiteralPath $sub)) { continue }
    Get-ChildItem -LiteralPath $sub -Force |
        Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint } |
        ForEach-Object { & cmd.exe /d /c "rmdir `"$($_.FullName)`"" | Out-Null }
}
if ($PurgeConfig) {
    Remove-Item -LiteralPath $dataDir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Log "removed $dataDir"
} else {
    Remove-Item -LiteralPath (Join-Path $dataDir "logs") -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $dataDir) {
        Write-Log "kept the config in $dataDir (-PurgeConfig removes it)"
    }
}
Write-Log ("done. The plugin is still provisioned with $DaemonService; to forget it: " +
    "yagent plugin unregister $PluginId")
