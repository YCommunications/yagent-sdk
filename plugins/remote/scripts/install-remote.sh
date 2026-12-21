#!/usr/bin/env bash
#
# Run a Y Remote agent (`yagent run ... -- bash -l`) as a systemd service, so it
# starts at boot and comes back when its program exits.
#
# yagentd must already be installed as a service (install.py, or
# agent/scripts/install-linux.sh). This script reads that unit for the account,
# the binaries and the CLI socket, asks which session the agent talks to (pair
# a new phone now, or the id of an existing session), and writes one unit per
# agent: y-run-<name>.service. Re-run it to change the settings.
#
# Usage:
#   sudo ./install-remote.sh --system                    # /shell: bash -l; asks for the session
#   sudo ./install-remote.sh --system --name box --sessions 1a2b3c4d
#   sudo ./install-remote.sh --system --name claude --profile claude --new-session -- claude
#   ./install-remote.sh                                  # a per-user yagentd (systemctl --user)
#   sudo ./install-remote.sh --system --sessions 1a2b3c4d --dry-run   # print the unit only
#   sudo ./install-remote.sh --system --uninstall --name box
#
# Options:
#   --system               yagentd is a system service (what install.py sets up); needs root
#   --name NAME            agent name, /NAME on the phone (default: shell)
#   --sessions IDS         use existing sessions: comma-separated ids or unique
#                          prefixes (yagent session list)
#   --new-session          pair a new phone for this agent (a QR code to scan)
#                          Without either, the script asks; without a terminal
#                          to ask on, one of them is required.
#   --session-name NAME    the new session's name, shown on the phone
#                          (default: "<hostname> <agent name>")
#   --session-expires SECS the new session's lifetime (default: 31536000, one
#                          year; yagentd's own default is 30 days)
#   --ascii-qr             draw the QR code in plain ASCII (minimal consoles)
#   --profile NAME|PATH    y-run profile (default: shell)
#   --mode MODE            mirror | approve | prompt | keys (default: prompt)
#   --allow-kill           let the phone /kill the program
#   --run-arg ARG          pass ARG on to `yagent run`; repeatable
#                          (--run-arg --strict-context, --run-arg --cols --run-arg 100)
#   --workdir DIR          start the program in DIR (default: the account's home)
#   --restart-with-daemon  start a fresh program whenever yagentd restarts; by
#                          default the program keeps running and the phone sends
#                          /NAME /resume after a daemon restart
#   --yagentd-service NAME the yagentd unit to attach to (default: yagentd)
#   --no-start             install and enable, but do not start now
#   --dry-run              print the unit instead of installing it
#   --uninstall            stop, disable and remove y-run-NAME.service
#   -- COMMAND [ARGS...]   the program (default: bash -l)
#
# The agent runs as yagentd's account: the daemon's sockets are 0600. In prompt
# or keys mode a shell gives the paired phone any command as that account, and
# a service keeps that open across reboots.
set -euo pipefail

log()  { printf '\033[1;34m[install-remote]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[install-remote]\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31m[install-remote]\033[0m %s\n' "$*" >&2; exit 1; }
show_help() { sed -n '3,/^set -euo/p' "$0" | sed '$d'; }

install_mode="user"
name="shell"
sessions=""
new_session=0
session_name=""
# A boot service outlives yagentd's 30-day default, and sessions are not renewed.
session_expires=31536000
ascii_qr=0
profile="shell"
mode="prompt"
allow_kill=0
run_args=()
workdir=""
with_daemon=0
yagentd_service="yagentd"
start_service=1
dry_run=0
uninstall=0
program=()

