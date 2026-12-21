#!/usr/bin/env bash
#
# Install y-news — the ynews MCP server — as a background service.
#
# y-news is a Python (virtualenv) Streamable-HTTP MCP server, NOT a yagentd
# plugin: it holds no Y session and never touches the plugin socket. The
# llm_bridge Analyst connects to its MCP endpoint (host/port from config.json,
# default 127.0.0.1:8091) and republishes it to the user as the /ynews skill.
#
# What it does:
#   1. Create/refresh a virtualenv and install requirements.txt into it.
#   2. (--system) copy the package to a prefix and seed /etc config.
#   3. Ensure data + log dirs exist.
#   4. (--enable-service) render and load the launchd / systemd unit so the
#      server auto-starts and restarts on failure.
#
# What it does NOT do:
#   * Install or configure the llm_bridge Analyst that consumes it — see
#     ../llm_bridge/scripts/install.sh.
#
# Updating a running service (code + deps; config + venv/unit reused):
#   --update stops the service, refreshes the Python package, reinstalls
#   requirements into the existing venv, and starts the service again. config.json
#   is NOT rewritten: a system install carries deployment-specific values (e.g. an
#   absolute store.db_path — the shipped relative "data/ynews.db" resolves against
#   /etc, which is not writable), so refreshing it would break the service. Edit
#   config.json yourself when it changes. The virtualenv and service unit are
#   reused as-is, so a deployed service keeps its identity and just picks up the
#   new code + deps. In user mode the service already runs from this checkout, so
#   only the deps are re-synced; in --system mode it re-copies y_news/ +
#   requirements.txt into the prefix first. All other flags (--python/--config/
#   --no-venv/…) are ignored when --update is given.
#
# Usage:
#   ./scripts/install.sh                       # user mode: venv + deps only
#   ./scripts/install.sh --enable-service      # + load LaunchAgent / systemd --user
#   ./scripts/install.sh --system --enable-service   # system-wide (Linux, root)
#   ./scripts/install.sh --update              # restart w/ latest code (user mode)
#   sudo ./scripts/install.sh --system --update      # same, system install
#   ./scripts/install.sh --python python3.11   # interpreter used to build the venv
#   ./scripts/install.sh --config FILE         # seed FILE as config.json
#   ./scripts/install.sh --no-venv             # reuse an existing venv as-is
#   ./scripts/install.sh --no-start            # install the unit but don't start it
#   ./scripts/install.sh --run-as-user USER    # account the service runs as (system mode)
#
# Config seeding: a first install copies config.example.json to config.json
# when only the example is present — the shape the SDK package ships in, since
# the archive carries every module's defaults as an example and never a live
# config file. An existing config.json is never overwritten.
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
# With the job booted out, a y-news still running this venv's module with this
# config is one launchd abandoned (see below): it would keep the port and make
# every new copy fail to bind. Stop it; SIGKILL if it hasn't gone in 10 s.
launchd_stop_strays() {        # <python> <config>
    local want="$1 -m ${module} --config $2" pids p alive i
    pids="$(ps -axo pid=,command= | awk -v want="${want}" 'index($0, want) && $0 !~ /awk -v/ {print $1}')"
    [[ -n "${pids}" ]] || return 0
    echo "[install] stopping y-news left running outside launchd (pid $(echo ${pids}))"
    kill ${pids} 2>/dev/null || true
    for i in $(seq 1 40); do
        alive=""
        for p in ${pids}; do kill -0 "${p}" 2>/dev/null && alive=1; done
        [[ -n "${alive}" ]] || return 0
        sleep 0.25
    done
    kill -9 ${pids} 2>/dev/null || true
}

# RunAtLoad starts the job on bootstrap. Never follow it with `kickstart -k`:
# a kill that lands while launchd is still spawning the job can make launchd
# lose the new process ("could not get audit token", then "Abandoning PID ...
# and its process group" ~9 s later). That copy keeps serving and holds the
# port, while KeepAlive respawns copies that fail to bind: a crash loop behind
# a working server.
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

svc="y-news"
label="com.ycomm.y-news"
module="y_news.main"

do_service=0
no_start=0
build_venv=1
do_update=0
install_mode="user"
run_as_user=""
python_bin="python3"
python_explicit=0
config_src=""

