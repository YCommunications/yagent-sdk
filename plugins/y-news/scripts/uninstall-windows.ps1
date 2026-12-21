<#
.SYNOPSIS
    Uninstall the y-news MCP service on Windows.

.DESCRIPTION
    The Windows counterpart of scripts/uninstall.sh. Needs an elevated
    PowerShell. Stops and removes the scheduled task \Y-agent\y-news and the
    package in %ProgramFiles%\Y-agent\y-news (with its virtualenv). The
    config, the news archive and the logs in %ProgramData%\Y-agent\y-news
    are kept unless -Purge is given.

.PARAMETER Purge
    Also delete %ProgramData%\Y-agent\y-news (config, archive, logs).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\y-news\scripts\uninstall-windows.ps1 -Purge
#>
[CmdletBinding()]
param(
    [switch]$Purge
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

$TaskPath = "\Y-agent\"
$TaskName = "y-news"
$layout = Get-YAgentLayout -ServiceName "yagentd"
$appDir = Join-Path $layout.InstallDir "y-news"
$dataDir = Join-Path $layout.Root "y-news"
$configPath = Join-Path $dataDir "config.json"

$task = Get-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -ErrorAction SilentlyContinue
if ($task) {
    if ($task.State -eq "Running") {
        Write-Log "stopping the y-news task"
        Stop-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    }
    Unregister-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -Confirm:$false
    Write-Log "removed the scheduled task $TaskPath$TaskName"
} else {
    Write-Log "the scheduled task $TaskPath$TaskName is not registered"
}
# Anything still running from the package (a hand run, or a straggler).
Get-CimInstance Win32_Process -Filter "Name='python.exe'" |
    Where-Object { $_.CommandLine -and $_.CommandLine -like "*y_news.main*" -and
                   $_.CommandLine -like "*$configPath*" } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Start-Sleep -Seconds 1

if (Test-Path -LiteralPath $appDir) {
    Remove-Item -LiteralPath $appDir -Recurse -Force
    Write-Log "removed $appDir"
}
if ($Purge) {
    Remove-Item -LiteralPath $dataDir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Log "removed $dataDir"
} elseif (Test-Path -LiteralPath $dataDir) {
    Write-Log "kept the config, archive and logs in $dataDir (-Purge removes them)"
}
