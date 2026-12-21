<#
.SYNOPSIS
    Install y-llm-bridge as a Windows service.

.DESCRIPTION
    The Windows counterpart of scripts/install.sh --system. Needs an elevated
    PowerShell ("Run as administrator") and an installed yagentd service
    (agent\scripts\install-windows.ps1). Idempotent: run it again to upgrade
    after a fresh build - it stops the service, replaces the binary, keeps
    the installed config (unless -Config gives a new one) and starts it again.

    What it sets up:

      Binary   %ProgramFiles%\Y-agent\bin\y-llm-bridge.exe
      Config   %ProgramData%\Y-agent\<service>\config.json, prompts.json
               (the plugin token and any LLM API key live here)
      Logs     %ProgramData%\Y-agent\<service>\logs\<service>.err.log, .out.log
      Service  <service>, account NT SERVICE\<service>, started at boot after
               the daemon's service, restarted when it exits with an error.

    Access is by ACL, as for the daemon: the config directory admits the
    service account and Administrators. The CLI user can read and edit
    config.json (as on macOS and Linux, where that user owns it: the Y-Agent
    Console edits it) and read the logs. The service account is added to the daemon's plugin socket
    directory, which is how the bridge may connect to it.

    The plugin token: -Token, or the one already in the installed config, or
    - when neither exists - a fresh one provisioned through the daemon
    (yagent plugin register, or token rotate when the plugin is known).

.PARAMETER ServiceName
    Service (and virtual account) name. Default: y-llm-bridge.

.PARAMETER PluginId
    The plugin id registered with the daemon. Default: y-llm-bridge.

.PARAMETER DaemonService
    The yagentd service this bridge connects to. Default: yagentd.

.PARAMETER BuildDir
    Directory holding y-llm-bridge.exe. Default: plugins\llm_bridge\build in
    the source tree, or <package>\bin in an SDK archive.

.PARAMETER Config
    A complete config.json to install (install.py writes one). The installed
    one, if any, is kept as config.json.bak. Without it an installed config
    is kept, and a first install starts from dist\y-llm-bridge.example.json.

.PARAMETER Prompts
    A prompts.json to install. Without it an installed one is kept, and a
    first install starts from dist\prompts.example.json.

.PARAMETER Token
    The plugin token (from yagent plugin register). Written into the config.

.PARAMETER LlmUrl
    llm_server.base_url, e.g. http://127.0.0.1:8080. Written into the config.

.PARAMETER LlmModel
    llm_server.default_model. Written into the config.

.PARAMETER CliUser
    Account granted read and edit access to config.json, and read access to the logs. Default: whoever runs this.

.PARAMETER NoStart
    Install and enable, but leave the service stopped.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\llm_bridge\scripts\install-windows.ps1 -LlmUrl http://127.0.0.1:8080