show_help() { sed -n '3,48p' "$0"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --update)           do_update=1;            shift ;;
        --enable-service)   do_service=1;           shift ;;
        --no-start)         no_start=1;             shift ;;
        --no-venv)          build_venv=0;           shift ;;
        --system)           install_mode="system";  shift ;;
        --run-as-user)
            [[ $# -ge 2 ]] || { echo "missing value for --run-as-user" >&2; exit 1; }
            run_as_user="$2"; shift 2 ;;
        --python)
            [[ $# -ge 2 ]] || { echo "missing value for --python" >&2; exit 1; }
            python_bin="$2"; python_explicit=1; shift 2 ;;
        --config|--config-file)
            [[ $# -ge 2 ]] || { echo "missing value for --config" >&2; exit 1; }
            config_src="$2"; shift 2 ;;
        -h|--help)          show_help; exit 0 ;;
        *) echo "unknown flag: $1" >&2; exit 1 ;;
    esac
done

uname_s="$(uname -s)"

# ---------------------------------------------------------------------------
# Resolve mode-specific paths.
#   user mode   → run in place from the repo checkout, venv under the checkout.
#   system mode → copy the package to /opt, config in /etc, data in the prefix.
# ---------------------------------------------------------------------------
if [[ "${install_mode}" == "system" ]]; then
    [[ "${uname_s}" == "Linux" ]] || { echo "--system is only supported on Linux" >&2; exit 1; }
    [[ "${EUID}" -eq 0 ]] || { echo "--system requires root; re-run with sudo" >&2; exit 1; }
    [[ -z "${run_as_user}" ]] && run_as_user="${SUDO_USER:-${USER}}"

    workdir="/opt/${svc}"
    config_dir="/etc/${svc}"
    data_dir="${workdir}/data"
    log_dir="/var/log/${svc}"
    systemd_unit_dir="/etc/systemd/system"
    unit_path="${systemd_unit_dir}/${svc}.service"
    user_directive="User=${run_as_user}"
    wanted_by="multi-user.target"
    ctl() { systemctl "$@"; }
else
    [[ -z "${run_as_user}" ]] || echo "[install] note: --run-as-user is ignored in user mode"
    workdir="${repo_dir}"
    config_dir="${repo_dir}"
    data_dir="${repo_dir}/data"
    user_directive=""
    wanted_by="default.target"
    ctl() { systemctl --user "$@"; }
    case "${uname_s}" in
        Darwin)
            log_dir="${data_dir}"
            launch_agents_dir="${HOME}/Library/LaunchAgents"
            plist_path="${launch_agents_dir}/${label}.plist"
            ;;
        Linux)
            log_dir="${data_dir}"
            systemd_unit_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
            unit_path="${systemd_unit_dir}/${svc}.service"
            ;;
        *) echo "unsupported platform: ${uname_s}" >&2; exit 1 ;;
    esac
fi

venv_dir="${workdir}/.venv"
venv_python="${venv_dir}/bin/python"
config_path="${config_dir}/config.json"

# Defaults to seed a first install from. In the source tree that is the checked-in
# config.json; in an SDK package it is config.example.json, because the archive
# ships every module's defaults as an example and never a live config file.
# Falling back rather than choosing by layout keeps one code path for both.
default_seed=""
if [[ -f "${repo_dir}/config.json" ]]; then
    default_seed="${repo_dir}/config.json"
elif [[ -f "${repo_dir}/config.example.json" ]]; then
    default_seed="${repo_dir}/config.example.json"
fi

# ---------------------------------------------------------------------------
# Interpreter check.
#
# Every `mcp` release is Requires-Python >=3.10 and this service targets 3.11+,
# but the default here is the bare name `python3` — which in a script's
# environment is very often macOS's /usr/bin/python3 (3.9), even when a newer
# one comes first on your interactive PATH. Without this check the venv is built
# anyway and pip fails with "No matching distribution found for mcp<2,>=1.2.0",
# leaving a half-built .venv that every later run then silently reuses.
# ---------------------------------------------------------------------------
min_python="3.11"
min_python_tuple="$(printf '%s' "${min_python}" | tr '.' ',')"

python_version_ok() {
    [[ -n "${1:-}" ]] || return 1
    "$1" -c "import sys; raise SystemExit(0 if sys.version_info >= (${min_python_tuple}) else 1)" \
        2>/dev/null
}

