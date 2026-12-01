# dLua 使用说明

Linux 平台 Lua 动态调试器 **dLua** 的详细使用说明与命令手册。

[English Usage Guide](usage.md)

---

## 1. 原理与架构

dLua 通过动态注入工具（`hookso`）将调试扩展动态库 `dluaagent.so` 注入到正在运行的目标 Lua 进程中，并通过 System V IPC 消息队列与前端控制台 `dlua` 建立双向通信，从而实现非侵入式动态在线调试。

```text
+------------------+         +--------------------+
|   目标业务进程   | <====== |    dlua 控制台     |
| (已运行的 Lua VM)| 消息队列| (通过类 GDB 指令   |
|  +dluaagent.so   |   IPC   |  进行交互式调试)   |
+------------------+         +--------------------+
```

---


## 附加前置条件

- 编译产物：`dlua`、`dluaagent.so`（由 `./build.sh` 生成）
- 来自 [esrrhs/hookso](https://github.com/esrrhs/hookso) 的 `hookso`（无 git submodule）
- `PATH` 上可用的 `gdb`（地址查找）
- ptrace/Yama：目标进程须可被附加（冒烟/CI 中通常设置 `kernel.yama.ptrace_scope=0`）

### 路径与环境变量

| 变量 / 位置 | 作用 |
|---|---|
| `$DLUA_HOOKSO` | `hookso` 可执行文件的显式路径 |
| `$DLUA_AGENT` | 供 `dlopen` 的 `dluaagent.so` 显式路径 |
| `dlua` 同目录 / `./` / `PATH` | `hookso` 与 agent 的回退查找顺序 |

非交互注入冒烟测试见 `./scripts/smoke_attach.sh`。

## 2. 快速使用步骤

1. **运行待调试的 Lua 程序**：
   ```bash
   lua test.lua
   ```
   记录进程的 PID（假设为 `1234`）。

2. **使用 dlua 附加到目标进程**：
   ```bash
   ./dlua 1234
   ```
   附加成功后将输出：
   ```text
   attach to 1234 ok, use ctrl+c to input command, eg: h
   ```

3. **交互式调试**：
   - 随时按 `Ctrl+C` 中断程序运行，进入 `(dlua)` 命令行交互提示符。
   - 输入调试命令（如 `h`, `bt`, `b`, `p`, `n`, `s`, `c` 等）。
   - 执行中若需再次输入命令，直接按 `Ctrl+C` 即可随时唤起命令行。

4. **退出调试器**：
   ```text
   (dlua) q
   ```

---

## 3. 调试命令速查表

| 命令 | 参数格式 | 功能描述 | 示例 |
|---|---|---|---|
| `h` | 无 | 显示命令帮助与支持列表 | `h` |
| `q` | 无 | 退出调试并从目标进程分离 | `q` |
| `bt` | 无 | 显示当前调用堆栈 | `bt` |
| `b` | `<文件:行号>` / `<文件 行号>` / `<行号>` / `<函数>` `[if ...]` | 添加文件行断点、函数断点或条件断点 | `b test.lua:34`<br>`b test.lua 34`<br>`b 34`<br>`b my_func`<br>`b test.lua:34 if [a,b] a+b==10` |
| `tbreak` / `tb` | 同 `b` | 临时断点，命中后自动删除 | `tb test.lua:40` |
| `i b` | 无 | 罗列当前断点列表及命中统计 | `i b` |
| `i locals` / `i l` | 无 | 显示当前栈帧局部变量（需 step 模式） | `i locals` |
| `n` | 无 | 单步跳过（步过当前行） | `n` |
| `s` | 无 | 单步步入（进入函数内部） | `s` |
| `c` | 无 | 继续运行程序 | `c` |
| `until` / `u` | `[行号]` | 运行到指定行（或下一行/离开栈帧） | `until`<br>`u 50` |
| `fin` | 无 | 执行直到跳出当前函数 | `fin` |
| `dis` | `[编号]` | 禁用指定断点（省略则禁用所有断点） | `dis 1`<br>`dis` |
| `en` | `[编号]` | 启用指定断点（省略则启用所有断点） | `en 1`<br>`en` |
| `d` | `[编号]` | 删除指定断点（省略则删除所有断点） | `d 1`<br>`d` |
| `p` | `[表达式]` / `[变量表] 表达式` | 计算并打印变量或表达式 | `p year`<br>`p _G.test`<br>`p [tmp] tmp.abc` |
| `l` | `[半径行数]` | 查看当前行周围的源码 | `l`<br>`l 20` |
| `f` | `<帧编号>` | 选择栈帧（编号从 `bt` 查看） | `f 0`<br>`f 1` |
| `set` | `变量 = 值` / `[变量表] 表达式 = 值` | 修改局部/Upvalue/全局变量值 | `set year=1234`<br>`set _G.test=1`<br>`set [tmp] tmp.a=2` |
| `r` | `<代码>` / `[变量表] 代码` | 实时执行任意 Lua 代码片段 | `r print("hello")`<br>`r [tmp] tmp[1]=2` |

---

## 4. 典型使用示例

### 4.1 人性化断点空格语法
支持文件与行号之间使用冒号或空格/Tab 分隔；行号必须为数字：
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
非法位置（如 `b test.lua:abc`、`b :10`）会报错拒绝。文件名可以以命令字母开头（如 `b bug.lua:10`）。

### 4.2 设置条件断点
方括号 `[...]` 内声明需要从当前栈帧/作用域提取的变量名，后续表达式可直接使用这些变量参与计算：
```text
(dlua) b string_time_to_unix_time_with_tz if [tz] tz == 800
(dlua) b test.lua 43 if [time_sec] time_sec > 1000000
```

### 4.3 查看调用堆栈与栈帧切换
```text
(dlua) bt
0 in string_time_to_unix_time at test.lua:23
1 in ? at test.lua:59
2 in ? at [C]:-1

(dlua) f 1
#1 ? at test.lua:59
59 local begin_time1 = string_time_to_unix_time("2020-11-02 00:00:00")
```

### 4.4 变量查看与递归格式化表结构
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

### 4.5 运行时修改变量与执行代码
```text
(dlua) set year = 2026
(dlua) set [tmp] tmp[1] = 99
(dlua) r print("debugging PID:", os.getenv("PID"))
```

## GDB 风格命令名与栈帧导航

保留全部旧别名，并支持完整命令名：
`help/h`、`backtrace/bt/where`、`break/b`、`info/i`、`next/n`、
`step/s`、`continue/c`、`disable/dis`、`enable/en`、`delete/d`、
`print/p`、`list/l`、`frame/f`、`finish/fin`、`quit/q`。
仅支持明确列出的别名，不支持 GDB 的任意前缀缩写；`print` 使用 Lua 表达式语义，
按选中帧的局部变量/上值/全局变量求值，仍兼容原有 `[names]` 显式捕获语法。

在暂停状态下：
- `frame [N]`：不带参数显示当前帧；带参数选择第 N 帧（0 为最内层）。
- `up [N]` / `down [N]`：向调用者/被调用者移动 N 帧，默认 1。
  非法、负数或越界请求不会改变选择。
- `info frame`：显示选中帧和源码行。
- `info args`：显示选中帧的具名固定形参，标量格式同 `info locals`；
  不枚举可变参数，table/function 只显示类型，不递归求值。
- `info breakpoints`：等同 `i b`。

`info locals`、`print`、`list` 使用选中帧；每次新暂停重置到第 0 帧。
Lua 已消除的尾调用帧无法重建。运行控制作用于实际执行的协程，选中帧主要作为检查上下文；
不支持硬件 watchpoint 或独立 state 的并发会话。

## 命令文件与挂上执行后立即退出

```sh
dlua --batch -ex bt -p 1234
dlua --batch -ex 'info locals' --eval-command='info args' --pid 1234
dlua --batch -x inspect.dlua -p 1234
dlua --batch-silent --command=inspect.dlua 1234
```

支持 `-p/--pid` 和旧的位置 PID。`-ex/--eval-command`、`-x/--command`
可重复，按参数顺序执行。不带 `--batch` 时先执行启动命令，再进入交互。
`--batch`（也支持 `-batch`）挂上、执行命令、detach 后退出，不进入 readline；
空 batch 只挂上再离开。`--batch-silent` 额外隐藏标准输出，保留诊断及退出码。
`--help` 无需 attach 即可查看语法。

交互提示符下也可以 `source FILE`，文件内容是调试器命令，不是 Lua 源码：

```text
# inspect.dlua
backtrace
frame 0
info args
info locals
source details.dlua
```

每行一条，忽略空行及整行 `#` 注释；不解释行尾注释、shell 展开、文件名引号、
多行 GDB 命令块或分号分隔命令。`source` 后整段是字面文件名，可含空格。
嵌套 source 相对包含它的文件目录解析，最多 8 层；循环引用会报错。
CLI 在 attach 前展开文件；交互 source 在执行前展开；缺失/不可读文件直接失败。
最多 10000 条展开命令，每条最多 1022 字节。

脚本现在可执行已有交互检查和修改命令，包括断点创建/删除/启停、condition、set、r，
以及 step/next/continue/until/finish。q/quit 提前结束序列。
检查/修改命令保持同一栈快照；运行控制释放快照，只有协程真正到达下一个暂停点才 ACK。
continue 需要可达断点，否则 8 秒后报错（客户端等待上限 10 秒），不会把“已派发”冒充成功。
最外层 Lua 帧不能 finish。超时只能在 VM hook 得到执行时检查，无法强行打断无限 Lua/C 调用。
已暂停时 source 成功后停在最后一个暂停点；超时可能取消运行控制。从运行状态启动的 batch
在退出前恢复目标继续运行。

遇错立即停止后续命令。CLI 退出码：0 成功；2 参数/命令文件展开失败；
1 挂载、命令、IPC 超时或 detach 失败。命令完成有明确代理 ACK，不靠 sleep 猜测。
每条响应等待最多 10 秒，失联的脚本快照等待最多 15 秒，外部 gdb/hookso 与
退出等待也有上限。仍需 Lua VM 运行至 hook、具备 ptrace 权限；单次命令退出
不代表硬实时“瞬间”保证。print 沿用 Lua 表达式语义，有副作用且不是沙箱；
表达式自身陷入 Lua/C 死循环无法安全强制中断。

正常 detach 恢复已捕获协程的 hook，并清理 CLI 持有的 IPC 队列和路径文件。
客户端 PID 租约让后续 Lua hook 检测已死亡/僵尸 CLI，恢复 hook 并接管清理遗留 IPC。
若目标阻塞在 C 中，hook 无法及时执行；CLI 在代理/租约装好前被杀也不能保证清理。
detach 超时/失败返回非零。动态库仍保留映射，详见下方可达性边界。每个目标只支持串行单会话。

CI 的 Lua 5.3/5.4 单测/场景测试覆盖解析、真实 Lua 栈快照 ACK 与运行控制；两个版本的 attach
任务都运行带超时的真实 CLI 批量测试 `scripts/smoke_batch.sh`，覆盖嵌套 source、
静默输出、错误码以及目标存活和再次挂载。

## 条件、上值与求值安全

- `info upvalues` 查看选中函数的捕获值，复杂对象只展示类型摘要。
- `break file.lua:10 if x > 2` 在命中帧用 Lua 表达式判断；局部变量优先于上值，
  上值优先于全局，包括 nil 对同名全局的遮蔽。
- `condition N x > 3` 修改条件；`condition N` 清除条件；仍支持显式 `[x] x > 3` 语法。
- 非法条件不会替换旧断点条件；非法断点号、编译/运行错误会传回 batch。
  条件运行错误会暂停供检查，并使正在等待的脚本 continue 失败。
- `print x + captured` 在选中帧的词法快照中求值；print 报错恢复 Lua 栈，不销毁调试会话，
  但 batch 仍遇错即停。print/条件里的调用或元方法可能修改目标；没有沙箱、回滚，
  不能安全中断任意无限 Lua/C 调用。

## 协程与多 state 生命周期边界

attach 使用公开 Lua API 扫描 registry/全局表、可达闭包上值、userdata 值及可见 Lua 帧，
不调用元方法；发现已有协程后 pin 住并保存各自 hook/mask/count。detach 再扫描并恢复，
包括 attach 后从未执行过的休眠协程。应用自行替换过的 hook 会保留；新协程继承的调试 hook
回退到所选 state 的原 hook。pin 住的协程在 detach 前不会被 GC；整个 state 关闭时通过
registry finalizer 清空代理指针。

扫描最多 20000 个值、深度 48，达到上限会警告。不能遍历 Lua 私有 GC 链表、宿主持有的
不透明裸指针或被活动 Lua 帧遮住的宿主栈槽；求值产生且被目标保留的闭包也可能引用代理回调。
因此不宣称发现所有线程或可以安全 dlclose，恢复已知 hook 后动态库仍保留映射，勿外部强卸载。
独立 lua_State 并发调试仍不支持：第二次 start 被拒绝且不改其 hook；正常 detach 后可改挂
另一个 state，宿主须串行调用调试 API。

## 自检与版本化打包

`dlua --version` 显示版本；`dlua --doctor` 只读检查 gdb/hookso/agent 路径，报告 Lua CLI
（嵌入式目标可不需要）及 Yama/ptrace 提示；缺必需工具返回 1。它不能证明目标 Lua ABI、
符号导出或实际 ptrace 权限，不会改系统设置。

```sh
./build.sh
./scripts/package.sh                       # release-packages/dlua-VERSION-linux-ARCH.tar.gz
./scripts/install.sh "$HOME/.local"         # 不用 sudo，解包目录中也能运行
```

安装至 PREFIX/lib/dlua/VERSION，通过 PREFIX/bin/dlua 软链启用；重复安装会替换同版本和
活动软链，可选其他 PREFIX。构建目录已有可执行 hookso 时才一起打包，否则须另装并放 PATH。
包仍依赖平台运行库和对应 Lua 5.3/5.4 ABI，不是通用静态二进制。CI 按 Lua 版本上传独立
artifact，并验证临时前缀安装；Lua 源码增加缓存、有限 curl 重试与固定 SHA-256 校验。
测试目标不再依赖外部 usleep。build.sh 支持 CXX/CPPFLAGS/CXXFLAGS/LDFLAGS/READLINE_LIB
及原 LUA_INC/LUA_LIB 覆盖项。
