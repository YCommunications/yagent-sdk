#!/usr/bin/env bash
#
# Install y-llm-bridge.
#
# What it does:
#   1. (optional, with --build) build the binary via cmake.
#   2. Copy the binary into $INSTALL_BIN.
#   3. Ensure the per-platform config dir exists and seed it with the
#      example config IF no config file is present yet.
#   4. Prompt for the registered plugin token (or accept --token) and
#      write it into the installed config.
#   5. (optional, with --enable-service) render and load the launchd/
#      systemd unit so the bridge auto-starts.
#
# What it does NOT do:
#   * Mint a plugin token. That's the daemon's job — run
#       `yagent plugin register y-llm-bridge`
#     first, then paste the token here when prompted.
#   * Install the LLM server itself. See README.md.
#
# Usage:
#   ./scripts/install.sh                # user mode: install binary, seed config
#   ./scripts/install.sh --token TOKEN  # also write TOKEN into config.json
#   ./scripts/install.sh --vault-tools FILE  # install FILE as the Vault catalogue
#   ./scripts/install.sh --build        # also run cmake build first
#   ./scripts/install.sh --agent-socket PATH   # bake YAGENT_SOCKET into the service
#   ./scripts/install.sh --plugin-socket PATH  # bake YAGENTD_PLUGIN_SOCKET into the service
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
    if [[ -x "${repo_dir}/build/y-llm-bridge" ]]; then
        printf '%s\n' "${repo_dir}/build"
    elif [[ -x "${repo_dir}/../../bin/y-llm-bridge" ]]; then
        # SDK package: one bin/ at the package root holds every runtime binary.
        (cd "${repo_dir}/../.." && printf '%s\n' "$(pwd)/bin")
    elif [[ -x "${repo_dir}/bin/y-llm-bridge" ]]; then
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
vault_tools_src=""
prompts_src=""
agent_socket="${YAGENT_SOCKET:-}"
plugin_socket="${YAGENTD_PLUGIN_SOCKET:-}"

show_help() {
    cat <<'EOF'
Install y-llm-bridge.

Usage:
    ./scripts/install.sh
    ./scripts/install.sh --token TOKEN
    ./scripts/install.sh --vault-tools FILE
    ./scripts/install.sh --build
    ./scripts/install.sh --agent-socket PATH --plugin-socket PATH
    ./scripts/install.sh --enable-service [--token TOKEN] [--non-interactive]
    ./scripts/install.sh --system [--run-as-user USER] --enable-service
    ./scripts/install.sh --build-dir PATH

Flags:
    --system              Install as a system-wide service under /etc/systemd/system.
                          Requires root. Service starts at boot regardless of login.
    --run-as-user USER    User account the service runs as (system mode only).
                          Defaults to $SUDO_USER or current user.
    --vault-tools FILE    Install FILE as the Vault tool catalogue (vault_tools.json)
                          and point analyst.vault_tools_path at it. The Vault
                          (agent_receptacle) may run on a different machine, so the
                          Analyst cannot auto-discover its pack — supply the same
                          catalogue the Vault was provisioned with. Omit (interactive)
                          to be prompted; leave the prompt blank to keep the compiled
                          crypto defaults.
    --prompts FILE        Install FILE as the bridge's prompts.json instead of the
                          bundled crypto analyst example. Use this to deploy your own
                          persona, e.g. --prompts ./my-prompts.json
                          An existing prompts.json is backed up to prompts.json.bak
                          before being overwritten.

Notes:
    * Mint a plugin token first:  yagent plugin register y-llm-bridge
      then pass it with --token.
    * Install the LLM server itself separately. See README.md.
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
        --token)
            [[ $# -ge 2 ]] || { echo "missing value for --token" >&2; exit 1; }
            registered_token="$2"; shift 2 ;;
        --vault-tools|--vault-tools-file)
            [[ $# -ge 2 ]] || { echo "missing value for --vault-tools" >&2; exit 1; }
            vault_tools_src="$2"; shift 2 ;;
        --prompts|--prompts-file)
            [[ $# -ge 2 ]] || { echo "missing value for --prompts" >&2; exit 1; }
            prompts_src="$2"; shift 2 ;;
        --build-dir)
            [[ $# -ge 2 ]] || { echo "missing value for --build-dir" >&2; exit 1; }
            build_dir="$2"; shift 2 ;;
        -h|--help)          show_help; exit 0 ;;
        *) echo "unknown flag: $1" >&2; exit 1 ;;
    esac
done

# ---------------------------------------------------------------------------
# Resolve mode-specific paths.
# ---------------------------------------------------------------------------
uname_s="$(uname -s)"

if [[ "${install_mode}" == "system" ]]; then
    [[ "${uname_s}" == "Linux" ]] || { echo "--system is only supported on Linux" >&2; exit 1; }
    [[ "${EUID}" -eq 0 ]] || { echo "--system requires root; re-run with sudo" >&2; exit 1; }
    [[ -z "${run_as_user}" ]] && run_as_user="${SUDO_USER:-${USER}}"

    bin_dir="${INSTALL_BIN:-/usr/local/bin}"
    config_dir="/etc/y-llm-bridge"
    log_dir="/var/log/y-llm-bridge"
    systemd_unit_dir="/etc/systemd/system"
    unit_path="${systemd_unit_dir}/y-llm-bridge.service"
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
            config_dir="${HOME}/Library/Application Support/com.ycomm.y-llm-bridge"
            log_dir="${HOME}/Library/Logs/com.ycomm.y-llm-bridge"
            launch_agents_dir="${HOME}/Library/LaunchAgents"
            plist_path="${launch_agents_dir}/com.ycomm.y-llm-bridge.plist"
            ;;
        Linux)
            config_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/y-llm-bridge"
            log_dir="${XDG_STATE_HOME:-${HOME}/.local/state}/y-llm-bridge"
            systemd_unit_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
            unit_path="${systemd_unit_dir}/y-llm-bridge.service"
            ;;
        *)
            echo "unsupported platform: ${uname_s}" >&2; exit 1 ;;
    esac
fi

config_path="${config_dir}/config.json"
prompts_path="${config_dir}/prompts.json"
vault_tools_path="${config_dir}/vault_tools.json"

write_registered_token() {
    local token_value="$1"

    Y_LLM_BRIDGE_TOKEN_VALUE="${token_value}" perl -0pi -e '
        my $token = $ENV{Y_LLM_BRIDGE_TOKEN_VALUE};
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
    printf "[install] enter the registered token for y-llm-bridge (leave blank to skip): "
    IFS= read -r registered_token
}

# Point analyst.vault_tools_path at ${vault_tools_path}. The example config
# (and any config seeded from it) carries a "vault_tools_path" key, so this is
# a plain string-value replace. This is what makes the installed catalogue
# discoverable in system mode, where ${config_dir} (/etc/y-llm-bridge) is NOT
# the binary's default vault_tools.json location and the service unit only
# passes --config/--prompts.
write_vault_tools_path() {
    local path_value="$1"

    Y_LLM_BRIDGE_VAULT_TOOLS_VALUE="${path_value}" perl -0pi -e '
        my $p = $ENV{Y_LLM_BRIDGE_VAULT_TOOLS_VALUE};
        $p =~ s/\\/\\\\/g;
        $p =~ s/"/\\"/g;
        my $updated = s/("vault_tools_path"\s*:\s*)"(?:[^"\\]|\\.)*"/$1 . qq{"$p"}/e;
        warn "[install] note: vault_tools_path field not found in config; ".
             "relying on the default path resolution instead\n" unless $updated;
    ' "${config_path}"
}

