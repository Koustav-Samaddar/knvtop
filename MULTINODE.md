# knvtop multi-node setup guide

This guide walks through getting `knvtop --remote` working from a fresh
repo clone — building, installing, and verifying that one node can render
GPU stats from another node in the same TUI.

For background on what was built and why, see the JOURNAL.md adjacent to
this file (gitignored — present only on the original dev box).

## What you'll have at the end

A single `knvtop` binary on each node. The "viewer" node runs:

    knvtop --remote LABEL=ssh-target

…and gets a TUI with both its own GPUs and the remote node's GPUs in one
view, with proper node labels in the device headers and the merged process
list.

The same binary on the "remote" node serves data via:

    knvtop --agent

…spawned automatically over SSH by the viewer node. You don't run that by
hand.

## Terminology

- **Viewer node** — the one where you'll run `knvtop --remote …` and
  watch the TUI.
- **Remote node** — the one whose GPUs you want to see from the viewer.
- **Label** — short name (≤31 chars) you pick for each remote, e.g. `pgx`.
  Appears in the device header and the process list's `DEV` column.
- **SSH target** — what `ssh` will connect to. Can be a hostname (`pgx`),
  a `user@host`, or anything that works as `ssh <target> echo OK`.

You can omit the SSH target if it equals the label
(`--remote pgx` ⇒ `ssh pgx`).

## Requirements

### Both nodes

- Linux (any modern distro). Tested on Ubuntu 24.04 / aarch64.
- An NVIDIA GPU that NVML can talk to, OR any GPU the upstream nvtop
  supports (AMD, Intel, etc.). The remote-aggregation feature is
  vendor-agnostic.
- Same CPU architecture on both nodes if you plan to scp the binary
  between them. If they differ, build separately on each.

### Viewer node only

- Build toolchain: `cmake ≥ 3.18`, a C compiler, `make` or `ninja`.
- Dev headers: `libncurses-dev`, `libdrm-dev`, plus one of
  `libsystemd-dev` or `libudev-dev` (needed for AMD/Intel GPU support;
  harmless to install even if you only have NVIDIA GPUs).
- `python3` (only for the smoke test; not required at runtime).

On Ubuntu / Debian:

    sudo apt update
    sudo apt install -y build-essential cmake \
        libncurses-dev libdrm-dev libsystemd-dev libudev-dev python3

### Both nodes — passwordless SSH

The viewer node needs to be able to reach the remote with SSH without
typing a password. If it can't already:

    # On the viewer node:
    ssh-keygen -t ed25519                 # accept the defaults if you don't have one
    ssh-copy-id user@remote-host

    # Verify (must succeed without prompting):
    ssh -o BatchMode=yes user@remote-host echo OK

If `BatchMode=yes` works, you're done. The aggregation code passes
`-o BatchMode=yes` so any prompt would just hang.

## Step 1 — Clone the repo

On the **viewer node**:

    git clone https://github.com/Koustav-Samaddar/knvtop.git
    cd knvtop
    git checkout feat/multi-node    # the multi-node branch

(If you've already merged the feature into your `master`, that step is
unnecessary.)

## Step 2 — Build

    cmake -B build
    cmake --build build -j$(nproc)