need() { [[ $# -ge 2 && -n "$2" ]] || die "missing value for $1"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --system)              install_mode="system";            shift ;;
        --name)                need "$@"; name="$2";             shift 2 ;;
        --sessions)            need "$@"; sessions="$2";         shift 2 ;;
        --new-session)         new_session=1;                    shift ;;
        --session-name)        need "$@"; session_name="$2";     shift 2 ;;
        --session-expires)     need "$@"; session_expires="$2";  shift 2 ;;
        --ascii-qr)            ascii_qr=1;                       shift ;;
        --profile)             need "$@"; profile="$2";          shift 2 ;;
        --mode)                need "$@"; mode="$2";             shift 2 ;;
        --allow-kill)          allow_kill=1;                     shift ;;
        --run-arg)             need "$@"; run_args+=("$2");      shift 2 ;;
        --workdir)             need "$@"; workdir="$2";          shift 2 ;;
        --restart-with-daemon) with_daemon=1;                    shift ;;
        --yagentd-service)     need "$@"; yagentd_service="$2";  shift 2 ;;
        --no-start)            start_service=0;                  shift ;;
        --dry-run)             dry_run=1;                        shift ;;
        --uninstall)           uninstall=1;                      shift ;;
        --)                    shift; program=("$@");            break ;;
        -h|--help)             show_help; exit 0 ;;
        *)                     die "unknown arg: $1 (the program goes after --)" ;;
    esac
done
[[ ${#program[@]} -gt 0 ]] || program=(bash -l)
[[ -z "${sessions}" || ${new_session} -eq 0 ]] || die "--sessions and --new-session exclude each other"
[[ "${session_expires}" =~ ^[1-9][0-9]*$ ]] || die "--session-expires takes a number of seconds"
[[ -n "${session_name}" ]] || session_name="$(hostname -s 2>/dev/null || hostname) ${name}"

# The daemon's rule for stream agent names (stream_agents.cpp).
name_re='^[a-z0-9][a-z0-9_-]{0,31}$'
[[ "${name}" =~ ${name_re} ]] ||
    die "--name ${name}: 1-32 lowercase letters, digits, '-' or '_', starting with a letter or digit"
case "${name}" in
    help|skills|whoami|bind|unbind|agents) die "--name ${name} is a daemon command; pick another name" ;;
esac
case "${mode}" in
    mirror|approve|prompt|keys) ;;
    *) die "--mode ${mode}: use mirror, approve, prompt or keys" ;;
