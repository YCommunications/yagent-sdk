#!/usr/bin/env bash
#
# Uninstall y-agent-receptacle.
#
# What it does:
#   1. Stop/unload the service if it is installed.
#   2. Remove the installed launchd/systemd unit.
#   3. Remove the installed binary from $INSTALL_BIN.
#   4. Remove the receptacle log directory.
#   5. Optionally remove the config directory with --purge-config.
#
# Defaults to user mode. Pass --system (with sudo) to remove a unit installed
# with install.sh --system.
#
# Usage:
#   ./scripts/uninstall.sh
#   ./scripts/uninstall.sh --system           # remove system-wide install (needs root)
#   ./scripts/uninstall.sh --purge-config
set -euo pipefail

show_help() {
    cat <<'EOF'
Uninstall y-agent-receptacle.

What it does:
  1. Stop/unload the service if it is installed.
  2. Remove the installed launchd/systemd unit.
  3. Remove the installed binary from $INSTALL_BIN.
  4. Remove the receptacle log directory.
  5. Optionally remove the config directory with --purge-config.

Usage:
  ./scripts/uninstall.sh
  ./scripts/uninstall.sh --system           # remove system-wide install (needs root)
  ./scripts/uninstall.sh --purge-config
EOF
}

purge_config=0
install_mode="user"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --purge-config) purge_config=1; shift ;;
        --system)       install_mode="system"; shift ;;
        -h|--help)      show_help; exit 0 ;;
        *) echo "unknown flag: $1" >&2; exit 1 ;;
    esac
done

uname_s="$(uname -s)"

if [[ "${install_mode}" == "system" ]]; then
    [[ "${uname_s}" == "Linux" ]] || { echo "--system is only supported on Linux" >&2; exit 1; }
    [[ "${EUID}" -eq 0 ]] || { echo "--system requires root; re-run with sudo" >&2; exit 1; }
    bin_dir="${INSTALL_BIN:-/usr/local/bin}"
    config_dir="/etc/y-agent-receptacle"
    log_dir="/var/log/y-agent-receptacle"
    systemd_unit_dir="/etc/systemd/system"
    unit_path="${systemd_unit_dir}/y-agent-receptacle.service"
    service_unit="y-agent-receptacle.service"
    ctl() { systemctl "$@"; }
else
    bin_dir="${INSTALL_BIN:-${HOME}/.local/bin}"
    case "${uname_s}" in
        Darwin)
            config_dir="${HOME}/Library/Application Support/com.ycomm.y-agent-receptacle"
            log_dir="${HOME}/Library/Logs/com.ycomm.y-agent-receptacle"
            launch_agents_dir="${HOME}/Library/LaunchAgents"
            plist_path="${launch_agents_dir}/com.ycomm.y-agent-receptacle.plist"
            service_label="com.ycomm.y-agent-receptacle"
            ;;
        Linux)
            config_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/y-agent-receptacle"
            log_dir="${XDG_STATE_HOME:-${HOME}/.local/state}/y-agent-receptacle"
            systemd_user_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
            unit_path="${systemd_user_dir}/y-agent-receptacle.service"
            service_unit="y-agent-receptacle.service"
            ctl() { systemctl --user "$@"; }
            ;;
        *)
            echo "unsupported platform: ${uname_s}" >&2
            exit 1 ;;
    esac
fi

binary_path="${bin_dir}/y-agent-receptacle"

remove_path() {
    local target_path="$1"
    local target_label="$2"

    if [[ -e "${target_path}" ]]; then
        rm -rf "${target_path}"
        echo "[uninstall] removed ${target_label}: ${target_path}"
    else
        echo "[uninstall] ${target_label} not present: ${target_path}"
    fi
}

case "${uname_s}" in
    Darwin)
        if [[ -f "${plist_path}" ]]; then
            launchctl bootout "gui/$(id -u)" "${plist_path}" 2>/dev/null || \
                launchctl bootout "gui/$(id -u)/${service_label}" 2>/dev/null || true
            echo "[uninstall] unloaded LaunchAgent ${service_label}"
        else
            launchctl bootout "gui/$(id -u)/${service_label}" 2>/dev/null || true
        fi
        remove_path "${plist_path}" "LaunchAgent"
        ;;
    Linux)
        if command -v systemctl >/dev/null 2>&1; then
            ctl disable --now "${service_unit}" >/dev/null 2>&1 || true
            ctl reset-failed "${service_unit}" >/dev/null 2>&1 || true
            echo "[uninstall] disabled systemd unit ${service_unit}"
        fi
        remove_path "${unit_path}" "systemd unit"
        if command -v systemctl >/dev/null 2>&1; then
            ctl daemon-reload >/dev/null 2>&1 || true
        fi
        ;;
esac

remove_path "${binary_path}" "binary"
remove_path "${log_dir}" "log directory"

if [[ ${purge_config} -eq 1 ]]; then
    remove_path "${config_dir}" "config directory"
else
    echo "[uninstall] keeping config directory: ${config_dir}"
fi

echo "[uninstall] done"