python_version_of() {
    "$1" -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null || true
}

if ! python_version_ok "${python_bin}"; then
    found="$(python_version_of "${python_bin}")"
    if [[ ${python_explicit} -eq 1 ]]; then
        echo "[install] --python ${python_bin} is Python ${found:-unusable}; ${svc} needs ${min_python} or newer" >&2
        exit 1
    fi
    # Before giving up, look for a newer one: PATH first, then the usual install
    # prefixes, which a non-login shell's PATH often misses.
    replacement=""
    for cand in python3.16 python3.15 python3.14 python3.13 python3.12 python3.11 \
                /opt/homebrew/bin/python3.1[1-9] /opt/homebrew/bin/python3 \
                /usr/local/bin/python3.1[1-9] /usr/local/bin/python3 \
                /Library/Frameworks/Python.framework/Versions/3.1[1-9]/bin/python3; do
        cand_path="$(command -v "${cand}" 2>/dev/null || true)"
        [[ -n "${cand_path}" ]] || continue
        if python_version_ok "${cand_path}"; then replacement="${cand_path}"; break; fi
    done
    if [[ -z "${replacement}" ]]; then
        echo "[install] ${python_bin} is Python ${found:-unusable} and ${svc} needs ${min_python}+ (its mcp dependency is Requires-Python >=3.10)." >&2
        if [[ "${uname_s}" == "Darwin" ]]; then
            echo "[install] Install one:  brew install python@3.13   then re-run, or pass --python /path/to/python3.13" >&2
        else
            echo "[install] Install one:  sudo apt install python3.13 python3.13-venv   (or your distro's equivalent), or pass --python /path/to/python3.13" >&2
        fi
        exit 1
    fi
    echo "[install] ${python_bin} is Python ${found:-unusable}; using ${replacement} instead (needs ${min_python}+)"
    python_bin="${replacement}"
fi

# A venv built by an older interpreter is unusable, and both the normal path and
# --update would otherwise reuse it ("reusing virtualenv") and fail in pip.
if [[ -x "${venv_python}" ]] && ! python_version_ok "${venv_python}"; then
    stale="$(python_version_of "${venv_python}")"
    if [[ ${do_update} -eq 1 ]]; then
        echo "[update] venv at ${venv_dir} is Python ${stale:-unknown}, needs ${min_python}+ — re-run without --update to rebuild it" >&2
        exit 1
    fi
    if [[ ${build_venv} -eq 0 ]]; then
        echo "[install] --no-venv, but the venv at ${venv_dir} is Python ${stale:-unknown} and ${min_python}+ is required" >&2
        exit 1
    fi
    echo "[install] venv at ${venv_dir} is Python ${stale:-unknown} (needs ${min_python}+) — removing it so it is rebuilt"
    rm -rf "${venv_dir}"
fi