esac
[[ "${yagentd_service}" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || die "invalid --yagentd-service ${yagentd_service}"
if [[ ${dry_run} -eq 0 ]]; then
    [[ "$(uname -s)" == "Linux" ]] || die "this script sets up systemd services (Linux); --dry-run only prints the unit"
fi

unit_name="y-run-${name}.service"
system_unit_dir="/etc/systemd/system"
user_unit_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"

if [[ "${install_mode}" == "system" ]]; then
    [[ ${EUID} -eq 0 || ${dry_run} -eq 1 ]] || die "--system requires root; re-run with sudo"
    unit_dir="${system_unit_dir}"
    wanted_by="multi-user.target"
    ctl() { systemctl "$@"; }
    ctl_text="systemctl"
    journal_text="journalctl"
    sudo_text="sudo "
    mode_flag=" --system"
else
    [[ ${EUID} -ne 0 ]] || die "a system install needs --system; without it, run as the account yagentd runs as"
    unit_dir="${user_unit_dir}"
    wanted_by="default.target"
    ctl() { systemctl --user "$@"; }
    ctl_text="systemctl --user"
    journal_text="journalctl --user"
    sudo_text=""
    mode_flag=""
fi
unit_path="${unit_dir}/${unit_name}"

# ---------------------------------------------------------------------------
# --uninstall: the unit only. agent.<name> stays provisioned with yagentd, and
# a manual `yagent run --name <name>` keeps working.
# ---------------------------------------------------------------------------
if [[ ${uninstall} -eq 1 ]]; then
    command -v systemctl >/dev/null || die "systemctl not found — systemd is required"
    if [[ ! -f "${unit_path}" ]]; then
        other="${user_unit_dir}/${unit_name}"
        [[ "${install_mode}" == "user" ]] && other="${system_unit_dir}/${unit_name}"
        [[ -f "${other}" ]] && die "${unit_name} is installed at ${other}; re-run $( [[ "${install_mode}" == "user" ]] && echo "with sudo and --system" || echo "without sudo and --system" )"
        log "not installed: ${unit_path}"
        exit 0
    fi
    ctl disable --now "${unit_name}" >/dev/null 2>&1 || true
    ctl reset-failed "${unit_name}" >/dev/null 2>&1 || true
    rm -f "${unit_path}"
    ctl daemon-reload
    log "removed ${unit_path}"
    exit 0
fi

# ---------------------------------------------------------------------------
# 1. What yagentd's unit says: the account, the binaries, the CLI socket.
# ---------------------------------------------------------------------------
yagentd_unit="${unit_dir}/${yagentd_service}.service"
if [[ ! -f "${yagentd_unit}" ]]; then
    if [[ "${install_mode}" == "user" && -f "${system_unit_dir}/${yagentd_service}.service" ]]; then
        die "${yagentd_service} is a system service; re-run with sudo and --system"
    fi
    if [[ "${install_mode}" == "system" && -f "${user_unit_dir}/${yagentd_service}.service" ]]; then
        die "${yagentd_service} is a per-user service; re-run without sudo and --system"
    fi
    die "no ${yagentd_unit} — install yagentd first (install.py, or agent/scripts/install-linux.sh${mode_flag})"
fi

unit_value() { sed -n "s/^$1=//p" "${yagentd_unit}" | tail -n 1; }

if [[ "${install_mode}" == "system" ]]; then
    account="$(unit_value User)"
    [[ -n "${account}" ]] || account="root"
    id -u "${account}" >/dev/null 2>&1 || die "${yagentd_unit} runs as ${account}, which does not exist here"
else
    account="$(id -un)"
fi

exec_start="$(unit_value ExecStart)"
exec_start="${exec_start%% *}"
exec_start="${exec_start#[-@:+!]}"
[[ "${exec_start}" == /* ]] || die "cannot read the yagentd binary from ExecStart= in ${yagentd_unit}"
bin_dir="$(dirname "${exec_start}")"
yagent_bin="${bin_dir}/yagent"
yrun_bin="${bin_dir}/y-run"
[[ -x "${yagent_bin}" ]] || die "missing ${yagent_bin} (beside ${exec_start}); reinstall yagentd"
[[ -x "${yrun_bin}" ]] ||
    die "missing ${yrun_bin}: the yagentd installer puts y-run beside yagent — build plugins/remote and reinstall"

socket="$(sed -n 's/^Environment="\{0,1\}YAGENTD_SOCKET=\([^"]*\)"\{0,1\}[[:space:]]*$/\1/p' "${yagentd_unit}" | tail -n 1)"
[[ -n "${socket}" ]] || die "no YAGENTD_SOCKET in ${yagentd_unit}; reinstall yagentd"

# Values written into the unit verbatim (Environment=, WorkingDirectory=).
plain_value() {
    case "$2" in
        *[%\$\"\\\'[:space:]]*) die "$1 cannot contain spaces, quotes, '%', '\$' or '\\': $2" ;;
    esac
}
plain_value "the yagentd socket" "${socket}"

# The daemon's sockets are 0600: talk to it as its own account.
as_account() {
    if [[ ${EUID} -eq 0 && "${account}" != "root" ]]; then
        runuser -u "${account}" -- "$@"
    else
        "$@"
    fi
}

# ---------------------------------------------------------------------------
# 2. Check the profile as the account (per-user profiles live in its home).
# ---------------------------------------------------------------------------
if [[ "${profile}" == */* || "${profile}" == *.json ]]; then
    [[ -f "${profile}" ]] || die "--profile ${profile}: no such file"
    profile="$(cd "$(dirname "${profile}")" && pwd)/$(basename "${profile}")"
fi
if ! out="$(as_account "${yrun_bin}" check-profile "${profile}" 2>&1)"; then
    die "y-run rejects --profile ${profile}: $(printf '%s' "${out}" | head -n 3)"
fi

# ---------------------------------------------------------------------------
# 3. The program and where it starts. Checked before the session question, so
#    no phone is paired for an install that then fails.
# ---------------------------------------------------------------------------
if [[ -n "${workdir}" ]]; then
    [[ "${workdir}" == /* ]] || die "--workdir must be an absolute path"
    plain_value "--workdir" "${workdir}"
    [[ -d "${workdir}" ]] || warn "--workdir ${workdir} does not exist yet; the service fails until it does"
else
    workdir="~"
fi
if [[ "${program[0]}" == */* ]]; then
    [[ -x "${program[0]}" ]] || warn "${program[0]} is not executable here"
elif ! command -v "${program[0]}" >/dev/null 2>&1; then
    warn "${program[0]} is not on this shell's PATH; the service looks it up in systemd's PATH"
fi
for w in ${run_args[@]+"${run_args[@]}"} "${program[@]}"; do
    case "${w}" in *$'\n'*) die "a newline cannot go into a unit file: ${w}" ;; esac
done

# ---------------------------------------------------------------------------
# 4. The session: an existing one (--sessions, or an id typed at the question)
#    or a phone paired now (--new-session, or "n"). The unit gets full ids, so
#    a later session cannot make a prefix ambiguous.
# ---------------------------------------------------------------------------
yagent_as_account() { as_account env "YAGENT_SOCKET=${socket}" "${yagent_bin}" "$@"; }

# `session list` as rows of "<id> <phase> <expires>". A listed row is
# "<id>  <name>  <phase>  <peer>  <expires>", and only the name holds spaces.
list_sessions() {
    reachable=1
    listing="$(yagent_as_account session list 2>&1)" || reachable=0
    rows="$(printf '%s\n' "${listing}" |
        awk 'length($1) == 32 && $1 ~ /^[0-9a-f]+$/ && NF >= 5 { print $1, $(NF-2), $NF }')"
}