# Ask the operator for a vault_tools.json catalogue to install. The Vault may
# live on another host, so we can't derive its tool pack — the operator pastes
# the path to the same vault_tools.json the Vault was provisioned with. Blank
# keeps the compiled-in crypto defaults.
prompt_for_vault_tools() {
    if [[ -n "${vault_tools_src}" || ${non_interactive} -eq 1 ]]; then
        return
    fi
    echo ""
    echo "[install] The Analyst advertises the Vault's tool catalogue to the LLM."
    echo "[install] If your Vault (agent_receptacle) runs a non-default pack, point"
    echo "[install] this at the SAME vault_tools.json the Vault was provisioned with."
    printf "[install] path to vault_tools.json (leave blank for built-in crypto defaults): "
    IFS= read -r vault_tools_src
}

# Copy ${vault_tools_src} → ${vault_tools_path} and record the path in config.
# No-op (leaving the compiled defaults in force) when no source was supplied.
install_vault_tools() {
    if [[ -f "${vault_tools_path}" && -z "${vault_tools_src}" ]]; then
        echo "[install] vault catalogue exists, leaving as-is: ${vault_tools_path}"
    elif [[ -n "${vault_tools_src}" ]]; then
        [[ -f "${vault_tools_src}" ]] \
            || { echo "[install] --vault-tools file not found: ${vault_tools_src}" >&2; exit 1; }
        refuse_link "${vault_tools_path}"
        cp "${vault_tools_src}" "${vault_tools_path}"
        chmod 600 "${vault_tools_path}"
        echo "[install] installed vault catalogue ${vault_tools_src} → ${vault_tools_path}"
    else
        echo "[install] no vault_tools.json supplied — keeping compiled crypto catalogue"
        return
    fi
    # Whether freshly copied or pre-existing, make sure the config points at it.
    if [[ -f "${config_path}" ]]; then
        write_vault_tools_path "${vault_tools_path}"
        chmod 600 "${config_path}"
        echo "[install] set analyst.vault_tools_path → ${vault_tools_path} in ${config_path}"
    fi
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

binary="${build_dir}/y-llm-bridge"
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
install -m 755 "${binary}" "${bin_dir}/y-llm-bridge"
echo "[install] installed ${bin_dir}/y-llm-bridge"

# ---------------------------------------------------------------------------
# Seed config + prompts (never clobber an existing config with a token in it)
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
    cp "${repo_dir}/dist/y-llm-bridge.example.json" "${config_path}"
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
        echo "  >>   1. Run on the daemon host:  yagent plugin register y-llm-bridge"
        echo "  >>   2. Rerun this script with --token <registered-token>, or edit:"
        echo "  >>        ${config_path}"
        echo "  >>   3. Then either run y-llm-bridge directly, or rerun this script with --enable-service"
        echo ""
    fi
fi

if [[ -n "${prompts_src}" ]]; then
    # Explicit prompts file (a persona of your own). This OVERWRITES any
    # existing prompts.json so an operator can re-point /agent from the
    # crypto vault_* persona to another one; the previous file is backed up first so a tuned one isn't lost.
    [[ -f "${prompts_src}" ]] \
        || { echo "[install] --prompts file not found: ${prompts_src}" >&2; exit 1; }
    refuse_link "${prompts_path}"
    refuse_link "${prompts_path}.bak"
    if [[ -f "${prompts_path}" ]]; then
        cp "${prompts_path}" "${prompts_path}.bak"
        echo "[install] backed up existing prompts → ${prompts_path}.bak"
    fi
    cp "${prompts_src}" "${prompts_path}"
    chmod 600 "${prompts_path}"
    echo "[install] installed prompts ${prompts_src} → ${prompts_path}"
elif [[ -f "${prompts_path}" ]]; then
    echo "[install] prompts exist, leaving as-is: ${prompts_path}"
else
    refuse_link "${prompts_path}"
    cp "${repo_dir}/dist/prompts.example.json" "${prompts_path}"
    chmod 600 "${prompts_path}"
    echo "[install] seeded prompts at ${prompts_path}"
fi

# Vault tool catalogue (vault_tools.json) — unlike prompts.json there is no
# bundled example: the catalogue must match the remote Vault's pack, so we ask
# the operator for it (or accept --vault-tools) and record the path in config.
prompt_for_vault_tools
install_vault_tools

if [[ ${do_service} -eq 1 ]] && grep -q 'REPLACE_ME' "${config_path}"; then
    echo "[install] warning: config token still has the example placeholder: ${config_path}" >&2
fi

# ---------------------------------------------------------------------------
# Service unit (optional)
# ---------------------------------------------------------------------------
if [[ ${do_service} -eq 1 ]]; then
    mkdir -p "${log_dir}"
    # In system mode the install script runs as root but the unit runs as
    # ${run_as_user}. Hand over config + log dirs so the bridge can open its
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
                -e "s|@PROMPTS_PATH@|${prompts_path}|g" \
                -e "s|@PATH_VAR@|/usr/local/bin:/usr/bin:/bin:${bin_dir}|g" \
                -e "s|@YAGENT_SOCKET@|${agent_socket}|g" \
                -e "s|@YAGENTD_PLUGIN_SOCKET@|${plugin_socket}|g" \
                -e "s|@LOG_DIR@|${log_dir}|g" \
                -e "s|@DATA_DIR@|${config_dir}|g" \
                "${repo_dir}/packaging/launchd/com.ycomm.y-llm-bridge.plist.in" \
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
                -e "s|@PROMPTS_PATH@|${prompts_path}|g" \
                -e "s|@YAGENT_SOCKET@|${agent_socket}|g" \
                -e "s|@YAGENTD_PLUGIN_SOCKET@|${plugin_socket}|g" \
                -e "s|@LOG_DIR@|${log_dir}|g" \
                -e "s|@USER_DIRECTIVE@|${user_directive}|g" \
                -e "s|@WANTED_BY@|${wanted_by}|g" \
                "${repo_dir}/packaging/systemd/y-llm-bridge.service.in" \
                > "${unit_path}"
            chmod 644 "${unit_path}"
            ctl daemon-reload
            if [[ ${no_start} -eq 1 ]]; then
                ctl enable y-llm-bridge.service
                echo "[install] enabled (not started — caller will start) ${unit_path}"
            else
                ctl enable y-llm-bridge.service
                # `enable --now` does not restart an already-running unit. A
                # reinstall has just rotated the plugin token (install.py does
                # on every run) and replaced the binary and config, so the
                # running process must be replaced — left alone it keeps the
                # revoked token and never comes back online.
                ctl restart y-llm-bridge.service
                echo "[install] enabled + restarted systemd unit ${unit_path}"
            fi
            if [[ "${install_mode}" == "system" ]]; then
                echo "[install] CLI: sudo YAGENT_SOCKET=${agent_socket:-/run/yagentd/yagentd.sock} ${bin_dir}/yagent ping"
            fi
            ;;
    esac
fi

echo "[install] done"
