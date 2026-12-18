# Memory Link

Memory Link connects an agent to a portable **Agent general memory library**
(a local/UNC directory or a cached git clone) as an **on-demand knowledge
base**. It never injects the library's content into the prompt: Freehand-style
agents stay light and read the specific memory file they need only when a
task actually calls for evidence.

## 1. Memory library manifest

The library declares how to enter it at its root (`memory-link.json`):

```json
{
  "schema": "memory-link/v1",
  "name": "Agent_Package 通用长期记忆库",
  "description": "...",
  "entry": "AGENTS.md",
  "index": "Save_Memory/README.md",
  "write_policy": "长期记忆只写本库 Save_Memory/*.md ..."
}
```

`entry` is the guide to read on demand (hard rules + read table); `index` is
the memory index; `write_policy` states where durable writes go. A library
without a manifest is still linkable when it has `AGENTS.md`.

## 2. Agent-side link (xibe)

Config file: `~/.xibe/memory-link.json` (override `$XIBE_MEMORY_LINK_CONFIG`):

```json
{
  "schema": "memory-link/v1",
  "name": "Agent_Package Memory",
  "source": "E:\\Agent_Package\\Agent_Memory",
  "cache": "",
  "read_only": false
}
```

`source` is a local/UNC directory or a git URL. Remote sources are
cloned/pulled into `cache` (default `~/.xibe/memory-link/<slug>`) only by the
explicit `sync` command (non-interactive, `GIT_TERMINAL_PROMPT=0`); resolution
itself is local.

```text
xibe memory-link status
xibe memory-link path          # print the resolved library root
xibe memory-link link <local-dir|git-url> [--name N] [--cache DIR] [--read-only]
xibe memory-link unlink
xibe memory-link sync
```

**No prompt injection.** `prefill::compose()` adds nothing from Memory Link;
`xibe prompt --json` contains no `<memory-link>` block or library text. The
link is only a portable way to configure/sync/validate the library and resolve
its root. A tiny user-authored pointer in `~/.xibe/AGENTS.md` (or any host's
global guidance) can tell the model where to look and to read on demand — the
library's own files are fetched with the normal file tools/`run_python` when
needed.

## 3. Porting to another agent

1. Point the agent's link config at the same library directory or git remote.
2. Run `xibe memory-link path` (or read the config) to find the root.
3. Let the model read `<root>/AGENTS.md` / `Save_Memory/README.md` only when
   the task needs project state, history, machine config, versions or paths.

The library stays the single source of truth; switching agents never requires
re-teaching project history, and the agent's prompt stays minimal.
