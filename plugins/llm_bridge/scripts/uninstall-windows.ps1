<#
.SYNOPSIS
    Uninstall the y-llm-bridge Windows service.

.DESCRIPTION
    The Windows counterpart of scripts/uninstall.sh. Needs an elevated
    PowerShell. Stops the service, removes its registration and takes its
    account back off the daemon's plugin socket directory. The binary and
    the logs are removed; the config directory (config.json, prompts.json -
    the plugin token and any LLM API key) is kept unless -PurgeConfig is
    given. The plugin stays provisioned with the daemon: remove it with
    `yagent plugin unregister y-llm-bridge`.

.PARAMETER ServiceName
    Which instance. Default: y-llm-bridge.

.PARAMETER DaemonService
    The yagentd service it was connected to. Default: yagentd.

.PARAMETER PurgeConfig
    Also delete %ProgramData%\Y-agent\<service> (config, prompts, logs).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\llm_bridge\scripts\uninstall-windows.ps1 -PurgeConfig
#>
[CmdletBinding()]
param(
    [string]$ServiceName = "y-llm-bridge",
    [string]$DaemonService = "yagentd",
    [switch]$PurgeConfig
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$bridgeDir = Split-Path -Parent $PSScriptRoot
$common = Join-Path (Split-Path -Parent (Split-Path -Parent $bridgeDir)) "agent\scripts\_common.ps1"
if (-not (Test-Path -LiteralPath $common)) {
    Write-Host "[install] missing $common (agent\scripts of the same tree or package)" -ForegroundColor Red
    exit 1
}
. $common

Assert-Elevated
Assert-ServiceName $ServiceName
Assert-ServiceName $DaemonService

$layout = Get-YAgentLayout -ServiceName $DaemonService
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
$dataDir = Join-Path $layout.Root $ServiceName
$serviceAccount = "NT SERVICE\$ServiceName"

$service = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($service) {
    if ($service.Status -ne "Stopped") {
        Write-Log "stopping $ServiceName"
        Stop-ServiceAndWait $ServiceName
    }
    # Before the service goes: the account name resolves only while it exists.
    Revoke-DirectoryAccess -Path (Split-Path -Parent $pluginSocket) -Account $serviceAccount
    Write-Log "removing service $ServiceName"
    Invoke-Sc @("delete", $ServiceName)
} else {
    Write-Log "service $ServiceName is not registered"
}

# The binary, unless another bridge instance still runs it.
$others = @(Get-CimInstance -ClassName Win32_Service |
        Where-Object { $_.PathName -like "*\Y-agent\bin\y-llm-bridge.exe*" })
if ($others.Count -eq 0) {
    Remove-Item -LiteralPath (Join-Path $layout.BinDir "y-llm-bridge.exe") -Force -ErrorAction SilentlyContinue
    Write-Log "removed $(Join-Path $layout.BinDir 'y-llm-bridge.exe')"
} else {
    Write-Log "keeping y-llm-bridge.exe: still used by $(($others | ForEach-Object { $_.Name }) -join ', ')"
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
Write-Log "done. The plugin is still provisioned with the daemon; to forget it: yagent plugin unregister y-llm-bridge"
