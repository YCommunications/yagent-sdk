<#
.SYNOPSIS
    Install y-agent-receptacle (the Vault's capability router) on Windows.

.DESCRIPTION
    The Windows counterpart of scripts/install.sh --system plus the handler
    wiring of register.sh. Needs an elevated PowerShell ("Run as
    administrator") and an installed daemon for the Vault - by default the
    second instance yagentd-vault (agent\scripts\install-windows.ps1
    -ServiceName yagentd-vault). Idempotent: run it again to upgrade - it
    stops the receptacle, replaces the binary and the handlers, keeps the
    installed config (unless -Config gives a new one) and starts it again.

    The receptacle starts the MCP handlers as child processes, from their own
    Python virtualenvs. A virtualenv on Windows loads its base interpreter
    from where Python was installed - usually per user, under the profile -
    which a service's virtual account cannot read. So, like y-news, the
    receptacle runs as a scheduled task (\Y-agent\y-agent-receptacle) that
    starts at boot, before anyone logs on, and is restarted when it fails. It
    runs as -RunAsUser (default: you) without storing a password (logon type
    S4U): the account whose Python built the virtualenvs.

      Binary    %ProgramFiles%\Y-agent\bin\y-agent-receptacle.exe
      Handlers  %ProgramFiles%\Y-agent\handlers\<name>_mcp\     each with .venv\
      Config    %ProgramData%\Y-agent\y-agent-receptacle\config.json
                (the plugin token; the handlers' API keys if you add any)
                ...\handlers.d\<name>   a directory junction per handler
                ...\alerts.db           watches and fired alerts
      Logs      %ProgramData%\Y-agent\y-agent-receptacle\logs\y-agent-receptacle.err.log

    The config directory admits -RunAsUser and Administrators only. The
    account is added to the daemon's plugin socket directory, which is how
    the receptacle may connect to it.

    The plugin token: -Token, or the one already in the installed config, or
    - when neither exists - a fresh one provisioned through the daemon
    (yagent plugin register, or token rotate when the plugin is known).

    A task has no "reload" control: after editing the config or handlers.d,
    restart it (Stop-ScheduledTask, then Start-ScheduledTask).

.PARAMETER DaemonService
    The yagentd service the receptacle connects to. Default: yagentd-vault.

.PARAMETER PluginId
    The plugin id registered with the daemon. Default: y-agent-receptacle.

.PARAMETER BuildDir
    Directory holding y-agent-receptacle.exe. Default:
    plugins\agent_receptacle\build in the source tree, or <package>\bin in an
    SDK archive.

.PARAMETER Config
    A complete config.json to install (install-vault.py writes one). The
    installed one, if any, is kept as config.json.bak. Without it an
    installed config is kept, and a first install writes a small one: echo,
    plus mcp.call over the wired handlers (and alerts when watch_eval is one).

.PARAMETER Token
    The plugin token (from yagent plugin register). Written into the config.

.PARAMETER Handlers
    Which of the example handlers to install and link into handlers.d, comma
    separated: market, news, forecast, correlate, watch_eval (or "all", or
    "none" to unlink them all). Default: leave handlers.d as it is.

.PARAMETER Python
    The interpreter that builds the handler virtualenvs (3.11+). Default: the
    newest of 3.13, 3.12, 3.11, 3.14 the py launcher knows, then `python`.

.PARAMETER RebuildVenvs
    Recreate the handler virtualenvs. Every run already updates their packages.

.PARAMETER RunAsUser
    The account the task runs as. Default: whoever runs this.

.PARAMETER NoStart
    Install and enable, but do not start it now.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File plugins\agent_receptacle\scripts\install-windows.ps1 -Handlers all
#>
[CmdletBinding()]
param(
    [string]$DaemonService = "yagentd-vault",
    [string]$PluginId = "y-agent-receptacle",
    [string]$BuildDir = "",
    [string]$Config = "",
    [string]$Token = "",
    [string]$Handlers = "",
    [string]$Python = "",
    [switch]$RebuildVenvs,
    [string]$RunAsUser = "",
    [switch]$NoStart
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

# The daemon's helpers: agent\scripts in the source tree and in the package.
$recepDir = Split-Path -Parent $PSScriptRoot
$common = Join-Path (Split-Path -Parent (Split-Path -Parent $recepDir)) "agent\scripts\_common.ps1"
if (-not (Test-Path -LiteralPath $common)) {
    Write-Host "[install] missing $common (agent\scripts of the same tree or package)" -ForegroundColor Red
    exit 1
}
. $common

Assert-Elevated
Assert-ServiceName $DaemonService
if (-not $RunAsUser) { $RunAsUser = [Security.Principal.WindowsIdentity]::GetCurrent().Name }

# The example pack, in the order install-vault.py wires it.
$AllHandlers = @("market", "news", "forecast", "correlate", "watch_eval")
$TaskPath = "\Y-agent\"
$TaskName = "y-agent-receptacle"

# ---------------------------------------------------------------------------
# Resolve everything first, so a mistake fails before anything is changed.
# ---------------------------------------------------------------------------
$layout = Get-YAgentLayout -ServiceName $DaemonService
$daemonSocket = $layout.Socket
$pluginSocket = $layout.PluginSocket
$daemonKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$DaemonService"
if (-not (Test-Path -LiteralPath $daemonKey)) {
    Stop-Install ("the daemon service '$DaemonService' is not installed. Install it first: " +
        "agent\scripts\install-windows.ps1 -ServiceName $DaemonService (or install-vault.py)")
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
    $candidates += (Join-Path $recepDir "build")
    $candidates += (Join-Path (Split-Path -Parent (Split-Path -Parent $recepDir)) "bin")
}
$sourceExe = $null
foreach ($dir in $candidates) {
    $exe = Join-Path $dir "y-agent-receptacle.exe"
    if (Test-Path -LiteralPath $exe) { $sourceExe = (Resolve-Path -LiteralPath $exe).Path; break }
}
if (-not $sourceExe) {
    Stop-Install ("y-agent-receptacle.exe not found in: " + ($candidates -join ", ") +
        "  (build first: build.bat, or cmake --build --preset windows-<arch>)")
}
Write-Log "binary from $sourceExe"
if ($Config -and -not (Test-Path -LiteralPath $Config)) { Stop-Install "no such file: $Config" }

$dataDir = Join-Path $layout.Root $PluginId
$logDir = Join-Path $dataDir "logs"
$configPath = Join-Path $dataDir "config.json"
$handlersD = Join-Path $dataDir "handlers.d"
$statePath = Join-Path $dataDir "install-state.json"
$alertsDb = Join-Path $dataDir "alerts.db"
$binExe = Join-Path $layout.BinDir "y-agent-receptacle.exe"
$yagentExe = Join-Path $layout.BinDir "yagent.exe"
$handlerRoot = Join-Path $layout.InstallDir "handlers"
$sourceHandlers = Join-Path $recepDir "handlers"

# The handlers asked for.
$wanted = $null   # $null: leave handlers.d alone
if ($Handlers) {
    $wanted = @()
    foreach ($item in ($Handlers -split ",")) {
        $slug = $item.Trim().ToLowerInvariant()
        if (-not $slug) { continue }
        if ($slug -eq "all") { $wanted = $AllHandlers; break }
        if ($slug -eq "none") { $wanted = @(); break }
        if ($AllHandlers -notcontains $slug) {
            Stop-Install "unknown handler '$slug' (choose from: $($AllHandlers -join ', '), all, none)"
        }
        if ($wanted -notcontains $slug) { $wanted += $slug }
    }
}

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

# A fresh token through the daemon: register the plugin, or rotate the token
# of one that is already known.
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
        Write-Log "provisioning '$PluginId' with $DaemonService"
        $result = Invoke-Yagent @("plugin", "register", $PluginId, "--desc", "y-agent-receptacle (capability envelope router)")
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

# Python 3.11+ with venv, for the handlers. The newest wheels-complete
# versions first: a release newer than its dependencies' wheels would build
# them from source.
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
if ($wanted -and $wanted.Count -gt 0) {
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
            Stop-Install ("no Python 3.11+ found for the handler virtualenvs. Install one " +
                "(winget install Python.Python.3.13) and run this again, or pass -Python <path to python.exe>")
        }
    }
    Write-Log "handlers: Python $($found.Version) ($($found.Path))"
    foreach ($slug in $wanted) {
        $manifest = Join-Path $sourceHandlers "${slug}_mcp\handler.json"
        if (-not (Test-Path -LiteralPath $manifest)) { Stop-Install "missing $manifest" }
    }
}

# The token, before anything changes: the one given, else the one in the
# config that will be installed, else a fresh one from the daemon (which must
# be running for that).
if (-not $Token) {
    $tokenSource = ""
    if ($Config) { $tokenSource = $Config }
    elseif (Test-Path -LiteralPath $configPath) { $tokenSource = $configPath }
    $existingToken = ""
    if ($tokenSource) {
        $doc = Get-Content -LiteralPath $tokenSource -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($doc.PSObject.Properties.Name -contains "token") { $existingToken = [string]$doc.token }
    }
    if (-not $existingToken -or $existingToken -match "REPLACE_ME|<token") {
        $Token = New-PluginToken
    }
}

# ---------------------------------------------------------------------------
# 1. Stop a running instance (upgrade), then stage the binary.
# ---------------------------------------------------------------------------
function Stop-Receptacle {
    $task = Get-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($task -and $task.State -eq "Running") {
        Write-Log "stopping the $TaskName task"
        Stop-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    }
    # The handlers die with it (a job object); wait until the binary is free.
    for ($i = 0; $i -lt 20; $i++) {
        $left = @(Get-CimInstance Win32_Process -Filter "Name='y-agent-receptacle.exe'" |
                Where-Object { $_.ExecutablePath -and $_.ExecutablePath -ieq $binExe })
        if ($left.Count -eq 0) { return }
        if ($i -eq 10) { $left | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue } }
        Start-Sleep -Milliseconds 500
    }
}
Stop-Receptacle

Write-Log "installing binary -> $binExe"
Install-Binary $sourceExe $binExe | Out-Null

# ---------------------------------------------------------------------------
# 2. Directories and their ACLs; the plugin socket admits the account.
# ---------------------------------------------------------------------------
# Whether the account had the socket directory before (the daemon's CLI user
# does): the uninstaller then leaves it there.
$priorState = $null
if (Test-Path -LiteralPath $statePath) {
    try { $priorState = Get-Content -LiteralPath $statePath -Raw -Encoding UTF8 | ConvertFrom-Json } catch { }
}
try { $runAsSid = Get-AccountSid $RunAsUser } catch { Stop-Install "no such account: $RunAsUser" }
$alreadyGranted = $false
foreach ($name in @(Get-GrantedAccounts -Path $pluginSocketDir)) {
    try { if ((Get-AccountSid $name) -eq $runAsSid) { $alreadyGranted = $true } } catch { }
}
$weGranted = $false
if ($priorState -and ($priorState.PSObject.Properties.Name -contains "granted_socket_access")) {
    $weGranted = [bool]$priorState.granted_socket_access
}
if (-not $alreadyGranted) { $weGranted = $true }

Write-Log "config  -> $dataDir (account: $RunAsUser)"
Set-PrivateDirectory -Path $dataDir -ServiceAccount $RunAsUser
New-Item -ItemType Directory -Force -Path $logDir, $handlersD | Out-Null
Write-Log "socket  -> $pluginSocketDir (+ $RunAsUser)"
Grant-ConnectAccess -Path $pluginSocketDir -Account $RunAsUser

# ---------------------------------------------------------------------------
# 3. The handlers: a copy of each under %ProgramFiles%, its virtualenv, and a
#    junction to it in handlers.d (a symlink would need a privilege).
# ---------------------------------------------------------------------------
function Get-ManifestValue([string]$Manifest, [string]$Key) {
    $doc = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($doc.PSObject.Properties.Name -contains $Key) { return [string]$doc.$Key }
    return ""
}

# Where a handlers.d entry points: the junction's target, "" for a real
# directory, $null when there is nothing.
function Get-LinkTarget([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if (-not $item) { return $null }
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        $target = @($item.Target)
        if ($target.Count -gt 0 -and $target[0]) { return [string]$target[0] }
        return "?"
    }
    return ""
}

function Remove-Link([string]$Path) {
    # cmd's rmdir removes the junction only, never what it points to.
    & cmd.exe /d /c "rmdir `"$Path`"" | Out-Null
}

function Copy-HandlerTree([string]$From, [string]$To) {
    New-Item -ItemType Directory -Force -Path $To | Out-Null
    # Replace everything but the virtualenv.
    Get-ChildItem -LiteralPath $To -Force | Where-Object { $_.Name -ne ".venv" } |
        Remove-Item -Recurse -Force
    Get-ChildItem -LiteralPath $From -Force |
        Where-Object { $_.Name -ne ".venv" -and $_.Name -ne "__pycache__" -and $_.Name -ne ".pytest_cache" } |
        ForEach-Object { Copy-Item -Recurse -Force -LiteralPath $_.FullName -Destination $To }
    Get-ChildItem -LiteralPath $To -Recurse -Directory -Filter "__pycache__" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -notlike "*\.venv\*" } | Remove-Item -Recurse -Force
}

$wired = @()
if ($null -ne $wanted) {
    New-Item -ItemType Directory -Force -Path $handlerRoot | Out-Null
    foreach ($slug in $AllHandlers) {
        $source = Join-Path $sourceHandlers "${slug}_mcp"
        $target = Join-Path $handlerRoot "${slug}_mcp"
        $manifest = Join-Path $source "handler.json"
        $name = $slug
        if (Test-Path -LiteralPath $manifest) {
            $n = Get-ManifestValue $manifest "name"
            if ($n) { $name = $n }
        }
        $link = Join-Path $handlersD $name
        $current = Get-LinkTarget $link

        # Every handler's code is installed, selected or not: they import
        # each other from beside themselves (watch_eval and correlate put
        # market_mcp and news_mcp on sys.path, forecast those and
        # correlate_mcp). Only the selected ones get a virtualenv and a link.
        if (Test-Path -LiteralPath $source) {
            Copy-HandlerTree $source $target
        }

        if ($wanted -notcontains $slug) {
            # Unlink only what this installer would have linked.
            if ($current -and ($current -ieq $target)) {
                Remove-Link $link
                Write-Log "handlers.d\${name}: unlinked (not selected)"
            }
            continue
        }

        Write-Log "handler $slug -> $target"
        # Creates or updates the virtualenv; the macOS and Linux installers run
        # the same script.
        $setup = @((Join-Path $sourceHandlers "setup_handler.py"), $target)
        if ($RebuildVenvs) { $setup += "--rebuild" }
        & $found.Path @setup
        if ($LASTEXITCODE -ne 0) {
            # Leave nothing half-wired: a manifest whose venv cannot import
            # mcp fails that server on every call.
            if ($current -and ($current -ieq $target)) { Remove-Link $link }
            Write-Warn "  $slug skipped"
            continue
        }

        if ($null -eq $current) {
            New-Item -ItemType Junction -Path $link -Target $target | Out-Null
            Write-Log "  handlers.d\$name -> $target"
        } elseif ($current -eq "") {
            Write-Warn "  handlers.d\$name is a real directory - leaving it alone"
            continue
        } elseif ($current -ine $target) {
            Remove-Link $link
            New-Item -ItemType Junction -Path $link -Target $target | Out-Null
            Write-Log "  handlers.d\$name -> $target (was -> $current)"
        }
        $wired += $name
    }
    if ($wanted.Count -gt 0) {
        if ($wired.Count -gt 0) { Write-Log "handlers wired: $($wired -join ', ')" }
        else { Write-Warn "no handler could be wired - the receptacle will answer echo only" }
    }
}

# ---------------------------------------------------------------------------
# 4. Config.
# ---------------------------------------------------------------------------
if ($Config) {
    if (Test-Path -LiteralPath $configPath) {
        Copy-Item -Force -LiteralPath $configPath -Destination "$configPath.bak"
        Write-Warn "existing config backed up to $configPath.bak"
    }
    Copy-Item -Force -LiteralPath $Config -Destination $configPath
    Write-Log "installed config from $Config"
} elseif (-not (Test-Path -LiteralPath $configPath)) {
    # A first install without a config: echo, and mcp.call over whatever
    # handlers.d holds. install-vault.py writes the full Vault profile.
    $linked = @(Get-ChildItem -LiteralPath $handlersD -Force -ErrorAction SilentlyContinue |
            ForEach-Object { $_.Name })
    $defaultServer = ""
    if ($linked.Count -gt 0) { $defaultServer = $linked[0] }
    $seed = [ordered]@{
        id = $PluginId
        token = ""
        daemon_socket = $pluginSocket
        logging = [ordered]@{ level = "info" }
        policy = [ordered]@{
            global_tool_ceiling = @()
            always_require_approval = @("shell.request", "payment.intent")
            approval_ttl_seconds = 600
            max_pending = 256
        }
        allowed_passthrough_vars = @("FORECAST_BACKEND", "WATCH_EVAL_MCP_OFFLINE")
        capabilities = [ordered]@{
            echo = [ordered]@{ enabled = $true }
            custom = [ordered]@{ enabled = $false }
            alerts = [ordered]@{
                enabled = ($linked -contains "watch_eval")
                db_path = $alertsDb
                evaluator_server = "watch_eval"
                evaluator_tool = "evaluate_watches"
                eval_interval_seconds = 30
            }
            "mcp.call" = [ordered]@{
                enabled = ($linked.Count -gt 0)
                default_server = $defaultServer
                enable_wrappers = ($linked.Count -gt 0)
                call_timeout_seconds = 600
                max_result_bytes = 1048576
                servers = @()
            }
        }
    }
    Write-Utf8File $configPath ($seed | ConvertTo-Json -Depth 32)
    Write-Log "wrote a first config $configPath"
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
# Always this daemon's plugin socket: on a machine with two daemons "auto"
# could pick the Analyst's.
$haveSocket = ""
if ($cfg.PSObject.Properties.Name -contains "daemon_socket") { $haveSocket = [string]$cfg.daemon_socket }
if ($haveSocket -ne $pluginSocket) {
    $cfg | Add-Member -NotePropertyName daemon_socket -NotePropertyValue $pluginSocket -Force
    $changed = $true
}
if ($changed) {
    Write-Utf8File $configPath ($cfg | ConvertTo-Json -Depth 64)
    Write-Log "updated $configPath"
}

# What the uninstaller needs to know.
Write-Utf8File $statePath ((@{
            run_as_user = $RunAsUser
            daemon_service = $DaemonService
            granted_socket_access = $weGranted
        }) | ConvertTo-Json)

# ---------------------------------------------------------------------------
# 5. The scheduled task: at boot, as $RunAsUser without a stored password,
#    no time limit, restarted after a failure.
# ---------------------------------------------------------------------------
$arguments = "--config `"$configPath`" --log-dir `"$logDir`""
$action = New-ScheduledTaskAction -Execute $binExe -Argument $arguments -WorkingDirectory $dataDir
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId $RunAsUser -LogonType S4U -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) `
    -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName -Action $action -Trigger $trigger `
    -Principal $principal -Settings $settings -Force `
    -Description "Y-agent Vault capability router ($PluginId on $DaemonService)" | Out-Null
Write-Log "registered the scheduled task $TaskPath$TaskName (runs as $RunAsUser at boot)"

if (-not $NoStart) {
    Start-ScheduledTask -TaskPath $TaskPath -TaskName $TaskName
    Write-Log "started; waiting for it to register with $DaemonService"
    $online = $false
    for ($i = 0; $i -lt 60; $i++) {
        $show = Invoke-Yagent @("plugin", "show", $PluginId)
        if ($show.Code -eq 0 -and $show.Output -match "(?m)^online:\s+yes") { $online = $true; break }
        Start-Sleep -Seconds 1
    }
    if ($online) { Write-Log "$PluginId is online" }
    else { Write-Warn "$PluginId has not registered yet - see $logDir\y-agent-receptacle.err.log" }
}

Write-Host ""
Write-Host "y-agent-receptacle installed: scheduled task $TaskPath$TaskName, account $RunAsUser, daemon $DaemonService."
Write-Host ""
Write-Host "    Status  :  Get-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName"
Write-Host "    Restart :  Stop-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName; Start-ScheduledTask -TaskPath '$TaskPath' -TaskName $TaskName   (elevated)"
Write-Host "    Online  :  `$env:YAGENT_SOCKET='$daemonSocket'; yagent plugin show $PluginId"
Write-Host "    Logs    :  Get-Content -Wait `"$logDir\y-agent-receptacle.err.log`""
Write-Host "    Config  :  $configPath   (elevated to edit; then restart the task)"
Write-Host "    Bind    :  yagent session bind <session-id> $PluginId   (with YAGENT_SOCKET as above)"
Write-Host ""