# The row a unique id prefix names; returns 1 with the reason on stderr.
match_session() {
    local want="$1" matches count
    if [[ ! "${want}" =~ ^[0-9a-f]{1,32}$ ]]; then
        warn "'${want}' is not a session id (lowercase hex)"
        return 1
    fi
    matches="$(printf '%s\n' "${rows}" | awk -v p="${want}" 'index($1, p) == 1')"
    count="$(printf '%s' "${matches}" | grep -c . || true)"
    if [[ "${count}" -eq 0 ]]; then
        warn "no session matches '${want}'"
        return 1
    fi
    if [[ "${count}" -gt 1 ]]; then
        warn "'${want}' matches ${count} sessions; type more of the id"
        return 1
    fi
    printf '%s\n' "${matches}"
}

list_sessions
if [[ -z "${sessions}" && ${new_session} -eq 0 ]]; then
    [[ -t 0 ]] ||
        die "which session? --sessions ID[,ID...] for an existing one, or --new-session to pair a phone"
    [[ ${reachable} -eq 1 ]] ||
        die "cannot list sessions at ${socket} (is ${yagentd_service} running?): ${listing}"
    echo
    echo "/${name} reaches your phone through a Y session: a chat with a paired phone."
    if [[ -n "${rows}" ]]; then
        echo "Sessions on this computer:"
        printf '%s\n' "${listing}" | sed 's/^/    /'
    else
        echo "There are no sessions on this computer yet."
    fi
    echo
    echo "    n     pair a new phone now (a QR code to scan)"
    echo "    ID    use an existing session: its id, or the first characters of it"
    while [[ -z "${sessions}" && ${new_session} -eq 0 ]]; do
        read -r -p "Session for /${name} [n or ID]: " answer || die "no answer; nothing installed"
        answer="$(printf '%s' "${answer}" | tr -d '[:space:]' | tr '[:upper:]' '[:lower:]')"
        case "${answer}" in
            "")    ;;
            n|new) new_session=1 ;;
            *)     match_session "${answer}" >/dev/null && sessions="${answer}" ;;
        esac
    done
fi

