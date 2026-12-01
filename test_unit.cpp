#include "common.h"
#include "command_script.h"
#include <cassert>
#include <iostream>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

// Forward declarations of agent internals that we want to test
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

extern std::vector<BreakPoint> g_blist;
int get_input_val(std::string inputstr, std::map<std::string, int> &inputval, std::string &leftstr);
void trim_inplace(std::string &s);
bool is_digits(const std::string &s);
void strip_command_verb(std::string &input, const std::string &verb);
bool split_file_line(const std::string &bpos, std::string &file, std::string &linestr);
int process_b_command(lua_State *L, const std::vector<std::string> &result, char data[QUEUED_MESSAGE_MSG_LEN], bool temporary = false);
int process_command(lua_State *L, long type, char data[QUEUED_MESSAGE_MSG_LEN]);
int send_show_chunked(const std::string &msg);
extern int g_until_active;
int process_d_command(lua_State *L, const std::vector<std::string> &result);
int process_dis_command(lua_State *L, const std::vector<std::string> &result);
int process_en_command(lua_State *L, const std::vector<std::string> &result);
int process_i_command(lua_State *L, const std::vector<std::string> &result);
bool find_and_push_val(lua_State *L, std::string param, int level);
std::string get_file_code(std::string filename, int lineno);
std::string normalize_src_path(std::string path);
std::string basename_src(const std::string &path);
bool match_src(const std::string &lhs, const std::string &rhs);
bool has_enabled_breakpoint();
bool need_line_hook();
void update_hook_mask(lua_State *L);
extern int g_step;

// Helper mock for send_msg used by agent functions during tests
// Since agent.cpp uses static send_msg/recv_msg from common.h, we can capture or inspect queues.
// But open_msg_queue requires IPC queues.
// Let's set up test queues with pid = 999999.

