// In-process lifecycle / architecture tests for the dLua agent.
//
// These are NOT hookso attach tests and do not mock the hook path: they call
// start_agent/stop_agent against real lua_State(s) and real SysV IPC.
// True process-level attach lives in scripts/smoke_attach.sh and
// scripts/smoke_scenarios.sh.
//
// Assertions follow the supported architecture:
//   - one agent session at a time (g_L / g_opening)
//   - Lua 5.3/5.4 lua_newthread copies the current hook to a new coroutine
//   - registry/global/local-reachable coroutines are scanned on attach/detach
//   - known thread hooks are pinned and restored without resuming dormant threads
//
// A process-wide alarm prevents a stuck step-wait loop from hanging CI.

#include "common.h"
#include <cassert>
#include <chrono>
#include <iostream>
#include <atomic>
#include <thread>
#include <vector>
#include <signal.h>
#include <sys/select.h>
#include <sys/msg.h>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

struct BreakPoint {
    std::string file;
    std::string norm_file;
    int line;
    int no;
    bool en;
    int hit;
    bool temporary;
    std::string ifstr;
    std::string iffunc;
    std::vector <std::string> iffuncparam;
};

extern int g_qid_send;
extern int g_qid_recv;
extern lua_State *g_L;
extern int g_pid;
extern int g_opening;
extern int g_step;
extern int g_step_next;
extern int g_step_next_in;
extern int g_step_next_out;
extern int g_until_active;
extern std::vector<BreakPoint> g_blist;

extern "C" int start_agent(lua_State *L, int pid);
extern "C" int stop_agent();
extern "C" int is_stop_agent();
void hook_handler(lua_State *L, lua_Debug *par);
int lastlevel(lua_State *L);
extern int g_step_debug_level;
int process_command(lua_State *, long, char *);
int process_msg(lua_State *, long, char *);
int process_bt_command(lua_State *L);
int process_b_command(lua_State *L, const std::vector<std::string> &result,
                      char data[QUEUED_MESSAGE_MSG_LEN], bool temporary = false);

static const int OPENING_STOP = 0;

#if LUA_VERSION_NUM >= 504
static int resume_co(lua_State *co, lua_State *from, int nargs) {
    int nres = 0;
    return lua_resume(co, from, nargs, &nres);
}
#else
static int resume_co(lua_State *co, lua_State *from, int nargs) {
    return lua_resume(co, from, nargs);
}
#endif

static void alarm_handler(int) {
    const char msg[] = "test_scenarios: TIMEOUT (possible hang)\n";
    ssize_t _n = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)_n;
    _exit(124);
}

static long long now_ms() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               clock::now().time_since_epoch())
        .count();
}

struct Session {
    int pid;
    std::string path1;
    std::string path2;
    int q1;  // CLI send / agent recv  (COMMAND)
    int q2;  // agent send / CLI recv  (LOGIN/SHOW/INPUT)
};

static int g_session_seq = 0;

static Session open_session() {
    Session s;
    // Fake pid so ftok paths cannot collide with a live process or other tests.
    s.pid = 810000 + ((int)getpid() % 9000) * 10 + (g_session_seq++ % 10);
    s.path1 = dlua_ipc_tmp_path(s.pid, 1);
    s.path2 = dlua_ipc_tmp_path(s.pid, 2);
    s.q1 = open_msg_queue(s.path1.c_str(), 1, 0600);
    s.q2 = open_msg_queue(s.path2.c_str(), 1, 0600);
    assert(s.q1 >= 0 && s.q2 >= 0);
    return s;
}

static void close_session(Session &s) {
    remove_msg_queue(s.q1);
    remove_msg_queue(s.q2);
    s.q1 = s.q2 = -1;
    unlink(s.path1.c_str());
    unlink(s.path2.c_str());
}

static void reset_agent_globals() {
    g_opening = OPENING_STOP;
    g_L = NULL;
    g_qid_send = -1;
    g_qid_recv = -1;
    g_step = 0;
    g_step_next = 0;
    g_step_next_in = 0;
    g_step_next_out = 0;
    g_until_active = 0;
    g_blist.clear();
}

