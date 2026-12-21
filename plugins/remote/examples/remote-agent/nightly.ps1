# A scheduled task that reports to the phone through a long-running agent with
# no child process (the Windows twin of nightly.sh):
#
#   yagent run --name ops --sessions <session-id> --no-child     # once, e.g. at logon
#   schtasks /Create /SC DAILY /ST 02:00 /TN nightly `
#       /TR "powershell -NoProfile -ExecutionPolicy Bypass -File C:\path\to\nightly.ps1"
#
# `--agent ops` finds that wrapper's socket; nothing here needs a token.
$ErrorActionPreference = 'Stop'

$failures = 0
# ... run the nightly suite here and count failures ...

if ($failures -gt 0) {
    yagent notify "Nightly run finished: $failures failure(s)" --agent ops --priority high
    # Ask before doing something about it. Exit 0 = answered (read "selected").
    $answer = yagent ask "Re-run the failed tests now?" --agent ops --timeout 600 `
        --option rerun=Re-run --option skip=Leave it
    if ($LASTEXITCODE -eq 0 -and $answer -match '"selected":\["rerun"\]') {
        Write-Output 're-running failed tests'
    }
} else {
    yagent notify "Nightly run finished: all green" --agent ops --priority low
}
