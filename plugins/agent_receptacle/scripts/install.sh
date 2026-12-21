#!/usr/bin/env bash
#
# Install y-agent-receptacle.
#
# What it does:
#   1. (optional, with --build) build the binary via cmake.
#   2. Copy the binary into $INSTALL_BIN.
#   3. Ensure the per-platform config dir exists and seed it with the
#      example config IF no config file is present yet.
#   4. (optional, with --token) write the registered plugin token into the
#      installed config.
#   5. (optional, with --enable-service) render and load the launchd/
#      systemd unit so the receptacle auto-starts.
#
# What it does NOT do:
#   * Auto-provision the plugin against the daemon. For the full
#     Vault config with handler auto-wiring, run:
#       ./register.sh
#     first, then enable the service.
#
# Usage:
#   ./scripts/install.sh                # user mode: install binary, seed config
#   ./scripts/install.sh --token TOKEN
#   ./scripts/install.sh --build
#   ./scripts/install.sh --agent-socket PATH --plugin-socket PATH
#   ./scripts/install.sh --enable-service [--token TOKEN] [--non-interactive]
#   ./scripts/install.sh --system [--run-as-user USER]  # system-wide service (needs root)
#   ./scripts/install.sh --build-dir PATH
set -euo pipefail

# A config file root is about to write, in a directory the service account
# owns: a symbolic link planted there would make root write through it.
refuse_link() {
    if [[ -L "$1" ]]; then
        echo "[install] $1 is a symbolic link; remove it and re-run" >&2
        exit 1
    fi
}

# --- launchd load/unload (macOS) -------------------------------------------
# `launchctl bootout` is ASYNCHRONOUS: it returns once the request is queued,
# while launchd is still signalling the job, reaping it and unregistering the
# label — `launchctl print` keeps answering for that whole window. Bootstrapping
# the same label into it fails with
#
#     Bootstrap failed: 5: Input/output error
#
# which is why installing over an already-running service fails once and the
# identical re-run succeeds. The slower the service is to exit (open sockets,
# threads, a final flush), the wider the window. Stop, then WAIT for the label
# to actually go.
launchd_stop_wait() {          # <plist path>
    local plist="$1" domain label deadline
    domain="gui/$(id -u)"
    label="$(basename "${plist}" .plist)"
    deadline=$(( SECONDS + 30 ))
    launchctl bootout "${domain}/${label}" 2>/dev/null \
        || launchctl bootout "${domain}" "${plist}" 2>/dev/null || true
    while launchctl print "${domain}/${label}" >/dev/null 2>&1; do
        if (( SECONDS >= deadline )); then
            echo "[install] warning: ${label} still loaded 30s after bootout" >&2
            return 1
        fi
        sleep 0.25
    done
    return 0
}

# Bootstrap with a short retry: the wait above closes the window we create
# ourselves, this covers one we do not own (a previous shell, a login session
# still tearing the label down). The last attempt is un-suppressed so a real
# failure still shows launchd's own message.
launchd_start() {              # <plist path>
    local plist="$1" domain i=1
    domain="gui/$(id -u)"
    while (( i < 5 )); do
        if launchctl bootstrap "${domain}" "${plist}" 2>/dev/null; then
            return 0
        fi
        sleep 1
        i=$(( i + 1 ))
    done
    launchctl bootstrap "${domain}" "${plist}"
}


script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_dir="$(cd "${script_dir}/.." && pwd)"

default_artifact_dir() {
    if [[ -x "${repo_dir}/build/y-agent-receptacle" ]]; then
        printf '%s\n' "${repo_dir}/build"
    elif [[ -x "${repo_dir}/../../bin/y-agent-receptacle" ]]; then
        # SDK package: one bin/ at the package root holds every runtime binary.
        (cd "${repo_dir}/../.." && printf '%s\n' "$(pwd)/bin")
    elif [[ -x "${repo_dir}/bin/y-agent-receptacle" ]]; then
        # Pre-consolidation SDK archives kept it beside the plugin source.
        printf '%s\n' "${repo_dir}/bin"
    else
        printf '%s\n' "${repo_dir}/build"
    fi
}