resolved=()
if [[ ${new_session} -eq 1 ]]; then
    [[ ${reachable} -eq 1 ]] ||
        die "cannot reach ${yagentd_service} at ${socket} to pair a phone (is it running?): ${listing}"
    if [[ ${dry_run} -eq 1 ]]; then
        log "dry run: a real run pairs a new phone here, as session \"${session_name}\""
        resolved=("NEW_SESSION_ID")
    else
        before="$(printf '%s\n' "${rows}" | awk '{ print $1 }')"
        echo
        log "pairing a new phone as \"${session_name}\": in Y Communicator, add a new contact and scan the QR code"
        log "Ctrl-C cancels; nothing is installed until the phone is paired"
        pair_args=(session new --name "${session_name}" --expires "${session_expires}")
        [[ ${ascii_qr} -eq 0 ]] || pair_args+=(--mode ascii)
        # Not captured: the CLI draws the QR for the real terminal's width and
        # locale, and a pipe would garble it.
        yagent_as_account "${pair_args[@]}" || die "pairing did not complete; nothing installed"
        # Identified by being new, not by name: names are not unique.
        list_sessions
        fresh=()
        while read -r sid sphase _; do
            [[ "${sphase}" == "paired" ]] || continue
            printf '%s\n' "${before}" | grep -qx "${sid}" || fresh+=("${sid}")
        done <<<"${rows}"
        [[ ${#fresh[@]} -eq 1 ]] ||
            die "paired, but ${#fresh[@]} new sessions appeared; re-run with --sessions ID (yagent session list)"
        resolved=("${fresh[0]}")
        log "paired session ${fresh[0]}"
    fi
else
    IFS=',' read -r -a wanted <<<"${sessions}"
    for want in "${wanted[@]}"; do
        want="$(printf '%s' "${want}" | tr -d '[:space:]')"
        [[ -n "${want}" ]] || continue
        if [[ ${reachable} -eq 0 ]]; then
            [[ "${want}" =~ ^[0-9a-f]{32}$ ]] ||
                die "cannot reach ${yagentd_service} at ${socket} to resolve '${want}'; pass the full 32-character id"
            warn "cannot reach ${yagentd_service} to check session ${want}; installing it unchecked"
            resolved+=("${want}")
            continue
        fi
        row="$(match_session "${want}")" || die "--sessions: the ids are in \`yagent session list\`"
        read -r id phase _ <<<"${row}"
        [[ "${phase}" == "paired" ]] || warn "session ${id:0:8} is '${phase}', not paired yet"
        resolved+=("${id}")
    done
    [[ ${#resolved[@]} -gt 0 ]] || die "--sessions is empty"
fi
sessions_csv="$(IFS=','; printf '%s' "${resolved[*]}")"

# One ExecStart= word. Quoted unless plainly safe; systemd expands '$' and '%'
# inside ExecStart=, so both are doubled, and a lone ';' would split commands.
sd_word() {
    local s="$1"
    if [[ "${s}" == ";" ]]; then
        printf '%s' '\;'
    elif [[ "${s}" =~ ^[A-Za-z0-9_@+=:,./-]+$ ]]; then
        printf '%s' "${s}"
    else
        s="$(printf '%s' "${s}" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\$/$$/g' -e 's/%/%%/g')"
        printf '"%s"' "${s}"
    fi
}
sd_words() {
    local out="" w
    for w in "$@"; do
        out+="${out:+ }$(sd_word "${w}")"
    done
    printf '%s' "${out}"
}

run_opts=(--name "${name}" --sessions "${sessions_csv}" --profile "${profile}" --mode "${mode}" --headless)
[[ ${allow_kill} -eq 0 ]] || run_opts+=(--allow-kill)
run_opts+=(${run_args[@]+"${run_args[@]}"})

program_text="${program[*]}"
[[ ${#program_text} -le 60 ]] || program_text="${program_text:0:57}..."
program_text="$(printf '%s' "${program_text}" | sed 's/%/%%/g')"

# ---------------------------------------------------------------------------
# 5. The unit.
# ---------------------------------------------------------------------------
render_unit() {
    cat <<EOF
# Y Remote agent '${name}': \`yagent run\` as a service. Rendered by
# plugins/remote/scripts/install-remote.sh; re-run it to change anything.
#
#   ${ctl_text} status ${unit_name}
#   ${journal_text} -u ${unit_name} -f
#   y-run's own log: ~${account}/.local/state/y-run/${name}.log (+ .audit.jsonl)

[Unit]
Description=Y Remote agent '${name}' (${program_text})
After=${yagentd_service}.service
EOF
    if [[ ${with_daemon} -eq 1 ]]; then
        cat <<EOF
# --restart-with-daemon: \`systemctl stop/restart ${yagentd_service}\` does the same
# to this agent (a fresh program), and starting ${yagentd_service} starts it.
Wants=${yagentd_service}.service
PartOf=${yagentd_service}.service
EOF
    else
        cat <<EOF
# Wants=, not Requires=: a yagentd restart does not reach the program, and a
# yagentd that failed once at boot does not keep it from starting. y-run
# reconnects by itself; the phone then sends /${name} /resume.
Wants=${yagentd_service}.service
EOF
    fi
    cat <<EOF

[Service]
Type=simple
EOF
    if [[ "${install_mode}" == "system" ]]; then
        echo "# yagentd's account: its sockets are 0600."
        echo "User=${account}"
    fi
    cat <<EOF
WorkingDirectory=${workdir}
Environment=YAGENT_SOCKET=${socket}
# The program runs on y-run's PTY; a service gets no terminal type or locale.
Environment=TERM=xterm-256color
Environment=LANG=C.UTF-8
ExecStart=$(sd_words "${yagent_bin}" run --y-run "${yrun_bin}") \\
    $(sd_words "${run_opts[@]}") \\
    -- $(sd_words "${program[@]}")
# A program that exits (\`exit\` from the phone) comes back after 5 s, and so
# does a start that beat yagentd's socket at boot (exit 5). 64 = bad arguments.
Restart=always
RestartSec=5
RestartPreventExitStatus=64
# SIGTERM goes to y-run alone: it tells the phone the run stopped and hangs up
# the program's process group; systemd then kills whatever is left. No
# sandboxing on purpose — it would reach the program (no sudo, read-only /usr).
KillMode=mixed
SyslogIdentifier=y-run-${name}

[Install]
WantedBy=${wanted_by}$( [[ ${with_daemon} -eq 0 ]] || echo " ${yagentd_service}.service")
EOF
}

if [[ ${dry_run} -eq 1 ]]; then
    log "dry run: would write ${unit_path}"
    render_unit
    exit 0
fi

command -v systemctl >/dev/null || die "systemctl not found — systemd is required"
if [[ "${install_mode}" == "user" ]]; then
    systemctl --user >/dev/null 2>&1 || die "systemd user instance not available"
fi

mkdir -p "${unit_dir}"
render_unit >"${unit_path}"
chmod 0644 "${unit_path}"
log "wrote ${unit_path}"
ctl daemon-reload
ctl enable --quiet "${unit_name}"

if [[ ${start_service} -eq 0 ]]; then
    log "enabled, not started (start: ${sudo_text}${ctl_text} start ${unit_name})"
else
    # restart, not `enable --now`: a re-install must replace a running agent.
    ctl restart "${unit_name}"
    sleep 3
    if ! ctl is-active --quiet "${unit_name}"; then
        warn "${unit_name} is not running ($(ctl is-active "${unit_name}" 2>/dev/null || true)); its last lines:"
        if [[ "${install_mode}" == "system" ]]; then
            journalctl -u "${unit_name}" -n 15 --no-pager >&2 || true
        else
            journalctl --user -u "${unit_name}" -n 15 --no-pager >&2 || true
        fi
        die "fix the cause above, then re-run (it retries every 5 s meanwhile)"
    fi
fi

if [[ "${install_mode}" == "user" ]]; then
    linger="$(loginctl show-user "${account}" -p Linger --value 2>/dev/null || true)"
    [[ "${linger}" == "yes" ]] ||
        warn "linger is off: user services start at your first login, not at boot (sudo loginctl enable-linger ${account})"
fi

short=""
expiry=""
for id in "${resolved[@]}"; do
    short+="${short:+, }${id:0:8}"
    # Sessions are not renewed: once one expires the agent cannot reach it.
    left="$(printf '%s\n' "${rows}" | awk -v id="${id}" '$1 == id { print $3 }')"
    case "${left}" in
        *[0-9]s) expiry+="${expiry:+, }${id:0:8} in $(( ${left%s} / 86400 )) days" ;;
        "(expired)") expiry+="${expiry:+, }${id:0:8} has expired" ;;
    esac
done
[[ ${#resolved[@]} -eq 1 ]] && short="session ${short}" || short="sessions ${short}"
cat <<EOM

✓ ${unit_name}: /${name} → \`${program[*]}\` as ${account}, ${mode} mode, ${short}.

    Status :  ${ctl_text} status ${unit_name}
    Logs   :  ${sudo_text}${journal_text} -u ${unit_name} -f
    Phone  :  /${name} /help$( [[ ${with_daemon} -eq 1 ]] || echo " · /${name} /resume after a yagentd restart")
    Remove :  ${sudo_text}$0${mode_flag} --uninstall --name ${name}
EOM
if [[ -n "${expiry}" ]]; then
    echo "    Expiry :  ${expiry}; then pair again and re-run with --new-session"
fi
if [[ "${mode}" == "prompt" || "${mode}" == "keys" ]]; then
    echo
    echo "    The paired phone can now run any command as ${account} — after every reboot too."
fi