The output is a single binary at `build/src/nvtop`. (The project name on
disk is still `nvtop`; "knvtop" is just the name we use after install to
avoid colliding with a distro's older `nvtop` package.)

If cmake complains about missing dependencies, install the relevant dev
packages from the Requirements section above and re-run.

## Step 3 — Smoke-test the build before installing anywhere

    ./tests/agent_smoke.sh build/src/nvtop

This runs the agent for ~1 second, parses its NDJSON output, then spins
up the consumer side using the local binary as a stand-in remote. Should
finish in <2 seconds with `==> All checks passed`. If this fails, fix it
before deploying — the network layer is the same code path that gets
exercised against real remotes.

## Step 4 — Install on the viewer node

System-wide (recommended; works for any user):

    sudo install -m 0755 build/src/nvtop /usr/local/bin/knvtop

Or per-user (no sudo):

    mkdir -p ~/bin
    install -m 0755 build/src/nvtop ~/bin/knvtop
    # ensure ~/bin is in PATH for your interactive shell — Ubuntu's default
    # ~/.profile already does this if ~/bin exists

Verify:

    knvtop --version       # should report 3.3.2 (or newer)
    knvtop --help | grep remote   # should show the --remote line

## Step 5 — Deploy to each remote node

You have two options. Pick one per remote.

### Option A — System install (needs sudo on remote)

This is the cleanest if you have sudo. The agent ends up in `/usr/local/bin`,
which is in the default non-interactive SSH PATH, so no shell-config
gymnastics are needed.

From the **viewer node**:

    scp build/src/nvtop remote-host:/tmp/knvtop
    ssh remote-host 'sudo install -m 0755 /tmp/knvtop /usr/local/bin/knvtop && rm /tmp/knvtop'

### Option B — User install (no sudo)

Drop it in `~/bin` on the remote. The aggregator already wraps the SSH
command in `bash -lc` precisely so login-shell PATH (which on Ubuntu
includes `~/bin` via `~/.profile`) finds it.

From the **viewer node**:

    ssh remote-host 'mkdir -p ~/bin'
    scp build/src/nvtop remote-host:bin/knvtop

Verify the remote can find it via the login shell (this is the path the
aggregator uses):

    ssh remote-host 'bash -lc "command -v knvtop"'

That should print a path. If it prints nothing, your `~/.profile` doesn't
add `~/bin` to PATH and you'll need either Option A or to fix the profile.

### Verify the remote agent works in isolation

Before involving the consumer, confirm the remote agent emits valid
snapshots when you talk to it directly:

    ( sleep 3 | ssh -o BatchMode=yes remote-host 'bash -lc "knvtop --agent --label test -d 1"' ) | head -2

You should see two lines of NDJSON, each starting with
`{"v":1,"node":"test",…`. If you see nothing, the agent is exiting before
emitting (most likely cause: stdin reaches EOF too fast — the `sleep 3 |`
above keeps it open for the test).

## Step 6 — First run

From the viewer:

    knvtop --remote LABEL=remote-host

…or, if the remote's hostname is the label you want:

    knvtop --remote remote-host

Multiple remotes are additive and repeatable:

    knvtop --remote pgx --remote spark-2=user@spark-2.lab

What you should see:

- A regular `nvtop` TUI for your local GPUs.
- One additional device row per GPU on each remote, with the device
  header prefixed by `[<label>]`.
- A merged process list at the bottom. Local processes show their numeric
  GPU index (e.g. `0`); remote processes show `<label>:<idx>`
  (e.g. `pgx:0`).
- Plot history on the right side updates for both local and remote GPUs.

If a remote falls behind (slow link, agent stalled, SSH dropped), the
remote device's header turns red and shows `[<label>] STALE X.Ys`. Plot
gaps render as literal holes (no interpolation).

## Quick troubleshooting

### "no first snapshot within 5s; this node will be skipped"

The aggregator gave up waiting for the remote agent's first JSON line.
Try, in order:

1. `ssh -o BatchMode=yes remote-host echo OK` — confirms SSH reachable
   and key-based auth working.
2. `ssh -o BatchMode=yes remote-host 'bash -lc "command -v knvtop"'` —
   confirms the agent is reachable from the SSH-spawned shell.
3. `( sleep 3 | ssh -o BatchMode=yes remote-host 'bash -lc "knvtop --agent --label t -d 1"' ) | head -1`
   — confirms the agent itself can produce snapshots.

If steps 1–2 work but 3 produces nothing, the remote build is broken.
Rebuild and redeploy.

### TUI shows STALE and never recovers

Check the consumer's stderr — the worker logs reconnection attempts
there (e.g. `remote[pgx]: ssh session ended; reconnecting in 4s`). The
worker uses exponential backoff (1, 2, 4, 8, 16, 30s), so after long
network blips you may wait up to half a minute for the next attempt.

### Cannot kill remote PID with F9

This is intentional: `kill(remote_pid, sig)` on the viewer would target
an unrelated **local** process with the same numeric PID, since PIDs are
per-machine. The TUI beeps and refuses. To kill a remote process, SSH
in and use `kill` directly — a future version may tunnel this with an
explicit confirmation.

### Two-node aggregation works but I want a third

Just add another `--remote SPEC`. The architecture supports up to
`MAX_REMOTE_NODES` = 8 by default; bump that constant in
`src/extract_gpuinfo_remote.c` if you need more.

### Development affordance: bypass SSH entirely for local testing

Set `KNVTOP_REMOTE_CMD` to a shell command that produces NDJSON snapshots,
and the worker will exec it via `/bin/sh -c` instead of `ssh`. Useful for
iterating without SSH set up:

    KNVTOP_REMOTE_CMD="$PWD/build/src/nvtop --agent --label loopback -d 1" \
        knvtop --remote loopback

Both panels will show the same machine's GPUs (one local, one routed
through the agent). It's the same code path the smoke test uses.

## Configuration footprint

`knvtop` itself reads `~/.config/nvtop/interface.ini` for plot/process
display preferences (vanilla nvtop behaviour). The multi-node feature
does not currently persist remote-node specs in the config file — you
specify them on the command line every run. INI persistence is on the
follow-up list (see JOURNAL.md `What's NOT done`).

## Updating

To pull in upstream nvtop changes plus any local fixes to the multi-node
code:

    git fetch origin
    git checkout feat/multi-node
    git pull
    cmake --build build -j$(nproc)
    sudo install -m 0755 build/src/nvtop /usr/local/bin/knvtop  # local
    # then redeploy to each remote (Step 5).

The agent and consumer must be the same major wire-version (currently
`v=1`). A schema bump would require redeploying both sides.
