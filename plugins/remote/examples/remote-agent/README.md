# Custom-agent examples for Y Remote

Two small programs that talk to the phone through `yagent ask` / `yagent
notify` — exact questions and answers, no terminal guessing.

| File | Shows |
|------|-------|
| `deploy_agent.py` | an agent run under `yagent run` that prints progress and asks before deploying |
| `nightly.sh` | a cron job reporting through a long-running `--no-child` agent |
| `nightly.ps1` | the same as a Windows scheduled task (PowerShell; in the Windows package) |

```sh
# 1. find the paired session to use
yagent session list

# 2a. a supervised agent: the phone sees its output and answers its ask
yagent run --name builder --sessions <id-or-prefix> --mode approve -- \
    python3 deploy_agent.py

# 2b. or a standing agent for scripts and cron, in a terminal of its own
yagent run --name ops --sessions <id-or-prefix> --no-child
# then, from another terminal (or cron):
./nightly.sh
```

On Windows, use `python` for `python3`, keep the standing agent in a window of
its own, and run the PowerShell version from another prompt:

```powershell
yagent run --name builder --sessions <id-or-prefix> --mode approve -- python deploy_agent.py

Start-Process yagent -ArgumentList 'run --name ops --sessions <id-or-prefix> --no-child'   # opens its own window
powershell -ExecutionPolicy Bypass -File nightly.ps1
```

`nightly.ps1` shows how to schedule it with `schtasks`.

On the phone the ask arrives as:

```text
Request yremote_R7K4Q9 · builder: Deploy 1.4.2 to staging?
1) Deploy  2) Don't deploy
Fields:
  replicas — a whole number, default 2
Reply: /builder /answer yremote_R7K4Q9 --select N [--field replicas=…]
Expires in 5 min.
```

`/builder /answer yremote_R7K4Q9 --select 1 --field replicas=3` deploys three.

`yagent ask` prints one JSON result. Exit code 0 means answered, including
"no", so read `selected`. The [Y Remote guide](../../README.md#exact-questions-yagent-ask-and-yagent-notify)
lists the other exit codes.
