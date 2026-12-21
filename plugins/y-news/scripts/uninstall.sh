#!/usr/bin/env bash
#
# Uninstall y-news.
#
# What it does:
#   1. Stop/unload the service if it is installed.
#   2. Remove the installed launchd/systemd unit.
#   3. (--system) remove the /opt prefix and log dir.
#   4. (--purge-data) remove the data dir (SQLite DB + logs).
#   5. (--purge-venv) remove the in-place .venv (user mode).
#
# Defaults to user mode. Pass --system (with sudo) to remove a system install.
#
# Usage:
#   ./scripts/uninstall.sh
#   ./scripts/uninstall.sh --system
#   ./scripts/uninstall.sh --purge-data --purge-venv
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_dir="$(cd "${script_dir}/.." && pwd)"

svc="y-news"
label="com.ycomm.y-news"

purge_data=0
purge_venv=0
install_mode="user"

show_help() { sed -n '3,20p' "$0"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --purge-data)  purge_data=1;          shift ;;
        --purge-venv)  purge_venv=1;          shift ;;
        --system)      install_mode="system"; shift ;;
        -h|--help)     show_help; exit 0 ;;
        *) echo "unknown flag: $1" >&2; exit 1 ;;
    esac
done

uname_s="$(uname -s)"

remove_path() {
    if [[ -e "$1" || -L "$1" ]]; then
        rm -rf "$1"; echo "[uninstall] removed $2: $1"
    else
        echo "[uninstall] $2 not present: $1"
    fi
}

if [[ "${install_mode}" == "system" ]]; then
    [[ "${uname_s}" == "Linux" ]] || { echo "--system is only supported on Linux" >&2; exit 1; }
    [[ "${EUID}" -eq 0 ]] || { echo "--system requires root; re-run with sudo" >&2; exit 1; }
    workdir="/opt/${svc}"
    config_dir="/etc/${svc}"
    data_dir="${workdir}/data"
    log_dir="/var/log/${svc}"
    unit_path="/etc/systemd/system/${svc}.service"
    ctl() { systemctl "$@"; }

    ctl disable --now "${svc}.service" >/dev/null 2>&1 || true
    ctl reset-failed "${svc}.service" >/dev/null 2>&1 || true
    remove_path "${unit_path}" "systemd unit"
    ctl daemon-reload >/dev/null 2>&1 || true
    remove_path "${workdir}" "package prefix"
    remove_path "${log_dir}" "log directory"
    [[ ${purge_data} -eq 1 ]] && remove_path "${config_dir}" "config directory" \
        || echo "[uninstall] keeping config directory: ${config_dir}"
    echo "[uninstall] done"
    exit 0
fi

# User mode.
workdir="${repo_dir}"
data_dir="${repo_dir}/data"
case "${uname_s}" in
    Darwin)
        plist_path="${HOME}/Library/LaunchAgents/${label}.plist"
        launchctl bootout "gui/$(id -u)/${label}" 2>/dev/null || \
            launchctl bootout "gui/$(id -u)" "${plist_path}" 2>/dev/null || true
        echo "[uninstall] unloaded LaunchAgent ${label}"
        remove_path "${plist_path}" "LaunchAgent"
        ;;
    Linux)
        unit_path="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user/${svc}.service"
        if command -v systemctl >/dev/null 2>&1; then
            systemctl --user disable --now "${svc}.service" >/dev/null 2>&1 || true
            systemctl --user reset-failed "${svc}.service" >/dev/null 2>&1 || true
        fi
        remove_path "${unit_path}" "systemd unit"
        command -v systemctl >/dev/null 2>&1 && systemctl --user daemon-reload >/dev/null 2>&1 || true
        ;;
    *) echo "unsupported platform: ${uname_s}" >&2; exit 1 ;;
esac

[[ ${purge_venv} -eq 1 ]] && remove_path "${workdir}/.venv" "virtualenv" \
    || echo "[uninstall] keeping virtualenv: ${workdir}/.venv"
[[ ${purge_data} -eq 1 ]] && remove_path "${data_dir}" "data directory" \
    || echo "[uninstall] keeping data directory: ${data_dir}"

echo "[uninstall] done"