static void drain_queue(int qid) {
    long t = 0;
    char d[QUEUED_MESSAGE_MSG_LEN];
    while (recv_msg(qid, t, d) == 0 && t != 0) {
    }
}

static bool recv_type(int qid, long want, std::string *payload, int timeout_ms) {
    long long deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        long t = 0;
        char d[QUEUED_MESSAGE_MSG_LEN];
        memset(d, 0, sizeof(d));
        if (recv_msg(qid, t, d) != 0) {
            return false;
        }
        if (t == 0) {
            usleep(1000);
            continue;
        }
        if (t == want) {
            if (payload) {
                *payload = d;
            }
            return true;
        }
        // skip unrelated messages
    }
    return false;
}

// Run enough VM instructions to trip both count=1 (attach) and count=1000 (idle).
static void pump_lua(lua_State *L, int n = 8000) {
    lua_pushinteger(L, n);
    lua_setglobal(L, "__dlua_pump_n");
    int rc = luaL_dostring(L,
                           "local n = __dlua_pump_n\n"
                           "for i = 1, n do local x = i * 2; x = x + 1 end\n");
    if (rc != LUA_OK) {
        const char *err = lua_tostring(L, -1);
        std::cerr << "pump_lua failed: " << (err ? err : "?") << std::endl;
        assert(rc == LUA_OK);
    }
}

static lua_State *new_lua() {
    lua_State *L = luaL_newstate();
    assert(L != NULL);
    luaL_openlibs(L);
    return L;
}

static void attach_and_login(lua_State *L, Session &s) {
    assert(is_stop_agent() == 1);
    int rc = start_agent(L, s.pid);
    assert(rc == 0);
    pump_lua(L);
    std::string login;
    assert(recv_type(s.q2, LOGIN_MSG, &login, 2000));
    assert(login == std::to_string(s.pid));
    assert(is_stop_agent() == 0);
    assert(lua_gethook(L) == hook_handler);
}

static void detach_and_stop(lua_State *L) {
    assert(stop_agent() == 0);
    pump_lua(L);
    assert(is_stop_agent() == 1);
}

// ---------------------------------------------------------------------------
// Test 8: repeated attach/detach + hook restore
// ---------------------------------------------------------------------------
static int g_dummy_hits = 0;
static void dummy_hook(lua_State *L, lua_Debug *ar) {
    (void)L;
    (void)ar;
    g_dummy_hits++;
}