# ---------------------------------------------------------------------------
# --update: refresh an existing install in place. Stop → replace the Python
# package, reinstall requirements into the existing venv → start. The venv,
# service unit, and config.json are all reused as-is. config.json is NOT
# overwritten: in a system install it carries deployment-specific values (e.g.
# an absolute store.db_path pointing at the writable data dir — the shipped
# relative path resolves against /etc and is not writable), so rewriting it from
# the repo would break the service. Edit config.json yourself when it changes.
# ---------------------------------------------------------------------------
if [[ ${do_update} -eq 1 ]]; then
    [[ -x "${venv_python}" ]] || {
        echo "[update] no venv at ${venv_dir} — run a full install first" >&2; exit 1; }

    # 1. Stop the running service.
    case "${uname_s}" in
        Darwin)
            [[ -f "${plist_path}" ]] || {
                echo "[update] LaunchAgent not installed: ${plist_path} — run --enable-service first" >&2; exit 1; }
            launchd_stop_wait "${plist_path}"
            launchd_stop_strays "${venv_python}" "${config_path}"
            echo "[update] stopped LaunchAgent ${label}"
            ;;
        Linux)
            [[ -f "${unit_path}" ]] || {
                echo "[update] service unit not installed: ${unit_path} — run --enable-service first" >&2; exit 1; }
            ctl stop "${svc}.service" 2>/dev/null || true
            echo "[update] stopped ${svc}.service"
            ;;
    esac

    # 2. Refresh the Python package + requirements. System mode re-copies y_news/
    #    and requirements.txt into the /opt prefix; user mode already runs from
    #    this checkout, so only the deps are (re)synced into the venv.
    if [[ "${install_mode}" == "system" ]]; then
        [[ -d "${workdir}" ]] || {
            echo "[update] prefix ${workdir} missing — run a --system install first" >&2; exit 1; }
        echo "[update] refreshing package → ${workdir}/y_news"
        rm -rf "${workdir}/y_news"
        cp -R "${repo_dir}/y_news" "${workdir}/"
        cp "${repo_dir}/requirements.txt" "${workdir}/requirements.txt"
        chown -R "${run_as_user}:$(id -gn "${run_as_user}")" "${workdir}/y_news" "${workdir}/requirements.txt"
    else
        echo "[update] user mode: service runs from ${repo_dir}/y_news (no copy needed)"
    fi
    echo "[update] syncing requirements into the venv"
    "${venv_python}" -m pip install --quiet --upgrade pip
    "${venv_python}" -m pip install --quiet -r "${workdir}/requirements.txt"

    # 3. Start it back up (unit + config unchanged, so no daemon-reload / re-render).
    case "${uname_s}" in
        Darwin)
            launchd_start "${plist_path}"
            echo "[update] restarted LaunchAgent ${label}"
            ;;
        Linux)
            ctl start "${svc}.service"
            echo "[update] restarted ${svc}.service"
            ;;
    esac
    echo "[update] done (config left untouched: ${config_path})"
    exit 0
fi

# ---------------------------------------------------------------------------
# System mode: stage the package into the prefix (in-place for user mode).
# ---------------------------------------------------------------------------
if [[ "${install_mode}" == "system" ]]; then
    mkdir -p "${workdir}" "${config_dir}"
    echo "[install] staging package → ${workdir}"
    # Replace, not merge: a module removed upstream must not stay importable.
    rm -rf "${workdir:?}/y_news"
    cp -R "${repo_dir}/y_news" "${workdir}/"
    cp "${repo_dir}/requirements.txt" "${workdir}/requirements.txt"
fi

# ---------------------------------------------------------------------------
# Virtualenv + dependencies.
# ---------------------------------------------------------------------------
if [[ ${build_venv} -eq 1 ]]; then
    if [[ ! -x "${venv_python}" ]]; then
        echo "[install] creating virtualenv → ${venv_dir}"
        "${python_bin}" -m venv "${venv_dir}"
    else
        echo "[install] reusing virtualenv ${venv_dir}"
    fi
    echo "[install] installing requirements into the venv"
    "${venv_python}" -m pip install --quiet --upgrade pip
    "${venv_python}" -m pip install --quiet -r "${workdir}/requirements.txt"
else
    [[ -x "${venv_python}" ]] || { echo "[install] --no-venv but no venv at ${venv_dir}" >&2; exit 1; }
    echo "[install] reusing existing venv ${venv_dir} (--no-venv)"
fi

# ---------------------------------------------------------------------------
# Config. In user mode the checked-in config.json is used in place; in system
# mode we seed /etc from --config (or the checked-in default) once.
# ---------------------------------------------------------------------------
if [[ "${install_mode}" == "system" ]]; then
    if [[ -f "${config_path}" && -z "${config_src}" ]]; then
        echo "[install] config exists, leaving as-is: ${config_path}"
    else
        seed_src="${config_src:-${default_seed}}"
        [[ -n "${seed_src}" && -f "${seed_src}" ]] \
            || { echo "[install] no config to seed from (looked for ${repo_dir}/config.json and ${repo_dir}/config.example.json)" >&2; exit 1; }
        refuse_link "${config_path}"
        cp "${seed_src}" "${config_path}"
        chmod 600 "${config_path}"
        echo "[install] seeded config ${seed_src} → ${config_path}"
    fi
elif [[ -n "${config_src}" ]]; then
    [[ -f "${config_src}" ]] || { echo "[install] --config file not found: ${config_src}" >&2; exit 1; }
    if [[ "$(cd "$(dirname "${config_src}")" && pwd)/$(basename "${config_src}")" != "${config_path}" ]]; then
        cp "${config_src}" "${config_path}"
        echo "[install] installed config ${config_src} → ${config_path}"
    fi