do_build=0
do_service=0
no_start=0
non_interactive=0
install_mode="user"
run_as_user=""
build_dir="$(default_artifact_dir)"
registered_token=""
agent_socket="${YAGENT_SOCKET:-}"
plugin_socket="${YAGENTD_PLUGIN_SOCKET:-}"
daemon_service=""

show_help() {
    cat <<'EOF'
Install y-agent-receptacle.

Usage:
    ./scripts/install.sh
    ./scripts/install.sh --token TOKEN
    ./scripts/install.sh --build
    ./scripts/install.sh --agent-socket PATH --plugin-socket PATH
    ./scripts/install.sh --daemon-service NAME
    ./scripts/install.sh --enable-service [--token TOKEN] [--non-interactive]
    ./scripts/install.sh --system [--run-as-user USER] --enable-service
    ./scripts/install.sh --build-dir PATH

Flags:
    --system              Install as a system-wide service under /etc/systemd/system.
                          Requires root. Service starts at boot regardless of login.
    --run-as-user USER    User account the service runs as (system mode only).
                          Defaults to $SUDO_USER or current user.
    --daemon-service NAME The yagentd instance the receptacle registers with;
                          its systemd unit starts after NAME.service (Linux).
                          Default: the instance whose /run/NAME/ holds
                          --agent-socket, else yagentd.

Notes:
    * For a real Vault deployment, run ./register.sh first so the
      config gets a registered token and any locally-available MCP handlers
      are auto-wired.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build)            do_build=1;          shift ;;
        --enable-service)   do_service=1;        shift ;;
        --no-start)         no_start=1;          shift ;;
        --non-interactive)  non_interactive=1;   shift ;;
        --system)           install_mode="system"; shift ;;
        --run-as-user)
            [[ $# -ge 2 ]] || { echo "missing value for --run-as-user" >&2; exit 1; }
            run_as_user="$2"; shift 2 ;;
        --agent-socket)
            [[ $# -ge 2 ]] || { echo "missing value for --agent-socket" >&2; exit 1; }
            agent_socket="$2"; shift 2 ;;
        --plugin-socket)
            [[ $# -ge 2 ]] || { echo "missing value for --plugin-socket" >&2; exit 1; }
            plugin_socket="$2"; shift 2 ;;
        --daemon-service)
            [[ $# -ge 2 ]] || { echo "missing value for --daemon-service" >&2; exit 1; }
            daemon_service="$2"; shift 2 ;;
        --token)
            [[ $# -ge 2 ]] || { echo "missing value for --token" >&2; exit 1; }
            registered_token="$2"; shift 2 ;;
        --build-dir)
            [[ $# -ge 2 ]] || { echo "missing value for --build-dir" >&2; exit 1; }
            build_dir="$2"; shift 2 ;;
        -h|--help)          show_help; exit 0 ;;
        *) echo "unknown flag: $1" >&2; exit 1 ;;
    esac
done

# The daemon the unit starts after: given, or the yagentd instance whose
# RuntimeDirectory (/run/<name>/) holds the CLI socket, or the default one.
if [[ -z "${daemon_service}" ]]; then
    case "${agent_socket}" in
        /run/*/yagentd.sock) daemon_service="${agent_socket#/run/}"; daemon_service="${daemon_service%/yagentd.sock}" ;;
    esac
    [[ "${daemon_service}" == */* ]] && daemon_service=""
    [[ -n "${daemon_service}" ]] || daemon_service="yagentd"
fi
[[ "${daemon_service}" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || {
    echo "invalid --daemon-service '${daemon_service}' (allowed: letters, digits, '.', '_' and '-')" >&2
    exit 1
}

# ---------------------------------------------------------------------------
# Resolve mode-specific paths.
# ---------------------------------------------------------------------------
uname_s="$(uname -s)"

if [[ "${install_mode}" == "system" ]]; then
    [[ "${uname_s}" == "Linux" ]] || { echo "--system is only supported on Linux" >&2; exit 1; }
    [[ "${EUID}" -eq 0 ]] || { echo "--system requires root; re-run with sudo" >&2; exit 1; }
    [[ -z "${run_as_user}" ]] && run_as_user="${SUDO_USER:-${USER}}"

    bin_dir="${INSTALL_BIN:-/usr/local/bin}"
    config_dir="/etc/y-agent-receptacle"
    log_dir="/var/log/y-agent-receptacle"
    systemd_unit_dir="/etc/systemd/system"
    unit_path="${systemd_unit_dir}/y-agent-receptacle.service"
    user_directive="User=${run_as_user}"
    wanted_by="multi-user.target"
    ctl() { systemctl "$@"; }
else
    [[ -z "${run_as_user}" ]] || echo "[install] note: --run-as-user is ignored in user mode"
    bin_dir="${INSTALL_BIN:-${HOME}/.local/bin}"
    user_directive=""
    wanted_by="default.target"
    ctl() { systemctl --user "$@"; }
    case "${uname_s}" in
        Darwin)
            config_dir="${HOME}/Library/Application Support/com.ycomm.y-agent-receptacle"
            log_dir="${HOME}/Library/Logs/com.ycomm.y-agent-receptacle"
            launch_agents_dir="${HOME}/Library/LaunchAgents"
            plist_path="${launch_agents_dir}/com.ycomm.y-agent-receptacle.plist"
            ;;
        Linux)
            config_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/y-agent-receptacle"
            log_dir="${XDG_STATE_HOME:-${HOME}/.local/state}/y-agent-receptacle"
            systemd_unit_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
            unit_path="${systemd_unit_dir}/y-agent-receptacle.service"
            ;;
        *)
            echo "unsupported platform: ${uname_s}" >&2; exit 1 ;;
    esac
fi

config_path="${config_dir}/config.json"

write_registered_token() {
    local token_value="$1"

    Y_AGENT_RECEPTACLE_TOKEN_VALUE="${token_value}" perl -0pi -e '
        my $token = $ENV{Y_AGENT_RECEPTACLE_TOKEN_VALUE};
        $token =~ s/\\/\\\\/g;
        $token =~ s/"/\\"/g;
        $token =~ s/\n/\\n/g;
        $token =~ s/\r/\\r/g;
        $token =~ s/\t/\\t/g;
        my $updated = s/("token"\s*:\s*)"(?:[^"\\]|\\.)*"/$1 . qq{"$token"}/e;
        die "token field not found in config\n" unless $updated;
    ' "${config_path}"
}

