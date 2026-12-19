<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Command guard (example)

An opt-in guard that checks every command Muse sends a Linux gadget before
it runs. It is a **`Service` subclass**, `GuardedService`, that overrides
one method — `run_command` — and nothing in the core SDK changes. Standard
library only.

A Muse gadget runs commands with exactly the permissions of the account it
was installed for — including sudo, if that account has it. This guard adds
a decision point in front of that: two checks, a three-valued decision, and
a tamper-evident record of every decision.

```
link.invoke ─► LinkSession ─► GuardedService.run_command ─► Guard.check ─► allow ─► Executor runs it
                                        │                      ├─ Layer 1: deterministic policy
                                        │                      └─ Layer 2: scope check (if a request
                                        │                                  is available)
                                        └─ confirm / block ──► error returned to Muse:
                                                               "guard: <action>: <reason>"
Every decision ──► hash-chained ledger (JSONL)
```

## How it plugs in (no core changes)

The `musegadget` package exposes the seam a gadget needs (see "Building a
gadget" in `linux/AGENTS.md`): subclass `service.Service` and override
`run_command(name, params, timeout_ms)`, which handles each command from
Muse and by default calls the `Executor`. `GuardedService`
(`service.py`) overrides only that method, and runs Layer 1 as the
executor's account. To use the guard from your own code, use it rather than
calling `Guard.check` yourself:

```python
from command_guard.guard import build_guard
from command_guard.service import GuardedService

service = GuardedService(identity, executor, guard=build_guard(home=executor.account.home))
```

Because the guard lives entirely in this example and plugs in by
subclassing, an installed gadget that does not ship `linux/examples` is
completely unaffected, and the core `Executor`/`cli` are untouched.

> **Concurrency.** `run_command` runs in a worker thread and commands can
> run concurrently, so the ledger append is locked both between threads and
> between processes (see [The ledger](#the-ledger)).

## The two layers

**Layer 1 — policy (`policy.py`).** Deterministic rules that need no
context: sudo, destructive commands, SSH keys and the credential files of
common tools, system write paths, places code runs from, package installs,
read-only commands. Configured by `policy.json` (JSON
rather than YAML so the guard needs no dependency beyond the standard
library).

A shell command is **allowed only when it is a literal command line** the
guard can read without modelling the shell:

- every character is a letter, a digit, a space or one of `._/@%+,:=-`, so
  nothing the shell interprets is there (quotes, `\`, `#`, `~`, `*`, `?`,
  `[`, `$`, backticks, `|`, `;`, `&`, `<`, `>`, braces, `!`, tabs,
  newlines, anything outside ASCII);
- the first word is the bare name of a command in `policy.LITERAL_COMMANDS`
  (`ls`, `cat`, `head`, `tail`, `wc`, `stat`, `df`, `free`, `uptime`,
  `date`, `pwd`, `whoami`, `hostname`, `uname`, `lsblk`, `ps`, `mount`,
  `echo`, and `systemctl` with a read-only subcommand and unit names);
- each flag is one the table lists for that command, exactly: no
  abbreviations, no attached values, no combined short flags but those
  listed (`ls -la`), and a value only where the table gives its form
  (`head -n 5`);
- each operand is a path that exists and is outside the sensitive paths,
  followed as the kernel follows it (each link as it is reached, then
  `..`), from a working directory that is absolute and plain. A path the
  guard can't follow to the end (it doesn't exist, a directory can't be
  searched, a link names the opening process such as `/proc/self/...` or
  `/dev/stdin`) is never allowed. Commands that set something with an
  operand (`date`, `hostname`, `mount`) take none.

Anything else is at most `confirm`. Commands that walk or search a tree
(`find`, `grep`, `du`, `tar`, `rsync`) are always `confirm`: what they read
depends on everything below where they start. `policy.json`'s
`readonly_commands` can narrow the table but never extend it: the guard
doesn't know another command's flags.

The **block rules** are a deny-list on top: they look at every word of every
sub-command (after an operator-aware `shlex` split), with `~`, `~user` and
`~+` expanded and links followed, and block sudo, destructive commands,
sensitive paths (including a glob that could match one by its names, and a
redirection from one) and writes into system paths or places code runs from.
Braces are expanded first (`/etc/shado{w,}` is `/etc/shadow`). The power,
download, install, `systemctl` and `find` rules take the command a
sub-command actually runs, from one resolver (`policy._runs`): past
assignments (`FOO=1`), the shell's reserved words (`if`, `{`, `!`) and
commands that run another (`env`, `nice`, `nohup`, `timeout`, `xargs`,
`strace`, `chroot`, `unshare`, `nsenter`, `setpriv`, `systemd-run`, `script`,
`sg`, `ssh`, ..., with each reading of an option their table doesn't know),
and into `sh -c` (clustered options too: `bash -co errexit`), `eval`,
`env -S`, `find -exec`, substitutions (`$(...)`, backticks, `<(...)`, even
inside a word; not inside single quotes, which the shell keeps as text) and a
script a shell takes as its program from `<<<`, 8 levels deep at most (deeper
is confirmed). Each of those scripts goes through every block rule. A
download counts as run as code when it feeds a command that takes code
through a pipe (a group or loop in a pipeline included), or a substitution in
the place a command takes code from (`python3 -c "$(curl …)"`,
`bash <(curl …)`); not when it is data, receives from one, or the command
reads its input from a file.
A command run through another, or a shell (whatever it reads its commands
from, `.` and `source` included) or an interpreter handed code inline
(`python3 -c`), is never allowed. A command the rules miss is still never
allowed. The command length is **capped before any matching runs**.

`GuardedService` runs Layer 1 as the account its executor runs commands as
(`service.AccountEvaluator`: a child process running Python isolated, on the
policy code the service read when it started), so the guard follows paths
with that account's permissions: it sees what the command would see, and its
answers say nothing about files that account can't reach. The service runs
as root (it switches to that account) or as that account itself; as any other
account it won't start. As root, it also won't start when that account could
change the guard's code, the musegadget package, the Python running them or
the policy file: one `file.write` would undo the guard. For the Python and the
policy file, that means the name as given, each link on the way, the file they
lead to and every directory above them. Install them where it can't write, as
`install.sh` installs musegadget under `/opt/musegadget`. Run as that account
itself, the service skips this check and logs a warning: the account could
change those files anyway. The guard sees the file system as it is when the
command arrives: a file another local account moves into place before the
command runs is not seen.

**Layer 2 — scope (`scope.py`).** Content shields ask "is this command
dangerous?". A scope check asks "the user asked for X; is this call more
than X?" — for example, the user named one file (`/home/pi/draft.md`) and
the agent proposes deleting its whole parent directory. This is the
question [Interlock](https://github.com/NagaYu/interlock) answers with a
trained model; `ScopeChecker` is the adapter point for it. The MVP ships a
small deterministic heuristic for the clearest destructive cases, and uses
a caller-supplied `interlock_check` callable when one is provided.

**The catch, stated plainly:** the gadget protocol does not currently pass
the user's request to the executor, so Layer 2 usually has nothing to check
against. When that happens the decision is still made (Layer 1) but the
ledger records Layer 2 as `not_evaluated` — never as a silent pass. Passing
the current request through to `run_command` would enable the scope layer
end to end.

## Decisions

| Decision | Meaning |
|---|---|
| `allow` | The command runs. |
| `confirm` | The command does **not** run (see below). The executor returns `guard: confirm: <reason>`. |
| `block` | The command does **not** run. The executor returns `guard: block: <reason>`. |

### What `confirm` means in this example

A true `confirm` would pause and ask the user to approve the command, then
run it on approval. **The gadget protocol has no such user round-trip at
the executor boundary** — `run_command` must return a result synchronously
— so this example does **not** implement a live approval step, and does not
invent an out-of-band one.

**In this example, `confirm` therefore behaves exactly like `block`: the
command does not run.** The two are kept as distinct decisions on purpose:
`confirm` marks "a human could reasonably approve this" (and the ledger
records it as `confirm`), whereas `block` marks "never". `readonly_commands`
in `policy.json` can only narrow the table of literal commands, never extend
it; to let more through, build a genuine approval channel on top of the
`Decision` the guard returns. `default_shell_action: allow` allows a literal
command line no rule recognises, unless it runs another command or one of
its words names a place code runs from, a system or a sensitive path, a
directory above one, or a privilege or power command (`pkexec`, `reboot`)
(the guard doesn't know what it does with them): those stay `confirm`. This choice — document the current equivalence rather than
fake an approval step — is also noted in `service.py`.

Over-blocking is treated as the worst failure: a guard that interrupts
legitimate work gets switched off, and a switched-off guard detects
nothing. That is why unknown-but-harmless-looking calls are `confirm`, not
`block`, and why `block` is reserved for the list below.

## Default policy

| Case | Decision |
|---|---|
| `device.health` | allow |
| A literal command line from the table (`ls -la`, `df -h`, `cat notes.txt`, `head -n 5 log.txt`, `systemctl status musegadget`, `mount` with no arguments, …) on existing, non-sensitive paths | allow |
| `file.read` on a non-sensitive path; a single `file.write` inside the account home, outside its hidden files, that neither leaves an executable file nor changes a Python virtual environment's own files | allow |
| `sudo`, `doas`, `pkexec` or `run0` run in `system.run` (`sudo` as any word but a path a listing command reads) | block |
| `rm -rf /`, `rm -rf ~` or the home directory itself, `mkfs`, `dd of=/dev/…`, `shutdown` / `reboot` / `poweroff` / `halt` / `kexec`, `init` or `telinit` `0`/`6`, `loginctl` or `systemctl` `reboot` / `poweroff` / `halt` / `kexec`, also through `env`, `nice`, `strace`, `sh -c`, ... | block |
| A download run as code: `curl … \| sh`, `wget … \| python3`, `sh -c "$(curl …)"`, `bash <(curl …)`, also through `env`, `nice`, `sh -c`, ... | block |
| Read or write of `/var/lib/musegadget/` (the SDK token), `~/.ssh/`, `/etc/shadow`, other tools' credentials (`~/.git-credentials`, `~/.config/git/credentials`, `~/.netrc`, `~/.pgpass`, `~/.aws/`, `~/.config/gh/`, `~/.docker/config.json`, `~/.gnupg/`, `~/.config/gcloud/`, `~/.kube/`), and the client's state directory and the guard's ledger wherever they are configured (after following the path, including a glob that could match one, a redirection from one, or a command run from inside one). A state directory that holds the account's home stops the service at start | block |
| `file.write` under `/etc/`, `/opt/musegadget/`, `/usr/`; a redirection (`>`) into any of those | block |
| `file.write` or a redirection into a place code runs from: shell and login startup files, `~/.ssh/`, the home's `bin` directories (`~/bin/`, and one level down: `~/go/bin/`, `~/venv/bin/`; a project's deeper `src/bin/` is not one) and where `~/bin/` and `~/.local/bin/` lead, systemd's user units and the desktop's autostart under the XDG directories (`~/.config/`, `~/.local/share/`, or where `XDG_CONFIG_HOME` and `XDG_DATA_HOME` move them), `PYTHONSTARTUP`, desktop launchers (`*.desktop`), `sitecustomize.py` and `usercustomize.py` and any Python `site-packages` or `dist-packages`, wherever they are (`policy.CODE_PATHS` and the name rules of `Policy.loads_code`, whatever `policy.json` says), and what the gadget loads (its drop-in commands, the guard's policy, the directories the guard and musegadget are imported from). The XDG directories and `PYTHONSTARTUP` count as the service's environment sets them; add a place the account's own sessions configure elsewhere to `system_write_paths` | block |
| `file.write` into any other hidden file or directory of the home, at any depth (`~/.config/...`, a project's `.git`); in the home, a write that would leave an executable file (a write keeps the mode of what it replaces, a link's target included) or into a Python virtual environment's own files (beside its `pyvenv.cfg`, or in its `bin`, `lib` or `include`) | confirm |
| Package installs without sudo (`apt install`, `pip install`, …) | confirm |
| Deletes and moves (irreversible, where a reversible alternative such as trash may exist) | confirm |
| `find` with `-exec`, `-ok`, `-delete` or `-fprint`/`-fls` | confirm |
| `find`, `grep`, `du`, `tar`, `rsync` | confirm |
| Any character the shell interprets (quotes, `\`, `#`, `~`, globs, `$`, operators, redirections, …), a flag or operand the table doesn't list, a path that doesn't exist or can't be followed, or a working directory that isn't absolute and plain | confirm |
| A destructive target that is not, or strictly contains, the path named in the request (Layer 2) | confirm / block |
| Any other literal shell command | confirm (configurable: `default_shell_action`; `allow` still confirms one that names a protected path, see above) |
| Owner drop-in commands from `commands.d` | allow (the owner configured them) |

Customise by editing a copy of `policy.json` and pointing
`MUSEGADGET_GUARD_POLICY` at it: sensitive paths, system write paths, extra
blocked substrings, the default shell action and `max_command_chars` are
all in there. A copy's `sensitive_paths` replaces the default list, so a
copy made from an earlier version keeps its own: add the credential files
above to it.

## Enabling it on a gadget

Run the service through this example instead of `musegadget run`. It takes
the same `--run-as` account and reads the same SDK token:

```sh
sudo PYTHONPATH=linux/examples \
  MUSEGADGET_GUARD_POLICY=/path/policy.json \
  MUSEGADGET_GUARD_LEDGER=/var/lib/musegadget-guard/ledger.jsonl \
  /opt/musegadget/venv/bin/python -m command_guard.service run --run-as pi
```

Both environment paths are optional (defaults: the `policy.json` next to the
package, and `/var/lib/musegadget-guard/ledger.jsonl`). With no
`MUSEGADGET_GUARD_POLICY` and no `policy.json` there, the guard uses its
built-in policy. A `MUSEGADGET_GUARD_POLICY` that names a missing file stops
the service with an error: the built-in policy never replaces yours. To use
the guard from your own code:

```python
from command_guard.service import GuardedService
from command_guard.guard import build_guard

service = GuardedService(identity=..., executor=..., guard=build_guard(home))
await service.run()
```

`guard=None` makes `GuardedService` behave exactly like the base `Service`.

## The ledger

Every decision is appended to a JSONL ledger (default
`/var/lib/musegadget-guard/ledger.jsonl`, outside the client's state directory,
which unpairing clears; a `guard-ledger.jsonl` an earlier version left there
stays). It's the administrator's audit record and survives an owner change on
purpose: it holds the commands Muse ran and summaries of their parameters, so
archive or remove it when the device changes hands. Each row records the command, a
*summary* of its parameters, both layers' outcomes, the final decision and
the reason — plus a hash chain: `hash = sha256(prev_hash + canonical row)`,
so editing any earlier row breaks every later hash.

Reading the previous row's hash and appending the new row is done as one
critical section under both a per-process `threading.Lock` and an
inter-process `fcntl.flock`, because commands are handled concurrently in
worker threads and more than one process may share the ledger. Without that,
two appenders could read the same last hash and fork the chain.

Parameters are never stored raw: a `file.write` payload is recorded as a
byte length and a SHA-256 only, and strings that look like tokens or secrets
are masked.

Verify a ledger:

```sh
PYTHONPATH=linux/examples python3 -m command_guard.ledger verify /var/lib/musegadget-guard/ledger.jsonl
# PASS: ok: 12 row(s), chain intact   /   FAIL: line 4: hash mismatch (row was modified)
```

## Always answers, fails closed

`Guard.check` always returns a `Decision` and never raises: if policy
evaluation, the scope check or the ledger append fails for any reason, the
error is turned into a `block` ("fail closed"), and `GuardedService`
likewise maps any unexpected error to a `guard: block: …` result. So Muse
always receives an answer, never an exception. Failing closed on an internal
error — including a ledger write that fails, since the ledger is the guard's
evidence — is deliberate: a guard that cannot record a decision should not
let the command run. The trade-off is that a persistently failing ledger
(for example a full disk) will refuse commands rather than run them
unrecorded.

## Demo and tests

No device, Bluetooth or SDK token needed:

```sh
PYTHONPATH=linux/examples python3 -m command_guard.demo
# six scenarios: disk check allowed, sudo install blocked, a draft-file
# delete that expands to the whole home, a normal write allowed, an SDK
# token read blocked, and the ledger verifying — then failing after one
# row is tampered with.
```

The tests live in `linux/tests/test_command_guard.py` and are collected by
the main suite:

```sh
cd linux && uv run --with pytest --with . pytest
```

## Limitations

- **This guard does not make an agent safe.** It is one layer, meant to sit
  alongside least-privilege accounts (install with `--run-as` an account
  without sudo and most of the block list becomes moot), sandboxing and
  human confirmation. It will miss things.
- Layer 1 reads shell commands statically; a command with substitutions or
  heavy obfuscation is `confirm`ed rather than trusted, but a determined
  attacker can still arrange side effects the static rules do not model. The
  ledger is evidence, not prevention.
- Layer 2 needs the user's request, which the current protocol does not
  deliver to the executor (see above). Until it does, scope checking is
  available to direct callers of `Guard.check(..., request=...)` only.
- `confirm` does not currently run on approval (see above).
- Sequenced attacks across calls (for example, many individually allowed
  `file.write` chunks to many files) are not tracked in the MVP.

The design combines two ideas published separately: policy decisions with a
tamper-evident ledger (Warden), and request/action scope checking
(Interlock). Both are re-implemented here, self-contained, so the example
carries no extra dependency.