#>
[CmdletBinding()]
param(
    [string]$ServiceName = "y-llm-bridge",
    [string]$PluginId = "y-llm-bridge",
    [string]$DaemonService = "yagentd",
    [string]$BuildDir = "",
    [string]$Config = "",
    [string]$Prompts = "",
    [string]$Token = "",
    [string]$LlmUrl = "",
    [string]$LlmModel = "",
    [string]$CliUser = "",
    [switch]$NoStart
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

# The daemon's helpers: agent\scripts in the source tree and in the package.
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
if (-not $CliUser) { $CliUser = [Security.Principal.WindowsIdentity]::GetCurrent().Name }

# ---------------------------------------------------------------------------
# Resolve everything first, so a mistake fails before anything is changed.
# ---------------------------------------------------------------------------
$layout = Get-YAgentLayout -ServiceName $DaemonService
$daemonSocket = $layout.Socket
$pluginSocket = $layout.PluginSocket
$daemonKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$DaemonService"
if (-not (Test-Path -LiteralPath $daemonKey)) {
    Stop-Install ("the daemon service '$DaemonService' is not installed. Install it first: " +
        "agent\scripts\install-windows.ps1 (or install.py)")
}
$daemonProps = Get-ItemProperty -LiteralPath $daemonKey
if ($daemonProps.PSObject.Properties.Name -contains "Environment") {
    foreach ($line in @($daemonProps.Environment)) {
        if ($line -match '^YAGENTD_SOCKET=(.+)$')        { $daemonSocket = $Matches[1] }
        if ($line -match '^YAGENTD_PLUGIN_SOCKET=(.+)$') { $pluginSocket = $Matches[1] }
    }
}
$pluginSocketDir = Split-Path -Parent $pluginSocket

$candidates = @()
if ($BuildDir) {
    $candidates += $BuildDir
} else {
    $candidates += (Join-Path $bridgeDir "build")
    $candidates += (Join-Path (Split-Path -Parent (Split-Path -Parent $bridgeDir)) "bin")
}
$sourceExe = $null
foreach ($dir in $candidates) {
    $exe = Join-Path $dir "y-llm-bridge.exe"
    if (Test-Path -LiteralPath $exe) { $sourceExe = (Resolve-Path -LiteralPath $exe).Path; break }
}
if (-not $sourceExe) {
    Stop-Install ("y-llm-bridge.exe not found in: " + ($candidates -join ", ") +
        "  (build first: build.bat, or cmake --build --preset windows-<arch>)")
}
Write-Log "binary from $sourceExe"

$dataDir = Join-Path $layout.Root $ServiceName
$logDir = Join-Path $dataDir "logs"
$configPath = Join-Path $dataDir "config.json"
$promptsPath = Join-Path $dataDir "prompts.json"
$exampleConfig = Join-Path $bridgeDir "dist\y-llm-bridge.example.json"
$examplePrompts = Join-Path $bridgeDir "dist\prompts.example.json"
foreach ($p in @($Config, $Prompts)) {
    if ($p -and -not (Test-Path -LiteralPath $p)) { Stop-Install "no such file: $p" }
}
$serviceAccount = "NT SERVICE\$ServiceName"
$binExe = Join-Path $layout.BinDir "y-llm-bridge.exe"
$yagentExe = Join-Path $layout.BinDir "yagent.exe"
Assert-ServiceRuns $ServiceName "y-llm-bridge.exe"

# UTF-8 without a byte-order mark, LF line ends.
function Write-Utf8File([string]$Path, [string]$Text) {
    [System.IO.File]::WriteAllText($Path, $Text.Replace("`r`n", "`n"),
        (New-Object System.Text.UTF8Encoding($false)))
}

function Invoke-Yagent([string[]]$Arguments) {
    if (-not (Test-Path -LiteralPath $yagentExe)) { Stop-Install "missing $yagentExe" }
    $saved = $env:YAGENT_SOCKET
    $env:YAGENT_SOCKET = $daemonSocket
    try {
        $output = & $yagentExe @Arguments 2>&1 | Out-String
        return [pscustomobject]@{ Code = $LASTEXITCODE; Output = $output }
    } finally {
        $env:YAGENT_SOCKET = $saved
    }
}

# A fresh token through the daemon, as install.py's mint_bridge_token does:
# register the plugin, or rotate the token of one that is already known.
function New-PluginToken {
    $list = Invoke-Yagent @("plugin", "list")
    if ($list.Code -ne 0) {
        Stop-Install ("cannot reach the daemon at $daemonSocket to provision the plugin token " +
            "(is $DaemonService running?): " + $list.Output.Trim())
    }
    $known = $false
    foreach ($line in ($list.Output -split "`n")) {
        if ($line -match ("^" + [regex]::Escape($PluginId) + "\s")) { $known = $true }
    }
    if ($known) {
        Write-Log "'$PluginId' is already provisioned - rotating its token"
        $result = Invoke-Yagent @("plugin", "token", "rotate", $PluginId)
    } else {
        Write-Log "provisioning '$PluginId' with the daemon"
        $result = Invoke-Yagent @("plugin", "register", $PluginId, "--desc", "y-llm-bridge (LLM-backed skills)")
    }
    if ($result.Code -ne 0) { Stop-Install ("could not provision '$PluginId': " + $result.Output.Trim()) }
    # The token is the first non-blank line after the line that says "Token".
    $lines = $result.Output -split "`r?`n"
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -notmatch "Token") { continue }
        for ($j = $i + 1; $j -lt $lines.Count; $j++) {
            if ($lines[$j].Trim()) { return $lines[$j].Trim() }
        }
    }
    Stop-Install "could not read a token from the output of yagent plugin register"
}

# The token, before anything changes: the one given, else the one in the
# config that will be installed, else a fresh one from the daemon (which must
# be running for that).
if (-not $Token) {
    $tokenSource = $exampleConfig
    if ($Config) { $tokenSource = $Config }
    elseif (Test-Path -LiteralPath $configPath) { $tokenSource = $configPath }
    $existingToken = ""
    if (Test-Path -LiteralPath $tokenSource) {
        $doc = Get-Content -LiteralPath $tokenSource -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($doc.PSObject.Properties.Name -contains "token") { $existingToken = [string]$doc.token }
    }
    if (-not $existingToken -or $existingToken -match "REPLACE_ME") {
        $Token = New-PluginToken
    }
}

# ---------------------------------------------------------------------------
# 1. Stop a running instance (upgrade), then stage the binary.
# ---------------------------------------------------------------------------
$existing = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($existing -and $existing.Status -ne "Stopped") {
    Write-Log "stopping $ServiceName"
    Stop-ServiceAndWait $ServiceName
}
Write-Log "installing binary -> $binExe"
Install-Binary $sourceExe $binExe | Out-Null