prompt_for_registered_token() {
    if [[ -n "${registered_token}" || ${non_interactive} -eq 1 ]]; then
        return
    fi
    echo ""
    printf "[install] enter the registered token for y-agent-receptacle (leave blank to skip): "
    IFS= read -r registered_token
}

# ---------------------------------------------------------------------------
# Build (optional)
# ---------------------------------------------------------------------------
if [[ ${do_build} -eq 1 ]]; then
    build_dir="${repo_dir}/build"
    echo "[install] cmake configure → ${build_dir}"
    cmake -S "${repo_dir}" -B "${build_dir}" -DCMAKE_BUILD_TYPE=Release
    echo "[install] cmake build"
    cmake --build "${build_dir}" -j "${CMAKE_BUILD_PARALLEL_LEVEL:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
fi

binary="${build_dir}/y-agent-receptacle"
if [[ ! -x "${binary}" ]]; then
    echo "[install] binary not found at ${binary} — run with --build first, or pass --build-dir with the SDK package's bin/" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# Install binary
# ---------------------------------------------------------------------------
mkdir -p "${bin_dir}"
# `install` unlinks the destination before creating it, unlike `cp`, which
# opens it in place — overwriting a running service's own binary that way
# fails with "Text file busy".
install -m 755 "${binary}" "${bin_dir}/y-agent-receptacle"
echo "[install] installed ${bin_dir}/y-agent-receptacle"

# ---------------------------------------------------------------------------
# Seed config (never clobber an existing config with a token in it)
# ---------------------------------------------------------------------------
mkdir -p "${config_dir}"
chmod 700 "${config_dir}"
if [[ -f "${config_path}" ]]; then
    echo "[install] config exists, leaving as-is: ${config_path}"
    if [[ -n "${registered_token}" ]]; then
        write_registered_token "${registered_token}"
        chmod 600 "${config_path}"
        echo "[install] updated registered token in ${config_path}"
    fi