static void test_repeated_attach_detach() {
    std::cout << "[Test 8] Repeated attach/detach and hook restore..." << std::endl;
    reset_agent_globals();
    Session s = open_session();
    lua_State *L = new_lua();

    lua_sethook(L, dummy_hook, LUA_MASKCOUNT, 50);
    g_dummy_hits = 0;
    pump_lua(L, 200);
    assert(g_dummy_hits > 0);
    int hits_before = g_dummy_hits;

    for (int cycle = 1; cycle <= 3; ++cycle) {
        assert(lua_gethook(L) == dummy_hook);
        assert(is_stop_agent() == 1);
        // Second start while already attached must be rejected.
        attach_and_login(L, s);
        assert(start_agent(L, s.pid) == -1);
        assert(lua_gethook(L) == hook_handler);
        detach_and_stop(L);
        assert(lua_gethook(L) == dummy_hook);
        assert(lua_gethookmask(L) == LUA_MASKCOUNT);
        assert(lua_gethookcount(L) == 50);
        drain_queue(s.q2);
    }

    // Scanning is bounded even for enormous tables and does not invoke Lua
    // iterator/index metamethods. It warns rather than claiming completeness.
    assert(luaL_dostring(L,
        "scan_limit_test = setmetatable({}, {__pairs=function() error('must not call pairs') end, "
        "__index=function() error('must not index') end}); "
        "for i=1,21000 do scan_limit_test[i]=i end") == LUA_OK);
    attach_and_login(L, s);
    std::string warning;
    assert(recv_type(s.q2, SHOW_MSG, &warning, 2000));
    assert(warning.find("scan reached its safety limit") != std::string::npos);
    detach_and_stop(L);
    assert(lua_gethook(L) == dummy_hook);

    int hits_mid = g_dummy_hits;
    pump_lua(L, 200);
    assert(g_dummy_hits > hits_mid);
    (void)hits_before;

    lua_close(L);
    close_session(s);
    reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 9: multiple independent lua_States (one session at a time)
// ---------------------------------------------------------------------------
static void test_multiple_states() {
    std::cout << "[Test 9] Multiple lua_States (single-session architecture)..."
              << std::endl;
    reset_agent_globals();
    Session s = open_session();
    lua_State *L1 = new_lua();
    lua_State *L2 = new_lua();
    assert(start_agent(NULL, s.pid) == -1);
    assert(start_agent(L1, 0) == -1);

    attach_and_login(L1, s);
    // Cannot start a second session while the first is live.
    assert(start_agent(L2, s.pid) == -1);
    // Only the attached state is hooked.
    assert(lua_gethook(L1) == hook_handler);
    assert(lua_gethook(L2) == NULL);

    drain_queue(s.q2);
    pump_lua(L2, 4000);
    // Running the unattached state must not produce a second LOGIN or crash.
    long t = 0;
    char d[QUEUED_MESSAGE_MSG_LEN];
    int extra_login = 0;
    while (recv_msg(s.q2, t, d) == 0 && t != 0) {
        if (t == LOGIN_MSG) {
            extra_login++;
        }
    }
    assert(extra_login == 0);

    detach_and_stop(L1);
    assert(lua_gethook(L1) == NULL);
    assert(lua_gethook(L2) == NULL);

    // After a clean detach, a different state can be attached.
    drain_queue(s.q2);
    attach_and_login(L2, s);
    assert(lua_gethook(L2) == hook_handler);
    assert(lua_gethook(L1) == NULL);
    detach_and_stop(L2);
    assert(lua_gethook(L2) == NULL);

    lua_close(L1);
    lua_close(L2);
    close_session(s);
    reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 10: coroutines — inheritance, pre-existing threads, bt/lastlevel,
//          leftover-hook disarm after detach
// ---------------------------------------------------------------------------
static int g_bt_level = -1;
static void lastlevel_hook(lua_State *L, lua_Debug *ar) {
    if (ar->event != LUA_HOOKLINE) {
        return;
    }
    if (!lua_getinfo(L, "Sln", ar)) {
        return;
    }
    std::string src = ar->short_src ? ar->short_src : "";
    // Stop inside leaf() at "local x = 1" (coro_bt.lua:2).
    if (src.find("coro_bt.lua") != std::string::npos && ar->currentline == 2) {
        g_bt_level = lastlevel(L);
        auto command = [&](const char *text) {
            char data[QUEUED_MESSAGE_MSG_LEN] = {0};
            strncpy(data, text, sizeof(data) - 1);
            int top = lua_gettop(L);
            process_command(L, COMMAND_MSG, data);
            assert(lua_gettop(L) == top);
        };
        g_step = 1;
        g_step_debug_level = 0;
        command("info args");
        command("up"); assert(g_step_debug_level == 1);
        command("up 1"); assert(g_step_debug_level == 2);
        command("up 999"); assert(g_step_debug_level == 2);
        command("down 2"); assert(g_step_debug_level == 0);
        command("frame abc"); assert(g_step_debug_level == 0);
        command("frame -1"); assert(g_step_debug_level == 0);
        command("frame 1"); assert(g_step_debug_level == 1);
        command("frame"); assert(g_step_debug_level == 1);
        command("info frame"); assert(g_step_debug_level == 1);
        command("down"); assert(g_step_debug_level == 0);
        command("where");
        command("backtrace");
        auto snapshot = [&](const char *text, bool success) {
            char data[QUEUED_MESSAGE_MSG_LEN] = {0};
            strncpy(data, text, sizeof(data) - 1);
            int top = lua_gettop(L);
            assert(process_msg(L, SCRIPT_MSG, data) == 0);
            QueuedMessage reply;
            assert(msgrcv(g_qid_send, &reply, QUEUED_MESSAGE_MSG_LEN, RESULT_MSG, IPC_NOWAIT) >= 0);
            assert(std::string(reply.payload, success ? 2 : 5) == (success ? "ok" : "error"));
            assert(lua_gettop(L) == top);
        };
        snapshot("info args", true);
        snapshot("frame nonsense", false);
        snapshot("info missing", false);
        snapshot("continue extra", false); // malformed run-control must ACK an error
        snapshot("print [arg_value] arg_value + 1", true);
        snapshot("print [arg_value] error('expected failure')", false);
        snapshot("list -1", false);
        snapshot("unknown-command", false);
        char release[QUEUED_MESSAGE_MSG_LEN] = {0};
        process_msg(L, RELEASE_MSG, release);
        g_step = 0;
        process_bt_command(L);
        lua_sethook(L, NULL, 0, 0);
    }
}

static void test_coroutines() {
    std::cout << "[Test 10] Coroutines (hook inheritance and backtrace)..."
              << std::endl;
    reset_agent_globals();
    Session s = open_session();
    lua_State *L = new_lua();

    // --- 10a: globally reachable pre-existing coroutine is auto-hooked ---
    lua_State *pre = lua_newthread(L);
    lua_pushvalue(L, -1); lua_setglobal(L, "pre_existing_coroutine");
    lua_sethook(pre, dummy_hook, LUA_MASKCOUNT, 37);
    assert(lua_gethook(pre) == dummy_hook);
    int lrc = luaL_loadstring(pre,
                              "local s = 0\n"
                              "for i = 1, 4000 do s = s + i end\n"
                              "return s\n");
    assert(lrc == LUA_OK);

    attach_and_login(L, s);
    assert(lua_gethook(pre) == hook_handler);
    int rrc = resume_co(pre, L, 0);
    assert(rrc == LUA_OK);
    assert(lua_gethook(pre) == hook_handler);

    // --- 10b: coroutine created *after* attach inherits hook_handler ---
    lua_State *co = lua_newthread(L);
    assert(lua_gethook(co) == hook_handler);
    lrc = luaL_loadstring(co,
                          "local s = 0\n"
                          "for i = 1, 4000 do s = s + i end\n"
                          "return s\n");
    assert(lrc == LUA_OK);
    rrc = resume_co(co, L, 0);
    assert(rrc == LUA_OK);
    // Still hooked after the work (session is still live).
    assert(lua_gethook(co) == hook_handler);

    // --- 10c: detach restores main, pre-existing and dormant new thread hooks. ---
    lua_State *dormant = lua_newthread(L);
    lua_pushvalue(L, -1); lua_setglobal(L, "dormant_new_coroutine");
    assert(lua_gethook(dormant) == hook_handler);
    drain_queue(s.q2);
    detach_and_stop(L);
    assert(lua_gethook(L) == NULL);
    assert(lua_gethook(pre) == dummy_hook && lua_gethookcount(pre) == 37);
    assert(lua_gethook(dormant) == NULL); // restored without ever resuming it

    // Un-resumed leftover: may still point at hook_handler until it runs.
    // Resume a fresh post-attach-style thread that still has the leftover hook:
    // 'co' was created while attached, so it may still have hook_handler.
    if (lua_gethook(co) == hook_handler) {
        lrc = luaL_loadstring(co,
                              "local s = 0\n"
                              "for i = 1, 4000 do s = s + i end\n"
                              "return s\n");
        assert(lrc == LUA_OK);
        rrc = resume_co(co, L, 0);
        assert(rrc == LUA_OK);
    }
    assert(lua_gethook(co) != hook_handler);
    assert(is_stop_agent() == 1);

    lua_close(L);
    close_session(s);
    reset_agent_globals();

    // --- 10d: lastlevel / process_bt_command on a coroutine stack ---
    // This is an in-process unit check of those helpers, not attach.
    s = open_session();
    g_qid_send = s.q2;
    g_qid_recv = s.q1;
    L = new_lua();
    {
        // Avoid tail calls so mid/top remain on the coroutine stack.
        FILE *fp = fopen("coro_bt.lua", "w");
        assert(fp != NULL);
        fputs("function leaf(arg_value)\n", fp);          // 1
        fputs("  local x = 1\n", fp);            // 2  (stop here)
        fputs("  return x\n", fp);               // 3
        fputs("end\n", fp);                      // 4
        fputs("function mid()\n", fp);           // 5
        fputs("  local r = leaf(42)\n", fp);       // 6
        fputs("  return r\n", fp);               // 7
        fputs("end\n", fp);                      // 8
        fputs("function top()\n", fp);           // 9
        fputs("  local r = mid()\n", fp);        // 10
        fputs("  return r\n", fp);               // 11
        fputs("end\n", fp);                      // 12
        fclose(fp);
    }
    assert(luaL_dofile(L, "coro_bt.lua") == LUA_OK);
    lua_State *btc = lua_newthread(L);
    lua_getglobal(btc, "top");
    assert(lua_isfunction(btc, -1));
    g_bt_level = -1;
    drain_queue(s.q2);
    lua_sethook(btc, lastlevel_hook, LUA_MASKLINE, 0);
    rrc = resume_co(btc, L, 0);
    assert(rrc == LUA_OK);
    assert(g_bt_level >= 2);  // leaf + mid + top (not tail-called)
    long t = 0;
    char d[QUEUED_MESSAGE_MSG_LEN];
    std::string acc;
    while (recv_msg(s.q2, t, d) == 0 && t != 0) {
        if (t == SHOW_MSG) {
            acc += d;
        }
    }
    // lua_getinfo name is often NULL on this path; match frames by source:line.
    // Frame text looks like: "N in ? at coro_bt.lua:LINE"
    assert(acc.find("Arguments:") != std::string::npos);
    assert(acc.find("arg_value = 42") != std::string::npos);
    assert(acc.find("invalid frame number") != std::string::npos);
    assert(acc.find("frame out of range") != std::string::npos);
    assert(acc.find("coro_bt.lua:2") != std::string::npos);
    assert(acc.find("coro_bt.lua:6") != std::string::npos);
    assert(acc.find("coro_bt.lua:10") != std::string::npos);

    unlink("coro_bt.lua");
    lua_close(L);
    close_session(s);
    reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 11: breakpoint inside a post-attach coroutine, with a commander
//          thread so the step-wait loop cannot hang the test.
// ---------------------------------------------------------------------------
static void test_coroutine_breakpoint() {
    std::cout << "[Test 11] Breakpoint hit inside an inherited-hook coroutine..."
              << std::endl;
    reset_agent_globals();
    Session s = open_session();
    lua_State *L = new_lua();

    {
        FILE *fp = fopen("coro_bp.lua", "w");
        assert(fp != NULL);
        fputs("function coro_work()\n", fp);   // 1
        fputs("  local a = 1\n", fp);         // 2
        fputs("  local b = 2\n", fp);         // 3  <- breakpoint
        fputs("  local c = a + b\n", fp);     // 4
        fputs("  return c\n", fp);            // 5
        fputs("end\n", fp);
        fclose(fp);
    }
    assert(luaL_dofile(L, "coro_bp.lua") == LUA_OK);

    attach_and_login(L, s);
    lua_State *co = lua_newthread(L);
    assert(lua_gethookmask(co) == LUA_MASKCOUNT);

    char data[QUEUED_MESSAGE_MSG_LEN];
    memset(data, 0, sizeof(data));
    strncpy(data, "b coro_bp.lua:3", QUEUED_MESSAGE_MSG_LEN - 1);
    std::vector<std::string> res = {"b", "coro_bp.lua:3"};
    process_b_command(L, res, data, false);
    assert(!g_blist.empty());
    assert(lua_gethookmask(co) == LUA_MASKLINE);
    drain_queue(s.q2);

    std::atomic<bool> saw_bp(false);
    std::atomic<bool> sent_c(false);
    std::atomic<bool> done(false);
    std::thread cmd([&]() {
        long long deadline = now_ms() + 8000;
        while (!done.load() && now_ms() < deadline) {
            long t = 0;
            char buf[QUEUED_MESSAGE_MSG_LEN];
            memset(buf, 0, sizeof(buf));
            if (recv_msg(s.q2, t, buf) != 0) {
                break;
            }
            if (t == 0) {
                usleep(1000);
                continue;
            }
            std::string msg = buf;
            if (msg.find("Breakpoint") != std::string::npos) {
                saw_bp.store(true);
            }
            if (t == INPUT_MSG && !sent_c.load()) {
                send_msg(s.q1, COMMAND_MSG, "c");
                sent_c.store(true);
            }
        }
    });

    assert(lua_gethook(co) == hook_handler);
    lua_getglobal(co, "coro_work");
    int rrc = resume_co(co, L, 0);
    done.store(true);
    cmd.join();
    assert(rrc == LUA_OK);
    assert(saw_bp.load());
    assert(sent_c.load());
    assert(lua_tointeger(co, -1) == 3);

    detach_and_stop(L);
    unlink("coro_bp.lua");
    lua_close(L);
    close_session(s);
    reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 12: target early exit (lua_close / SIGKILL) without hanging, IPC
//          remains owned by the "CLI" side and can be removed.
// ---------------------------------------------------------------------------
static void test_early_exit() {
    std::cout << "[Test 12] Target early exit and IPC cleanup..." << std::endl;

    // 12a: lua_close while the agent is still RUNNING (fini never runs).
    {
        reset_agent_globals();
        Session s = open_session();
        lua_State *L = new_lua();
        attach_and_login(L, s);
        lua_close(L);
        L = NULL;
        // Closing-state guard clears agent pointers; CLI-owned queues remain removable.
        assert(is_stop_agent() == 1);
        struct msqid_ds ds;
        assert(msgctl(s.q1, IPC_STAT, &ds) == 0);
        assert(msgctl(s.q2, IPC_STAT, &ds) == 0);
        close_session(s);
        // After RMID the ids must no longer STAT successfully (or EIDRM/EINVAL).
        errno = 0;
        int st = msgctl(s.q1, IPC_STAT, &ds);
        assert(st != 0);
        reset_agent_globals();
    }

    // 12b: stop_agent requested but lua_close before the fini hook runs.
    {
        reset_agent_globals();
        Session s = open_session();
        lua_State *L = new_lua();
        attach_and_login(L, s);
        assert(stop_agent() == 0);
        assert(is_stop_agent() == 0);  // still END, hook has not run fini
        lua_close(L);
        close_session(s);
        reset_agent_globals();
    }

    // 12c: child process is SIGKILL'd mid-session; parent cleans queues.
    {
        reset_agent_globals();
        int parent_pipe[2];
        assert(pipe(parent_pipe) == 0);
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            close(parent_pipe[0]);
            int pid = (int)getpid();
            std::string p1 = dlua_ipc_tmp_path(pid, 1);
            std::string p2 = dlua_ipc_tmp_path(pid, 2);
            int q1 = open_msg_queue(p1.c_str(), 1, 0600);
            int q2 = open_msg_queue(p2.c_str(), 1, 0600);
            if (q1 < 0 || q2 < 0) {
                _exit(2);
            }
            lua_State *L = new_lua();
            if (start_agent(L, pid) != 0) {
                _exit(3);
            }
            pump_lua(L);
            // Tell the parent we have published LOGIN and are spinning.
            char ok = 'Y';
            ssize_t _w = write(parent_pipe[1], &ok, 1);
            (void)_w;
            close(parent_pipe[1]);
            while (1) {
                pump_lua(L, 1000);
            }
        }
        close(parent_pipe[1]);
        // Wait until the child reports LOGIN completed, with a deadline.
        char ok = 0;
        long long deadline = now_ms() + 8000;
        while (now_ms() < deadline && ok != 'Y') {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(parent_pipe[0], &rfds);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            int sr = select(parent_pipe[0] + 1, &rfds, NULL, NULL, &tv);
            if (sr > 0) {
                if (read(parent_pipe[0], &ok, 1) <= 0) {
                    break;
                }
            }
            int status = 0;
            pid_t wp = waitpid(child, &status, WNOHANG);
            if (wp == child) {
                std::cerr << "child exited early, status=" << status << std::endl;
                assert(false);
            }
        }
        close(parent_pipe[0]);
        assert(ok == 'Y');

        std::string p1 = dlua_ipc_tmp_path((int)child, 1);
        std::string p2 = dlua_ipc_tmp_path((int)child, 2);
        int q1 = open_msg_queue(p1.c_str(), 1, 0600);
        int q2 = open_msg_queue(p2.c_str(), 1, 0600);
        assert(q1 >= 0 && q2 >= 0);
        // LOGIN should already have been queued (may have been consumed or not
        // if we just opened the same queues; either way they must exist).
        struct msqid_ds ds;
        assert(msgctl(q1, IPC_STAT, &ds) == 0);
        assert(msgctl(q2, IPC_STAT, &ds) == 0);

        // Real cross-process SysV command/ACK roundtrip while the target
        // runs VM hooks. Multiple commands share one snapshot until RELEASE.
        assert(recv_type(q2, LOGIN_MSG, NULL, 2000));
        assert(send_msg(q1, SCRIPT_MSG, "bt") == 0);
        std::string ack;
        assert(recv_type(q2, RESULT_MSG, &ack, 2000) && ack == "ok");
        assert(send_msg(q1, SCRIPT_MSG, "info args") == 0);
        assert(recv_type(q2, RESULT_MSG, &ack, 2000) && ack == "ok");
        assert(send_msg(q1, SCRIPT_MSG, "unknown") == 0);
        assert(recv_type(q2, RESULT_MSG, &ack, 2000) && ack == "error");
        assert(send_msg(q1, RELEASE_MSG, "") == 0);

        int kr = kill(child, SIGKILL);
        assert(kr == 0);
        int status = 0;
        deadline = now_ms() + 5000;
        pid_t wp = 0;
        while (now_ms() < deadline) {
            wp = waitpid(child, &status, WNOHANG);
            if (wp == child) {
                break;
            }
            usleep(10000);
        }
        assert(wp == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

        assert(remove_msg_queue(q1) == 0);
        assert(remove_msg_queue(q2) == 0);
        unlink(p1.c_str());
        unlink(p2.c_str());
        reset_agent_globals();
    }

    std::cout << "  -> PASS" << std::endl;
}

// Cross-process scripted execution: command completion means a real next stop.
static void test_scripted_execution() {
    std::cout << "[Test 13] Scripted run-control, conditions and mutation..." << std::endl;
    reset_agent_globals();
    Session s = open_session();
    std::string file = "/tmp/dlua-run-" + std::to_string(getpid()) + ".lua";
    {
        FILE *f = fopen(file.c_str(), "w"); assert(f);
        fputs("local captured = 7\n"         // 1
              "function scripted_leaf(v)\n" // 2
              "  local n = v; local shadow = nil\n"             // 3
              "  n = n + captured\n"        // 4
              "  n = n + 1\n"               // 5
              "  return n\n"                // 6
              "end\n"                       // 7
              "function scripted_caller()\n"// 8
              "  local out = scripted_leaf(3)\n" // 9
              "  out = out + 1\n"           // 10
              "  return out\n"              // 11
              "end\n"                       // 12
              "while true do scripted_caller() end\n", f);
        fclose(f);
    }
    pid_t child = fork(); assert(child >= 0);
    if (child == 0) {
        alarm(30);
        lua_State *L = new_lua();
        if (start_agent(L, s.pid) != 0) _exit(2);
        int rc = luaL_dofile(L, file.c_str());
        _exit(rc ? 3 : 0);
    }
    assert(recv_type(s.q2, LOGIN_MSG, NULL, 3000));
    auto command = [&](const std::string &text, bool success = true, int wait_ms = 3000) {
        assert(send_msg(s.q1, SCRIPT_MSG, text.c_str(), IPC_NOWAIT) == 0);
        long long deadline = now_ms() + wait_ms;
        std::string output;
        while (now_ms() < deadline) {
            long type = 0; char data[QUEUED_MESSAGE_MSG_LEN] = {0};
            assert(recv_msg(s.q2, type, data) == 0);
            if (type == SHOW_MSG) output += data;
            if (type == RESULT_MSG) {
                if ((std::string(data) == "ok") != success)
                    std::cerr << "command=" << text << " reply=" << data << " output=" << output << std::endl;
                assert((std::string(data) == "ok") == success);
                return output;
            }
            if (!type) usleep(1000);
        }
        std::cerr << "missing command ACK: " << text << std::endl;
        kill(child, SIGKILL); waitpid(child, NULL, 0); close_session(s);
        assert(false); return output;
    };
    command("break " + file + ":4 if n == 3");
    command("continue");
    assert(command("info upvalues").find("captured = 7") != std::string::npos);
    assert(command("print n + captured").find("10") != std::string::npos);
    command("print error('expected')", false);
    command("r _G.shadow = 99");
    assert(command("print shadow == nil").find("true") != std::string::npos);
    command("condition 0 n == 3");
    command("condition 0 n +", false); // invalid edit leaves the old condition intact
    command("step");
    assert(command("print n").find("10") != std::string::npos);
    command("next");
    assert(command("print n").find("11") != std::string::npos);
    command("finish");
    command("until 11");
    command("r _G.dlua_script_side_effect = 42");
    assert(command("print dlua_script_side_effect").find("42") != std::string::npos);
    command("set _G.dlua_script_side_effect=43");
    assert(command("print dlua_script_side_effect").find("43") != std::string::npos);
    command("set x=)", false);
    command("r error('expected mutation failure')", false);
    command("disable 0"); command("enable 0");
    command("condition 0");
    command("continue");
    command("delete 0");
    command("delete 0", false);
    command("continue", false, 11000); // no breakpoint left: bounded timeout, not fake success
    assert(send_msg(s.q1, RELEASE_MSG, "") == 0);
    kill(child, SIGKILL); waitpid(child, NULL, 0);
    unlink(file.c_str()); close_session(s); reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

static void test_client_disappears() {
    std::cout << "[Test 14] Dead client lease restores hooks and removes IPC..." << std::endl;
    reset_agent_globals();
    Session s = open_session();
    pid_t owner = fork(); assert(owner >= 0);
    if (owner == 0) _exit(0);
    waitpid(owner, NULL, 0);
    pid_t target = fork(); assert(target >= 0);
    if (target == 0) {
        alarm(10);
        lua_State *L = new_lua();
        lua_sethook(L, dummy_hook, LUA_MASKCOUNT, 47);
        if (start_agent(L, s.pid) != 0) _exit(2);
        pump_lua(L);
        while (!is_stop_agent()) pump_lua(L, 1000);
        bool restored = lua_gethook(L) == dummy_hook && lua_gethookcount(L) == 47;
        lua_close(L); _exit(restored ? 0 : 3);
    }
    assert(recv_type(s.q2, LOGIN_MSG, NULL, 3000));
    assert(send_msg(s.q1, CLIENT_MSG, std::to_string(owner).c_str()) == 0);
    int status = 0; pid_t done = 0;
    long long deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        done = waitpid(target, &status, WNOHANG);
        if (done == target) break;
        usleep(1000);
    }
    if (done != target) { kill(target, SIGKILL); waitpid(target, &status, 0); }
    assert(done == target && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct msqid_ds ds;
    assert(msgctl(s.q1, IPC_STAT, &ds) != 0);
    assert(access(s.path1.c_str(), F_OK) != 0);
    close_session(s); reset_agent_globals();
    std::cout << "  -> PASS" << std::endl;
}

int main() {
    std::cout << "=== Running dLua Scenario Tests (in-process) ===" << std::endl;
    std::cout << "Lua version: " << LUA_VERSION
#if defined(LUA_RELEASE)
              << " (" << LUA_RELEASE << ")"
#endif
              << std::endl;

    signal(SIGALRM, alarm_handler);
    alarm(60);

    test_repeated_attach_detach();
    test_multiple_states();
    test_coroutines();
    test_coroutine_breakpoint();
    test_early_exit();
    test_scripted_execution();
    test_client_disappears();

    alarm(0);
    std::cout << "\nALL SCENARIO TESTS PASSED SUCCESSFULLY!" << std::endl;
    return 0;
}
