# dLua Usage Guide

Detailed usage instructions and command reference for **dLua**, a dynamic GDB-like Lua debugger on Linux.

[中文使用说明 (Chinese)](usage_CN.md)

---

## 1. Overview & Architecture

dLua attaches to an already running Lua process using dynamic library injection (`hookso`). It allows developers to set breakpoints, inspect variables, view stack traces, and modify execution state on the fly with zero modifications to source code.

```text
+------------------+         +--------------------+
|  Target Process  | <====== |    dlua (CLI)      |
| (running Lua VM) | IPC Msg | (interact via GDB- |
|  +dluaagent.so   |  Queue  |  style commands)   |
+------------------+         +--------------------+
```

---


## Limitations

dLua attaches to **one** `lua_State` per session. Multi-state hosts need a separate attach targeting the desired state. Long debugger output is split across SysV messages (`QUEUED_MESSAGE_MSG_LEN` = 1023).


## Prerequisites for attach

- Build products: `dlua`, `dluaagent.so` (from `./build.sh`)
- `hookso` from [esrrhs/hookso](https://github.com/esrrhs/hookso) (no git submodule)
- `gdb` available on `PATH` (address lookup)
- ptrace/Yama: processes must be attachable (`kernel.yama.ptrace_scope=0` in CI/smoke)

### Path / environment

| Variable / location | Purpose |
|---|---|
| `$DLUA_HOOKSO` | Explicit path to `hookso` executable |
| `$DLUA_AGENT` | Explicit path to `dluaagent.so` for `dlopen` |
| next to `dlua` / `./` / `PATH` | Fallback lookup order for `hookso` and the agent |

See also `./scripts/smoke_attach.sh` for a non-interactive inject smoke test.

## 2. Getting Started

1. **Launch your target Lua script**:
   ```bash
   lua test.lua
   ```
   Assume the process PID is `1234`.

2. **Attach using dlua**:
   ```bash
   ./dlua 1234
   ```
   Once attached, you will see:
   ```text
   attach to 1234 ok, use ctrl+c to input command, eg: h
   ```

3. **Interact with the debugger**:
   - Press `Ctrl+C` to interrupt the target and enter the `(dlua)` interactive prompt.
   - Enter commands (e.g. `h`, `bt`, `b`, `p`, etc.).
   - Press `Ctrl+C` whenever you want to issue new commands while running.

4. **Detach and exit**:
   ```text
   (dlua) q
   ```

---

## 3. Command Reference

| Command | Arguments | Description | Example |
|---|---|---|---|
| `h` | None | Display help message and list of supported commands | `h` |
| `q` | None | Detach from target process and exit | `q` |
| `bt` | None | Show current call stack backtrace | `bt` |
| `b` | `<file:line>` / `<file line>` / `<line>` / `<func>` `[if ...]` | Add a line, function, or conditional breakpoint | `b test.lua:34`<br>`b test.lua 34`<br>`b 34`<br>`b my_func`<br>`b test.lua:34 if [a,b] a+b==10` |
| `tbreak` / `tb` | same as `b` | Temporary breakpoint; deleted automatically when hit | `tb test.lua:40` |
| `i b` | None | List current breakpoints and hit counts | `i b` |
| `i locals` / `i l` | None | Show local variables in the selected frame (step mode) | `i locals` |
| `n` | None | Step over to next line | `n` |
| `s` | None | Step into next line / function call | `s` |
| `c` | None | Continue program execution | `c` |
| `until` / `u` | `[line]` | Run until line (or next line / leave frame) | `until`<br>`u 50` |
| `fin` | None | Finish execution of current function call | `fin` |
| `dis` | `[id]` | Disable specific breakpoint (or all if omitted) | `dis 1`<br>`dis` |
| `en` | `[id]` | Enable specific breakpoint (or all if omitted) | `en 1`<br>`en` |
| `d` | `[id]` | Delete specific breakpoint (or all if omitted) | `d 1`<br>`d` |
| `p` | `[expr]` / `[vars] expr` | Print expression / variable value | `p year`<br>`p _G.test`<br>`p [tmp] tmp.abc` |
| `l` | `[count]` | List source code around current line | `l`<br>`l 20` |
| `f` | `<frame_id>` | Select stack frame index (from `bt`) | `f 0`<br>`f 1` |
| `set` | `var = val` / `[vars] expr = val` | Set variable value | `set year=1234`<br>`set _G.test=1`<br>`set [tmp] tmp.a=2` |
| `r` | `<code>` / `[vars] <code>` | Run arbitrary Lua code snippet | `r print("hello")`<br>`r [tmp] tmp[1]=2` |

---

## 4. Detailed Usage Examples

### 4.1 Flexible Breakpoint Syntax
dLua supports flexible spacing (spaces or tabs) between filenames and line numbers around `:`. The line must be digits.
```text
(dlua) b test.lua:23
Breakpoint 0 at file test.lua, line 23, if 
code: local tmp = { 1, 2, { 4, 5 } }

(dlua) b test.lua 23
Breakpoint 1 at file test.lua, line 23, if 
code: local tmp = { 1, 2, { 4, 5 } }

(dlua) b test.lua : 23
Breakpoint 2 at file test.lua, line 23, if 
code: local tmp = { 1, 2, { 4, 5 } }

(dlua) b test.lua: 23
(dlua) b test.lua :23
```
Invalid locations such as `b test.lua:abc` or `b :10` are rejected with a clear error. Filenames may start with the command letter (e.g. `b bug.lua:10`).

### 4.2 Conditional Breakpoints
Variables needed for condition calculation must be declared in square brackets `[...]` to be retrieved from local/upvalue scopes:
```text
(dlua) b string_time_to_unix_time_with_tz if [tz] tz == 800
(dlua) b test.lua:44 if [time_sec, tz] time_sec > 0 and tz ~= nil
```

### 4.3 Call Stack & Frame Inspection
```text
(dlua) bt
0 in string_time_to_unix_time at test.lua:23
1 in ? at test.lua:59
2 in ? at [C]:-1

(dlua) f 1
#1 ? at test.lua:59
59 local begin_time1 = string_time_to_unix_time("2020-11-02 00:00:00")
```

### 4.4 Variable Inspection & Recursive Table Printing
```text
(dlua) p year
"2020"

(dlua) p _G.test
[table: 0x55d7b5ca8150]
  1: 'test1'
  2: 'test2'
  3: 'test3'
  4: 'a\tb\tc'
```

### 4.5 Modifying Variables & Executing Code
```text
(dlua) set year = 2026
(dlua) set [tmp] tmp[1] = 99
(dlua) r print("debugging PID:", os.getenv("PID"))
```

## GDB-compatible command names and frame navigation

Long command names now coexist with all existing short aliases:
`help/h`, `backtrace/bt/where`, `break/b`, `info/i`, `next/n`,
`step/s`, `continue/c`, `disable/dis`, `enable/en`, `delete/d`,
`print/p`, `list/l`, `frame/f`, `finish/fin`, `quit/q`.
These are exact aliases, not GDB-style arbitrary prefix abbreviations.
`print` keeps dLua's existing expression syntax; it is not a new GDB evaluator.

While stopped:
- `frame [N]`: display the selected frame, or select frame N (0 is innermost).
- `up [N]` / `down [N]`: move N frames toward caller/callee (default 1).
  Invalid, negative or out-of-range requests leave selection unchanged.
- `info frame`: display selected frame and source line.
- `info args`: show named fixed parameters in the selected frame, using the
  same scalar formatting as `info locals`. Varargs are not enumerated;
  tables/functions are type summaries, not recursively evaluated.
- `info breakpoints`: same as `i b`.

`info locals`, `print`, and `list` use the selected frame. A new stop resets
selection to frame 0. Tail-called Lua frames cannot be reconstructed.
These changes do not add multi-state sessions, pre-existing coroutine discovery,
hardware watchpoints, or safe unloading of all inherited coroutine hooks.

## Command files and one-shot attach

```sh
dlua --batch -ex bt -p 1234
dlua --batch -ex 'info locals' --eval-command='info args' --pid 1234
dlua --batch -x inspect.dlua -p 1234
dlua --batch-silent --command=inspect.dlua 1234
```

`-p/--pid` and the legacy positional PID are supported. `-ex/--eval-command`
and `-x/--command` may repeat and execute in argument order. Without `--batch`,
startup commands execute before entering the normal interactive debugger.
`--batch` (also `-batch`) attaches, runs the commands, detaches, and exits without
readline. An empty batch only attaches/detaches. `--batch-silent` additionally
suppresses command output on stdout; diagnostics and the exit status remain.
`--help` prints syntax without attaching.

At the interactive prompt, `source FILE` runs an inspection command file:

```text
# inspect.dlua: debugger commands, NOT Lua source
backtrace
frame 0
info args
info locals
source details.dlua
```

One command per line; blank lines and whole-line `#` comments are ignored.
Inline comments, shell expansion, quoting of filenames, multiline GDB command
blocks, and semicolon-separated commands are not interpreted. The remainder of
`source` is the literal filename (spaces allowed). Nested `source` resolves
relative to the containing file, with a depth limit of 8. Files are expanded
before attach for CLI options (before execution for interactive `source`);
missing/unreadable files or cycles fail. Limit: 10000 expanded commands,
1022 bytes per command.

Scripted commands currently support **inspection**: help, bt/backtrace/where,
info (locals, args, frame, breakpoints), frame, up/down, print, list, and their
existing short aliases. `q/quit` ends the sequence. Unsupported commands,
including asynchronous execution-control (`step`, `next`, `continue`, `until`,
`finish`) and mutation (`set`, `r`, breakpoint edits), fail explicitly rather
than pretending to execute. Those remain available interactively.
Each sequence uses a single Lua-hook stack snapshot, keeping frame selection
stable. `source` from an already paused session returns to that paused session.

Execution is fail-fast; later commands are not run after an error. CLI exit
codes: 0 success, 2 invalid arguments/command-file expansion, 1 attach, command,
IPC timeout or detach failure. Commands receive explicit agent acknowledgements,
not guessed success based on elapsed time. Each response wait is bounded to 10s;
an abandoned scripted snapshot expires after 15s. External gdb/hookso calls and
detach waits are bounded too. Attach still needs a running Lua VM hook and ptrace
permissions: this is one-shot operation, **not a hard real-time guarantee**.
`print` retains existing Lua expression semantics, can have side effects, and is
not sandboxed; an expression stuck inside Lua/C cannot be safely interrupted.

On normal exit the original selected-state hook is restored and CLI-owned IPC
queues/path files are removed. The agent library intentionally stays mapped in
the target: dormant coroutines can retain copied hook pointers, so `dlclose`
would be unsafe. A failed/timed-out detach is reported nonzero. Abruptly killing
the CLI is not a guarantee of immediate target recovery or IPC removal.
Only one debugger session per target is supported.

CI runs parser/unit and real-Lua snapshot/ACK tests on Lua 5.3/5.4; the Lua 5.4
attach job also runs bounded real CLI batch tests (`scripts/smoke_batch.sh`),
including nested source, silent output, failures, and target survival/re-attach.