else
    refuse_link "${config_path}"
    cp "${repo_dir}/dist/y-agent-receptacle.example.json" "${config_path}"
    chmod 600 "${config_path}"
    echo "[install] seeded example config at ${config_path}"

    prompt_for_registered_token
    if [[ -n "${registered_token}" ]]; then
        write_registered_token "${registered_token}"
        chmod 600 "${config_path}"
        echo "[install] wrote registered token into ${config_path}"
    else
        echo ""
        echo "  >> NEXT STEPS:"
        echo "  >>   1. Preferred: run ./register.sh to provision a real token and auto-wire local MCP handlers."
        echo "  >>   2. Or rerun this script with --token <registered-token>, or edit:"
        echo "  >>        ${config_path}"
        echo "  >>   3. Then rerun this script with --enable-service if you want the receptacle to auto-start"
        echo ""
    fi
fi

if [[ ${do_service} -eq 1 ]] && grep -q '<token from' "${config_path}"; then
    echo "[install] warning: config token still has the example placeholder: ${config_path}" >&2
fi

# ---------------------------------------------------------------------------
# Service unit (optional)
# ---------------------------------------------------------------------------
if [[ ${do_service} -eq 1 ]]; then
    mkdir -p "${log_dir}"
    # In system mode the install script runs as root but the unit runs as
    # ${run_as_user}. Hand over config + log dirs so the receptacle can open its
    # config for read and its log files for append on first start.
    if [[ "${install_mode}" == "system" ]]; then
        chown -R "${run_as_user}:$(id -gn "${run_as_user}")" "${config_dir}" "${log_dir}"
    fi
    case "${uname_s}" in
        Darwin)
            mkdir -p "${launch_agents_dir}"
            sed \
                -e "s|@BIN_DIR@|${bin_dir}|g" \
                -e "s|@CONFIG_PATH@|${config_path}|g" \
                -e "s|@PATH_VAR@|/usr/local/bin:/usr/bin:/bin:${bin_dir}|g" \
                -e "s|@YAGENT_SOCKET@|${agent_socket}|g" \
                -e "s|@YAGENTD_PLUGIN_SOCKET@|${plugin_socket}|g" \
                -e "s|@LOG_DIR@|${log_dir}|g" \
                -e "s|@DATA_DIR@|${config_dir}|g" \
                "${repo_dir}/packaging/launchd/com.ycomm.y-agent-receptacle.plist.in" \
                > "${plist_path}"
            chmod 644 "${plist_path}"
            launchd_stop_wait "${plist_path}"
            launchd_start "${plist_path}"
            echo "[install] loaded LaunchAgent ${plist_path}"
            ;;
        Linux)
            mkdir -p "${systemd_unit_dir}"
            sed \
                -e "s|@BIN_DIR@|${bin_dir}|g" \
                -e "s|@CONFIG_PATH@|${config_path}|g" \
                -e "s|@YAGENT_SOCKET@|${agent_socket}|g" \
                -e "s|@YAGENTD_PLUGIN_SOCKET@|${plugin_socket}|g" \
                -e "s|@LOG_DIR@|${log_dir}|g" \
                -e "s|@USER_DIRECTIVE@|${user_directive}|g" \
                -e "s|@WANTED_BY@|${wanted_by}|g" \
                -e "s|@DAEMON_SERVICE@|${daemon_service}|g" \
                "${repo_dir}/packaging/systemd/y-agent-receptacle.service.in" \
                > "${unit_path}"
            chmod 644 "${unit_path}"
            ctl daemon-reload
            if [[ ${no_start} -eq 1 ]]; then
                ctl enable y-agent-receptacle.service
                echo "[install] enabled (not started — caller will start) ${unit_path}"
            else
                ctl enable y-agent-receptacle.service
                # `enable --now` does not restart an already-running unit. A
                # reinstall may have just rotated the plugin token and updated
                # config.json, so the process must reload that new token.
                ctl restart y-agent-receptacle.service
                echo "[install] enabled + restarted systemd unit ${unit_path}"
            fi
            if [[ "${install_mode}" == "system" ]]; then
                echo "[install] CLI: sudo YAGENT_SOCKET=${agent_socket:-/run/yagentd/yagentd.sock} ${bin_dir}/yagent ping"
            fi
            ;;
    esac
fi

echo "[install] done"