elif [[ ! -f "${config_path}" ]]; then
    # SDK package: only config.example.json is present. The service unit runs
    # `--config ${config_path}`, so seed it now or the unit starts against a
    # file that does not exist. Never overwrites: a tuned config always wins.
    [[ -n "${default_seed}" ]] \
        || { echo "[install] no config.json and no config.example.json in ${repo_dir}" >&2; exit 1; }
    cp "${default_seed}" "${config_path}"
    echo "[install] seeded config ${default_seed} → ${config_path}"
fi

mkdir -p "${data_dir}" "${log_dir}"

if [[ "${install_mode}" == "system" ]]; then
    chown -R "${run_as_user}:$(id -gn "${run_as_user}")" "${workdir}" "${config_dir}" "${data_dir}" "${log_dir}"
fi

# ---------------------------------------------------------------------------
# Service unit (optional).
# ---------------------------------------------------------------------------
if [[ ${do_service} -eq 0 ]]; then
    echo "[install] venv ready. Enable the service with --enable-service, or run manually:"
    echo "  ${venv_python} -m ${module} --config ${config_path}"
    echo "[install] done"
    exit 0
fi

if [[ "${install_mode}" == "system" ]]; then
    read -r -d '' hardening <<'EOF' || true
NoNewPrivileges=true
PrivateTmp=true
ProtectHome=true
ProtectSystem=strict
ProtectControlGroups=true
ProtectKernelTunables=true
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
ReadWritePaths=@DATA_DIR@ @LOG_DIR@
EOF
else
    hardening=""
fi

case "${uname_s}" in
    Darwin)
        mkdir -p "${launch_agents_dir}"
        sed \
            -e "s|@PYTHON@|${venv_python}|g" \
            -e "s|@CONFIG_PATH@|${config_path}|g" \
            -e "s|@WORKDIR@|${workdir}|g" \
            -e "s|@LOG_DIR@|${log_dir}|g" \
            "${repo_dir}/packaging/launchd/${label}.plist.in" \
            > "${plist_path}"
        chmod 644 "${plist_path}"
        launchd_stop_wait "${plist_path}"
        launchd_stop_strays "${venv_python}" "${config_path}"
        if [[ ${no_start} -eq 1 ]]; then
            echo "[install] installed LaunchAgent (not started): ${plist_path}"
        else
            launchd_start "${plist_path}"
            echo "[install] loaded LaunchAgent ${plist_path}"
        fi
        ;;
    Linux)
        mkdir -p "${systemd_unit_dir}"
        sed \
            -e "s|@PYTHON@|${venv_python}|g" \
            -e "s|@CONFIG_PATH@|${config_path}|g" \
            -e "s|@WORKDIR@|${workdir}|g" \
            -e "s|@DATA_DIR@|${data_dir}|g" \
            -e "s|@LOG_DIR@|${log_dir}|g" \
            -e "s|@USER_DIRECTIVE@|${user_directive}|g" \
            -e "s|@WANTED_BY@|${wanted_by}|g" \
            "${repo_dir}/packaging/systemd/${svc}.service.in" \
            > "${unit_path}"
        # Expand the multi-line @HARDENING@ block (system mode only).
        HARDENING_BLOCK="${hardening}" DATA_DIR="${data_dir}" LOG_DIR="${log_dir}" \
            perl -0pi -e '
                my $h = $ENV{HARDENING_BLOCK} // "";
                $h =~ s/\@DATA_DIR\@/$ENV{DATA_DIR}/g;
                $h =~ s/\@LOG_DIR\@/$ENV{LOG_DIR}/g;
                if ($h ne "") { s/\@HARDENING\@/$h/g; }
                else          { s/^\@HARDENING\@\n//m; }
            ' "${unit_path}"
        chmod 644 "${unit_path}"
        ctl daemon-reload
        if [[ ${no_start} -eq 1 ]]; then
            ctl enable "${svc}.service"
            echo "[install] enabled (not started): ${unit_path}"
        else
            ctl enable "${svc}.service"
            # `enable --now` does not restart an already-running unit, so a
            # reinstall would keep serving the old code on the old port and
            # config. Restart starts it when stopped, too — the same as the
            # launchd path above.
            ctl restart "${svc}.service"
            echo "[install] enabled + restarted ${unit_path}"
        fi
        ;;
esac

echo "[install] done"