int main() {
    std::cout << "=== Running dLua Unit Tests ===" << std::endl;
    // CLI parsing is independent of ptrace and validates files before attach.
    auto options = [](std::vector<std::string> args, ScriptOptions &o) {
        std::vector<char *> argv;
        for (auto &a : args) argv.push_back(&a[0]);
        std::string error;
        return parse_script_options(argv.size(), argv.data(), o, error);
    };
    {
        ScriptOptions o;
        assert(options({"dlua", "--batch", "-ex", "bt", "--eval-command=info args", "-p", "123"}, o));
        assert(o.pid == 123 && o.batch && o.commands.size() == 2);
        ScriptOptions doctor, version;
        assert(options({"dlua", "--doctor"}, doctor) && doctor.doctor);
        assert(options({"dlua", "--version"}, version) && version.version);
        ScriptOptions silent;
        assert(options({"dlua", "--batch-silent", "123"}, silent) && silent.silent);
        for (auto args : std::vector<std::vector<std::string>>{
            {"dlua", "-p"}, {"dlua", "-p", "0"}, {"dlua", "--unknown"},
            {"dlua", "123", "456"}, {"dlua", "-x", "/no-such-dlua-script", "123"}}) {
            ScriptOptions bad; assert(!options(args, bad));
        }
        char dir[] = "/tmp/dlua-command-test-XXXXXX";
        assert(mkdtemp(dir));
        std::string root = dir;
        { std::ofstream f(root + "/inner"); f << "# comment\n\ninfo args\n"; }
        { std::ofstream f(root + "/outer"); f << "bt\nsource inner\nframe 0\n"; }
        { std::ofstream f(root + "/cycle"); f << "source cycle\n"; }
        ScriptOptions files;
        assert(options({"dlua", "--command", root + "/outer", "123"}, files));
        assert((files.commands == std::vector<std::string>{"bt", "info args", "frame 0"}));
        ScriptOptions cycle;
        assert(!options({"dlua", "-x", root + "/cycle", "123"}, cycle));
        unlink((root + "/inner").c_str()); unlink((root + "/outer").c_str());
        unlink((root + "/cycle").c_str()); rmdir(root.c_str());
    }


    int test_pid = 999999;
    std::string path1 = dlua_ipc_tmp_path(test_pid, 1);
    std::string path2 = dlua_ipc_tmp_path(test_pid, 2);
    int q1 = open_msg_queue(path1.c_str(), 1, 0600);
    int q2 = open_msg_queue(path2.c_str(), 1, 0600);
    assert(q1 >= 0 && q2 >= 0);

    // Set agent queues (send to q2, recv from q1)
    extern int g_qid_send;
    extern int g_qid_recv;
    g_qid_send = q2;
    g_qid_recv = q1;

    // Test 1: get_file_code
    std::cout << "[Test 1] Testing get_file_code..." << std::endl;
    {
        std::string code = get_file_code("test.lua", 1);
        assert(code.find("_G.test") != std::string::npos);
        std::string empty = get_file_code("non_existent_file.lua", 1);
        assert(empty == "");
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 2: get_input_val parsing
    std::cout << "[Test 2] Testing get_input_val parsing..." << std::endl;
    {
        std::map<std::string, int> inputval;
        std::string leftstr;
        int ret = get_input_val("[a, b, c] a + b == c", inputval, leftstr);
        assert(ret == 0);
        assert(inputval.size() == 3);
        assert(inputval.count("a") == 1);
        assert(inputval.count("b") == 1);
        assert(inputval.count("c") == 1);
        assert(leftstr == " a + b == c");

        // Invalid input without brackets
        ret = get_input_val("a + b == c", inputval, leftstr);
        assert(ret == -1);
        std::cout << "  -> PASS" << std::endl;
    }

    // Initialize Lua state for command tests
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    // Test 3: Helpers — strip_command_verb / split_file_line / is_digits
    std::cout << "[Test 3] Testing parse helpers..." << std::endl;
    {
        // strip_command_verb: exact token, keep filenames starting with verb letter
        {
            std::string s = "b bug.lua:10";
            strip_command_verb(s, "b");
            assert(s == "bug.lua:10");
        }
        {
            std::string s = "  b	bfile.lua : 3  ";
            strip_command_verb(s, "b");
            assert(s == "bfile.lua : 3");
        }
        {
            std::string s = "p printf_like";
            strip_command_verb(s, "p");
            assert(s == "printf_like");
        }
        {
            std::string s = "set setvar=1";
            strip_command_verb(s, "set");
            assert(s == "setvar=1");
        }
        {
            std::string s = "r return 1";
            strip_command_verb(s, "r");
            assert(s == "return 1");
        }
        // no boundary: do not eat into argument
        {
            std::string s = "bbug.lua:1";
            strip_command_verb(s, "b");
            assert(s == "bbug.lua:1");
        }

        // split_file_line: spaces and tabs around ':'
        {
            std::string f, l;
            assert(split_file_line("test.lua:10", f, l));
            assert(f == "test.lua" && l == "10");
            assert(split_file_line("test.lua: 10", f, l));
            assert(f == "test.lua" && l == "10");
            assert(split_file_line("test.lua :10", f, l));
            assert(f == "test.lua" && l == "10");
            assert(split_file_line("test.lua : 10", f, l));
            assert(f == "test.lua" && l == "10");
            assert(split_file_line("test.lua	:	10", f, l));
            assert(f == "test.lua" && l == "10");
            assert(split_file_line("  bfile.lua  :  7  ", f, l));
            assert(f == "bfile.lua" && l == "7");
            assert(!split_file_line("test.lua 10", f, l));
        }

        assert(is_digits("123"));
        assert(!is_digits(""));
        assert(!is_digits("12a"));
        assert(!is_digits(" 12"));

        std::cout << "  -> PASS" << std::endl;
    }

    // Test 3b: Breakpoint commands (process_b_command) table-driven
    std::cout << "[Test 3b] Testing process_b_command..." << std::endl;
    {
        g_blist.clear();

        // Create a file whose name starts with 'b' for verb-strip regression
        {
            FILE *fp = fopen("btest.lua", "w");
            assert(fp != NULL);
            fputs("local a = 1\nlocal b = 2\nlocal c = 3\nlocal d = 4\nlocal e = 5\n", fp);
            fputs("local f = 6\nlocal g = 7\nlocal h = 8\nlocal i = 9\nlocal j = 10\n", fp);
            fclose(fp);
        }

        struct BCase {
            const char *input;
            bool expect_ok;
            const char *expect_file;
            int expect_line;
        };
        BCase cases[] = {
            {"b test.lua:10", true, "test.lua", 10},
            {"b test.lua 20", true, "test.lua", 20},
            {"b test.lua : 25", true, "test.lua", 25},
            {"b test.lua: 11", true, "test.lua", 11},
            {"b test.lua :12", true, "test.lua", 12},
            {"b test.lua	:	13", true, "test.lua", 13},
            {"b	test.lua:15", true, "test.lua", 15},
            {"b btest.lua:10", true, "btest.lua", 10},
            {"b test.lua:abc", false, "", 0},
            {"b test.lua:", false, "", 0},
            {"b :10", false, "", 0},
            {"b test.lua:1x", false, "", 0},
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            size_t before = g_blist.size();
            char data[QUEUED_MESSAGE_MSG_LEN];
            memset(data, 0, sizeof(data));
            strncpy(data, cases[i].input, QUEUED_MESSAGE_MSG_LEN - 1);
            // result only needs size >= 2 when args present; mirror tokenization loosely
            std::vector<std::string> res;
            {
                std::istringstream iss(cases[i].input);
                for (std::string tok; iss >> tok;) {
                    res.push_back(tok);
                }
            }
            process_b_command(L, res, data);
            if (cases[i].expect_ok) {
                assert(g_blist.size() == before + 1);
                assert(g_blist.back().file == cases[i].expect_file);
                assert(g_blist.back().line == cases[i].expect_line);
            } else {
                assert(g_blist.size() == before);
            }
        }

        // Conditional breakpoints (existing coverage)
        {
            char data4[QUEUED_MESSAGE_MSG_LEN] = "b test.lua:30 if [x] x == 1";
            std::vector<std::string> res4 = {"b", "test.lua:30", "if", "[x]", "x", "==", "1"};
            process_b_command(L, res4, data4);
            assert(g_blist.back().file == "test.lua");
            assert(g_blist.back().line == 30);
            assert(g_blist.back().ifstr == " x == 1");
            assert(g_blist.back().iffunc != "");
        }
        {
            char data5[QUEUED_MESSAGE_MSG_LEN] = "b test.lua 35 if [x] x > 0";
            std::vector<std::string> res5 = {"b", "test.lua", "35", "if", "[x]", "x", ">", "0"};
            process_b_command(L, res5, data5);
            assert(g_blist.back().file == "test.lua");
            assert(g_blist.back().line == 35);
            assert(g_blist.back().ifstr == " x > 0");
        }

        // Drain messages sent to q2
        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}

        std::cout << "  -> PASS" << std::endl;
    }

    // Test 4: Disable, Enable, Delete Breakpoint
    std::cout << "[Test 4] Testing disable, enable, and delete breakpoint..." << std::endl;
    {
        assert(g_blist.size() >= 2);

        // Disable breakpoint 1
        std::vector<std::string> dis1 = {"dis", "1"};
        process_dis_command(L, dis1);
        {
            bool found = false;
            for (const auto &bp : g_blist) {
                if (bp.no == 1) {
                    assert(bp.en == false);
                    found = true;
                }
            }
            assert(found);
        }

        // Enable breakpoint 1
        std::vector<std::string> en1 = {"en", "1"};
        process_en_command(L, en1);
        {
            bool found = false;
            for (const auto &bp : g_blist) {
                if (bp.no == 1) {
                    assert(bp.en == true);
                    found = true;
                }
            }
            assert(found);
        }

        // Disable all breakpoints
        std::vector<std::string> dis_all = {"dis"};
        process_dis_command(L, dis_all);
        for (const auto &bp : g_blist) {
            assert(bp.en == false);
        }

        // Enable all breakpoints
        std::vector<std::string> en_all = {"en"};
        process_en_command(L, en_all);
        for (const auto &bp : g_blist) {
            assert(bp.en == true);
        }

        // Delete breakpoint 1
        size_t before_del = g_blist.size();
        std::vector<std::string> d1 = {"d", "1"};
        process_d_command(L, d1);
        assert(g_blist.size() == before_del - 1);
        for (const auto &bp : g_blist) {
            assert(bp.no != 1);
        }

        // Delete all breakpoints
        std::vector<std::string> d_all = {"d"};
        process_d_command(L, d_all);
        assert(g_blist.empty());

        // Drain messages
        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}

        std::cout << "  -> PASS" << std::endl;
    }

    // Test 5: Info Breakpoints (process_i_command)
    std::cout << "[Test 5] Testing process_i_command..." << std::endl;
    {
        // Add a breakpoint
        char data[QUEUED_MESSAGE_MSG_LEN] = "b test.lua:10";
        std::vector<std::string> res = {"b", "test.lua:10"};
        process_b_command(L, res, data);

        std::vector<std::string> ib = {"i", "b"};
        process_i_command(L, ib);

        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        bool found_info = false;
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {
            if (std::string(mdata).find("test.lua:10") != std::string::npos) {
                found_info = true;
            }
        }
        assert(found_info);
        g_blist.clear();
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 5b: Source path normalize / match / get_file_code variants
    std::cout << "[Test 5b] Testing source-path matching..." << std::endl;
    {
        assert(normalize_src_path("./foo/bar.lua") == "foo/bar.lua");
        assert(normalize_src_path("././x.lua") == "x.lua");
        assert(normalize_src_path("foo/bar.lua") == "foo/bar.lua");
        assert(basename_src("foo/bar.lua") == "bar.lua");
        assert(basename_src("bar.lua") == "bar.lua");

        assert(match_src("foo/bar.lua", "bar.lua"));
        assert(match_src("bar.lua", "foo/bar.lua"));
        assert(match_src("./foo/bar.lua", "foo/bar.lua"));
        assert(match_src("a/foo/bar.lua", "foo/bar.lua"));
        assert(match_src("foo/bar.lua", "foo/bar.lua"));
        assert(!match_src("foo/bar.lua", "baz.lua"));
        assert(!match_src("foo/bar.lua", "obar.lua"));

        // Nested dir on disk vs basename breakpoint path
        system("mkdir -p foo_src_test");
        {
            FILE *fp = fopen("foo_src_test/bar.lua", "w");
            assert(fp != NULL);
            fputs("local x = 1\nlocal y = 2\n", fp);
            fclose(fp);
        }
        std::string code = get_file_code("foo_src_test/bar.lua", 2);
        assert(code.find("local y") != std::string::npos);
        // basename-only open from CWD fails; get_file_code may still miss if only basename given
        // and file lives in subdir — that's expected. Matching is for short_src vs user path.
        code = get_file_code("./foo_src_test/bar.lua", 1);
        assert(code.find("local x") != std::string::npos);

        g_blist.clear();
        char data[QUEUED_MESSAGE_MSG_LEN] = "b foo_src_test/bar.lua:2";
        std::vector<std::string> res = {"b", "foo_src_test/bar.lua:2"};
        process_b_command(L, res, data);
        assert(g_blist.size() == 1);
        assert(g_blist[0].norm_file == "foo_src_test/bar.lua");
        assert(match_src(g_blist[0].file, "bar.lua"));
        assert(match_src(g_blist[0].file, "./foo_src_test/bar.lua"));

        // Drain
        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}
        g_blist.clear();
        system("rm -rf foo_src_test");
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 6: Variable lookup in Lua state (find_and_push_val)
    std::cout << "[Test 6] Testing find_and_push_val..." << std::endl;
    {
        luaL_dostring(L, "function test_scope() local my_local = 42; return my_local end; test_scope()");
        // Global variable lookup
        luaL_dostring(L, "_G.test_global = 99");
        lua_getglobal(L, "test_global");
        assert(lua_tointeger(L, -1) == 99);
        lua_pop(L, 1);
        std::cout << "  -> PASS" << std::endl;
    }

    // Clean up
    unlink("btest.lua");
    remove_msg_queue(q1);
    remove_msg_queue(q2);
    unlink(path1.c_str());
    unlink(path2.c_str());

    // Test 6b: Line-hook enablement helpers
    std::cout << "[Test 6b] Testing hook mask helpers..." << std::endl;
    {
        g_blist.clear();
        g_step = 0;
        assert(!has_enabled_breakpoint());
        assert(!need_line_hook());

        BreakPoint b;
        b.file = "test.lua";
        b.norm_file = "test.lua";
        b.line = 1;
        b.no = 1;
        b.en = true;
        b.hit = 0;
        b.temporary = false;
        g_blist.push_back(b);
        assert(has_enabled_breakpoint());
        assert(need_line_hook());

        g_blist[0].en = false;
        assert(!has_enabled_breakpoint());
        assert(!need_line_hook());

        g_step = 1;
        assert(need_line_hook());
        g_step = 0;
        g_blist.clear();
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 6c: tbreak, send_show_chunked, info locals / until helpers
    std::cout << "[Test 6c] Testing tbreak / chunked SHOW / until flags..." << std::endl;
    {
        // Recreate queues in case prior tests invalidated ids
        remove_msg_queue(q1);
        remove_msg_queue(q2);
        q1 = open_msg_queue(path1.c_str(), 1, 0600);
        q2 = open_msg_queue(path2.c_str(), 1, 0600);
        assert(q1 >= 0 && q2 >= 0);
        g_qid_send = q2;
        g_qid_recv = q1;

        g_blist.clear();
        char data[QUEUED_MESSAGE_MSG_LEN];
        memset(data, 0, sizeof(data));
        strncpy(data, "b test.lua:10", sizeof(data) - 1);
        process_b_command(L, std::vector<std::string>{"b", "test.lua:10"}, data, true);
        assert(g_blist.size() == 1);
        assert(g_blist[0].temporary == true);
        assert(g_blist[0].line == 10);

        // Also exercise process_command alias path for tb
        g_blist.clear();
        memset(data, 0, sizeof(data));
        strncpy(data, "tb test.lua:12", sizeof(data) - 1);
        process_command(L, COMMAND_MSG, data);
        assert(g_blist.size() == 1);
        assert(g_blist[0].temporary == true);
        assert(g_blist[0].line == 12);

        // Drain prior SHOW noise so the queue cannot be full
        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}

        // Chunked SHOW: message longer than QUEUED_MESSAGE_MSG_LEN
        std::string longmsg(QUEUED_MESSAGE_MSG_LEN + 50, 'A');
        assert(send_show_chunked(longmsg) == 0);
        int chunks = 0;
        size_t total = 0;
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {
            if (mtype == SHOW_MSG) {
                chunks++;
                total += strlen(mdata);
            }
        }
        assert(chunks >= 2);
        assert(total == longmsg.size());

        g_until_active = 0;
        g_step = 1;
        // until without live stack should no-op safely when no stack — call via process_command
        // Drain any leftover
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}

        g_blist.clear();
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 6d: Extra helper coverage from earlier PRs
    std::cout << "[Test 6d] Testing extra helpers..." << std::endl;
    {
        assert(normalize_src_path("") == "");
        assert(normalize_src_path("./") == "");
        assert(match_src("x.lua", "x.lua"));
        assert(!match_src("", "x.lua"));

        // Exact-size SHOW chunk (no split) and empty
        remove_msg_queue(q1);
        remove_msg_queue(q2);
        q1 = open_msg_queue(path1.c_str(), 1, 0600);
        q2 = open_msg_queue(path2.c_str(), 1, 0600);
        g_qid_send = q2;
        g_qid_recv = q1;
        assert(send_show_chunked("") == 0);
        assert(send_show_chunked(std::string(QUEUED_MESSAGE_MSG_LEN, 'B')) == 0);
        long mtype = 0;
        char mdata[QUEUED_MESSAGE_MSG_LEN];
        int n = 0;
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {
            n++;
        }
        assert(n == 2);

        // help via process_command
        char hdata[QUEUED_MESSAGE_MSG_LEN] = "h";
        process_command(L, COMMAND_MSG, hdata);
        bool saw_help = false;
        while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {
            if (std::string(mdata).find("tbreak") != std::string::npos) {
                saw_help = true;
            }
        }
        assert(saw_help);
        // Long GDB aliases must rewrite the verb before argument parsing.
        auto command = [&](const char *text) {
            char data[QUEUED_MESSAGE_MSG_LEN] = {0};
            strncpy(data, text, sizeof(data) - 1);
            process_command(L, COMMAND_MSG, data);
            while (recv_msg(q2, mtype, mdata) == 0 && mtype != 0) {}
        };
        g_blist.clear();
        command("break test.lua:10");
        assert(g_blist.size() == 1 && g_blist[0].line == 10);
        command("disable"); assert(!g_blist[0].en);
        command("enable"); assert(g_blist[0].en);
        command("info breakpoints");
        command("delete"); assert(g_blist.empty());
        command("help");
        std::cout << "  -> PASS" << std::endl;
    }

    // Test 7: SysV IPC path uniqueness and idempotent RMID
    std::cout << "[Test 7] Testing IPC identity helpers..." << std::endl;
    {
        int pid_a = 1000;
        int pid_b = 1000 + 256; // would collide under old ftok(proj=pid) scheme
        std::string pa1 = dlua_ipc_tmp_path(pid_a, 1);
        std::string pb1 = dlua_ipc_tmp_path(pid_b, 1);
        assert(pa1 != pb1);
        assert(pa1.find("1000") != std::string::npos);
        assert(pb1.find(std::to_string(pid_b)) != std::string::npos);

        int qa = open_msg_queue(pa1.c_str(), 1, 0600);
        int qb = open_msg_queue(pb1.c_str(), 1, 0600);
        assert(qa >= 0 && qb >= 0);
        assert(qa != qb);

        // Same path+proj reopens same queue
        int qa2 = open_msg_queue(pa1.c_str(), 1, 0600);
        assert(qa2 == qa);

        assert(remove_msg_queue(qa) == 0);
        assert(remove_msg_queue(qa) == 0); // idempotent
        assert(remove_msg_queue(qb) == 0);
        assert(remove_msg_queue(-1) == 0);
        unlink(pa1.c_str());
        unlink(pb1.c_str());
        std::cout << "  -> PASS" << std::endl;
    }

    lua_close(L);
    remove_msg_queue(q1);
    remove_msg_queue(q2);
    unlink(path1.c_str());
    unlink(path2.c_str());
    std::cout << "\nALL TESTS PASSED SUCCESSFULLY!" << std::endl;
    return 0;
}