# ---------------------------------------------------------------------------
# 2. Register the service (before the ACLs: NT SERVICE\<name> resolves only
#    once the service exists).
# ---------------------------------------------------------------------------
$commandLine = "`"$binExe`" --service $ServiceName --config `"$configPath`" --prompts `"$promptsPath`""
if ($existing) { Write-Log "updating service $ServiceName" }
else { Write-Log "creating service $ServiceName (account: $serviceAccount)" }
Set-ServiceCommandLine -ServiceName $ServiceName -CommandLine $commandLine `
    -DisplayName "Y Agent LLM bridge ($ServiceName)"
# Started after the daemon; sc takes the dependency list '/'-separated.
Invoke-Sc @("config", $ServiceName, "start=", "auto", "obj=", $serviceAccount,
            "depend=", "Tcpip/$DaemonService")
Invoke-Sc @("description", $ServiceName,
            "Y Agent LLM bridge - LLM-backed skills for the paired Y Communicator sessions.")
Invoke-Sc @("failure", $ServiceName, "reset=", "86400", "actions=", "restart/5000/restart/5000/restart/5000")
Invoke-Sc @("failureflag", $ServiceName, "1")

$serviceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName"
$serviceEnvironment = @(
    "YAGENTD_PLUGIN_SOCKET=$pluginSocket",
    "Y_LLM_BRIDGE_LOG_DIR=$logDir"
)
New-ItemProperty -Path $serviceKey -Name "Environment" -PropertyType MultiString `
    -Value $serviceEnvironment -Force | Out-Null

# ---------------------------------------------------------------------------
# 3. Directories and their ACLs; the plugin socket admits the service.
# ---------------------------------------------------------------------------
Write-Log "config  -> $dataDir"
Set-PrivateDirectory -Path $dataDir -ServiceAccount $serviceAccount
Write-Log "logs    -> $logDir"
Set-PrivateDirectory -Path $logDir -ServiceAccount $serviceAccount -ReadAccounts @($CliUser)
Write-Log "socket  -> $pluginSocketDir (+ $serviceAccount)"
Grant-ConnectAccess -Path $pluginSocketDir -Account $serviceAccount

# ---------------------------------------------------------------------------
# 4. Config and prompts.
# ---------------------------------------------------------------------------
if ($Config) {
    if (Test-Path -LiteralPath $configPath) {
        Copy-Item -Force -LiteralPath $configPath -Destination "$configPath.bak"
        Write-Warn "existing config backed up to $configPath.bak"
    }
    Copy-Item -Force -LiteralPath $Config -Destination $configPath
    Write-Log "installed config from $Config"
} elseif (-not (Test-Path -LiteralPath $configPath)) {
    if (-not (Test-Path -LiteralPath $exampleConfig)) { Stop-Install "missing $exampleConfig" }
    Copy-Item -LiteralPath $exampleConfig -Destination $configPath
    Write-Log "seeded config from $exampleConfig"
} else {
    Write-Log "keeping the installed config $configPath"
}

$cfg = Get-Content -LiteralPath $configPath -Raw -Encoding UTF8 | ConvertFrom-Json
$changed = $false
if ($Token) {
    $cfg | Add-Member -NotePropertyName token -NotePropertyValue $Token -Force
    $cfg | Add-Member -NotePropertyName id -NotePropertyValue $PluginId -Force
    $changed = $true
}
if ($LlmUrl -or $LlmModel) {
    if (-not ($cfg.PSObject.Properties.Name -contains "llm_server")) {
        $cfg | Add-Member -NotePropertyName llm_server -NotePropertyValue ([pscustomobject]@{})
    }
    if ($LlmUrl) { $cfg.llm_server | Add-Member -NotePropertyName base_url -NotePropertyValue $LlmUrl -Force }
    if ($LlmModel) { $cfg.llm_server | Add-Member -NotePropertyName default_model -NotePropertyValue $LlmModel -Force }
    $changed = $true
}
if ($changed) {
    Write-Utf8File $configPath ($cfg | ConvertTo-Json -Depth 64)
    Write-Log "updated $configPath"
}
Grant-FileEditAccess -Path $configPath -Account $CliUser

if ($Prompts) {
    Copy-Item -Force -LiteralPath $Prompts -Destination $promptsPath
    Write-Log "installed prompts from $Prompts"
} elseif (-not (Test-Path -LiteralPath $promptsPath) -and (Test-Path -LiteralPath $examplePrompts)) {
    Copy-Item -LiteralPath $examplePrompts -Destination $promptsPath
    Write-Log "seeded prompts from $examplePrompts"
}

# ---------------------------------------------------------------------------
# 5. Start.
# ---------------------------------------------------------------------------
if (-not $NoStart) {
    Write-Log "starting $ServiceName"
    Start-Service -Name $ServiceName
    Start-Sleep -Seconds 2
    $state = (Get-Service -Name $ServiceName).Status
    if ($state -eq "Running") {
        Write-Log "$ServiceName is running"
    } else {
        Write-Warn "$ServiceName is $state - see $logDir\$ServiceName.err.log"
    }
} else {
    Write-Log "installed, not started (start with: Start-Service $ServiceName)"
}

Write-Host ""
Write-Host "y-llm-bridge installed as the Windows service '$ServiceName' (account $serviceAccount)."
Write-Host ""
Write-Host "    Status :  Get-Service $ServiceName"
Write-Host "    Online :  yagent plugin list"
Write-Host "    Logs   :  Get-Content -Wait `"$logDir\$ServiceName.err.log`""
Write-Host "    Config :  $configPath   (then Restart-Service $ServiceName, elevated)"
Write-Host "    Bind   :  yagent session bind <session-id> $PluginId"
Write-Host ""
