#include "common.h"
#include <fstream>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

struct BreakPoint {
    std::string file;       // user/display path
    std::string norm_file;  // normalized key for matching
    int line;
    int no;
    bool en;
    int hit;
    bool temporary;         // tbreak: removed on hit
    std::string ifstr;
    std::string iffunc;
    std::vector <std::string> iffuncparam;
};

const int RUNNING_STATE_STOP = 0;
const int RUNNING_STATE_BEGIN = 1;
const int RUNNING_STATE_RUNNING = 2;
const int RUNNING_STATE_END = 3;

bool g_script_error = false;
bool g_script_session = false;
bool g_script_sequence = false;
bool g_script_was_stopped = false;
bool g_script_pending = false;
bool g_inside_stop = false;
bool g_script_skip_hook = false;
lua_State *g_script_run_thread = NULL;
time_t g_script_run_deadline = 0;
time_t g_script_idle_deadline = 0;
int g_client_pid = 0;
static int synchronized_mask = -1;
static int synchronized_count = -1;
int script_error(const char *text);
int agent_send(long type, const char *text);
int g_qid_send;
int g_qid_recv;
lua_State *g_L;
int g_pid;
lua_Hook g_old_hook;
int g_old_hook_mask;
int g_old_hook_count;
int g_opening;
std::vector <BreakPoint> g_blist;
int g_step;
int g_step_next;
int g_step_next_in;
int g_step_next_out;
std::string g_step_last_file = "";
std::string g_step_last_func = "";
int g_step_last_line;
int g_step_last_level;
int g_step_debug_level;
int g_load_pprint_string;
int g_load_getvar_string;
int g_load_setvar_string;
int g_until_active;
int g_until_line;
int g_until_level;
std::string g_until_file;

void hook_handler(lua_State *L, lua_Debug *par);

#include "thread_hooks.h"

int agent_send(long type, const char *text) {
    int ret = send_msg(g_qid_send, type, text, (g_script_sequence || g_client_pid) ? IPC_NOWAIT : 0);
    if (ret != 0) g_script_error = true;
    return ret;
}

int script_error(const char *text) {
    g_script_error = true;
    return agent_send(SHOW_MSG, text);
}

extern "C" int is_stop_agent() {
    if (g_opening == RUNNING_STATE_STOP) {
        return 1;
    }
    return 0;
}

extern "C" int stop_agent() {

    if (g_opening == RUNNING_STATE_STOP) {
        return -1;
    }
    g_opening = RUNNING_STATE_END;

    return 0;
}

// Strip leading "./" segments for stable comparison / open attempts.
std::string normalize_src_path(std::string path) {
    while (path.size() >= 2 && path[0] == '.' && path[1] == '/') {
        path = path.substr(2);
    }
    return path;
}

std::string basename_src(const std::string &path) {
    size_t pos = path.find_last_of("/\\");
    if (pos == std::string::npos) {
        return path;
    }
    return path.substr(pos + 1);
}

// Match Lua short_src against a user breakpoint path:
// exact (after normalize), path-suffix with '/' boundary, or basename fallback.
bool match_src(const std::string &lhs, const std::string &rhs) {
    std::string a = normalize_src_path(lhs);
    std::string b = normalize_src_path(rhs);
    if (a == b) {
        return true;
    }
    if (a.empty() || b.empty()) {
        return false;
    }

    auto is_path_suffix = [](const std::string &full, const std::string &suf) {
        if (suf.size() > full.size()) {
            return false;
        }
        if (full.compare(full.size() - suf.size(), suf.size(), suf) != 0) {
            return false;
        }
        if (suf.size() == full.size()) {
            return true;
        }
        char sep = full[full.size() - suf.size() - 1];
        return sep == '/' || sep == '\\';
    };

    if (is_path_suffix(a, b) || is_path_suffix(b, a)) {
        return true;
    }
    return basename_src(a) == basename_src(b);
}

static std::string get_file_code_one(const std::string &filename, int lineno) {
    FILE *fp = fopen(filename.c_str(), "r");
    if (fp == NULL) {
        return "";
    }

    char *line = NULL;
    size_t len = 0;
    int index = 1;
    std::string ret = "";
    while ((getline(&line, &len, fp)) != -1) {
        if (lineno == index) {
            ret = line;
            break;
        }
        index++;
    }
    fclose(fp);
    if (line) {
        free(line);
    }
    ret.erase(std::remove(ret.begin(), ret.end(), '\n'), ret.end());
    return ret;
}

std::string get_file_code(std::string filename, int lineno) {
    std::vector <std::string> candidates;
    auto add_cand = [&](const std::string &p) {
        if (p.empty()) {
            return;
        }
        for (const auto &c : candidates) {
            if (c == p) {
                return;
            }
        }
        candidates.push_back(p);
    };

    add_cand(filename);
    std::string norm = normalize_src_path(filename);
    add_cand(norm);
    std::string base = basename_src(norm);
    add_cand(base);
    if (!norm.empty() && norm[0] != '/') {
        add_cand(std::string("./") + norm);
    }
    // Also try parent-relative when short_src is basename-only vs nested path.
    if (base != norm && !base.empty()) {
        add_cand(std::string("./") + base);
    }

    for (const auto &cand : candidates) {
        std::string code = get_file_code_one(cand, lineno);
        if (!code.empty()) {
            return code;
        }
        // Distinguish missing file vs blank line: if fopen works, return blank as-is.
        FILE *fp = fopen(cand.c_str(), "r");
        if (fp != NULL) {
            fclose(fp);
            return code;
        }
    }
    return "";
}

int lastlevel(lua_State *L) {
    lua_Debug ar;
    int li = 1, le = 1;
    /* find an upper bound */
    while (lua_getstack(L, le, &ar)) {
        li = le;
        le *= 2;
    }
    /* do a binary search */
    while (li < le) {
        int m = (li + le) / 2;
        if (lua_getstack(L, m, &ar)) li = m + 1;
        else le = m;
    }
    return le - 1;
}

int ini_agent() {
    DLOG("ini_agent start %d", g_pid);

    // Attach to queues created by the CLI (main). Paths embed full pid because
    // ftok proj_id is only 8 bits. Agent must NOT IPC_RMID — CLI owns lifecycle.
    std::string path1 = dlua_ipc_tmp_path(g_pid, 1);
    std::string path2 = dlua_ipc_tmp_path(g_pid, 2);
    int qid1 = open_msg_queue(path1.c_str(), 1, 0600);
    if (qid1 < 0) {
        DERR("open_msg_queue fail");
        return -1;
    }
    int qid2 = open_msg_queue(path2.c_str(), 1, 0600);
    if (qid2 < 0) {
        DERR("open_msg_queue fail");
        return -1;
    }

    g_qid_send = qid2;
    g_qid_recv = qid1;

    agent_send(LOGIN_MSG, std::to_string(g_pid).c_str());

    g_blist.clear();
    g_script_session = g_script_sequence = g_script_pending = false;
    g_client_pid = 0;
    g_script_skip_hook = g_inside_stop = false;
    g_script_run_thread = NULL;
    install_state_guard(g_L);
    scan_threads(g_L, true);
    g_step = 0;
    g_step_next = 0;
    g_step_next_in = 0;
    g_step_next_out = 0;
    g_step_last_file = "";
    g_step_last_func = "";
    g_step_last_line = 0;
    g_step_last_level = 0;
    g_step_debug_level = 0;
    g_load_pprint_string = 0;
    g_load_getvar_string = 0;
    g_load_setvar_string = 0;
    g_until_active = 0;
    g_until_line = 0;
    g_until_level = 0;
    g_until_file = "";

    DLOG("ini_agent ok %d", g_pid);

    return 0;
}

int fini_agent() {
    DLOG("fini_agent start %d", g_pid);
    // Do not IPC_RMID here: the CLI (main) is the single owner of queue lifetime.
    restore_threads(g_L);
    g_qid_send = -1;
    g_qid_recv = -1;
    g_client_pid = 0;
    DLOG("fini_agent ok %d", g_pid);
    return 0;
}

bool has_enabled_breakpoint() {
    for (int i = 0; i < (int) g_blist.size(); ++i) {
        if (g_blist[i].en) {
            return true;
        }
    }
    return false;
}

bool need_line_hook() {
    return g_step != 0 || g_until_active != 0 || has_enabled_breakpoint();
}

// Enable LUA_MASKLINE only while stepping or any BP is enabled; otherwise use a
// count hook so loop_recv can still drain IPC without per-line overhead.
void update_hook_mask(lua_State *L) {
    if (L == NULL) {
        L = g_L;
    }
    if (L == NULL) {
        return;
    }
    // Skip while agent is not attached (e.g. unit tests calling process_* helpers).
    if (g_opening != RUNNING_STATE_RUNNING && g_opening != RUNNING_STATE_BEGIN) {
        return;
    }
    int mask = need_line_hook() ? LUA_MASKLINE : LUA_MASKCOUNT;
    int count = need_line_hook() ? 0 : 1000;
    if (lua_gethookmask(L) != mask || lua_gethookcount(L) != count)
        lua_sethook(L, hook_handler, mask, count);
    // Synchronize only on transitions, not on every line hook.
    if (synchronized_mask != mask || synchronized_count != count) {
        for (const auto &entry : tracked_threads)
            if (entry.first != L && lua_gethook(entry.first) == hook_handler)
                lua_sethook(entry.first, hook_handler, mask, count);
        synchronized_mask = mask; synchronized_count = count;
    }
}

int send_show_chunked(const std::string &msg) {
    // SysV payload capped at QUEUED_MESSAGE_MSG_LEN (1023) usable bytes.
    const size_t maxlen = (size_t) QUEUED_MESSAGE_MSG_LEN;
    if (msg.size() <= maxlen) {
        return agent_send(SHOW_MSG, msg.c_str());
    }
    for (size_t off = 0; off < msg.size(); off += maxlen) {
        std::string piece = msg.substr(off, maxlen);
        if (agent_send(SHOW_MSG, piece.c_str()) != 0) {
            return -1;
        }
    }
    return 0;
}

int process_help_command() {
    std::string ret =
        "h\thelp commands (help)\n"
        "source FILE\tread debugger commands from a file (CLI)\n"
        "condition N [EXPR]\tset/clear a breakpoint condition\n"
        "info upvalues\tinspect selected closure captures\n"
        "GDB aliases: backtrace/where, break, info, next, step, continue,\n"
        "disable, enable, delete, print, list, frame, finish\n"
        "up/down [N]\tselect caller/callee frame\n"
        "info args / info frame / info breakpoints\n"
        "q\tquit\n"
        "bt\tshow cur call stack\n"
        "b\tadd breakpoint, eg: b test.lua:123 or b test.lua : 123\n"
        "tbreak/tb\ttemporary breakpoint (cleared on hit)\n"
        "i\tshow info, eg: i b / i locals (i l)\n"
        "n\tstep next line\n"
        "s\tstep into next line\n"
        "c\tcontinue run\n"
        "until/u\trun until line (or next line / leave frame)\n"
        "dis\tdisable breakpoint, eg: dis 1\n"
        "en\tenable breakpoint, eg: en 1\n"
        "d\tdelete breakpoint, eg: d 1\n"
        "p\tprint exp value, eg: p _G.xxx\n"
        "l\tlist code\n"
        "f\tselect stack frame\n"
        "fin\tfinish current call\n"
        "set\tset value, eg: set aa=1\n"
        "r\trun code, eg: r print(\"test\")\n";
    send_show_chunked(ret);
    return 0;
}

int process_bt_command(lua_State *L) {
    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    int depth = 0;
    char buff[128] = {0};
    std::string ret = "";
    while (lua_getstack(L, depth, &entry)) {
        int status = lua_getinfo(L, "Sln", &entry);
        if (status <= 0) {
            break;
        }

        // #0  0x00007f772b7abe30 in __nanosleep_nocancel () from /lib64/libpthread.so.0
        memset(buff, 0, sizeof(buff));
        snprintf(buff, sizeof(buff) - 1, "%d in %s at %s:%d\n", depth, entry.name ? entry.name : "?", entry.short_src,
                 entry.currentline);
        ret = ret + buff;
        depth++;
    }
    DLOG("process_bt_command %s", ret.c_str());
    send_show_chunked(ret);
    return 0;
}

bool find_and_push_val(lua_State *L, std::string param, int level) {

    int oldn = lua_gettop(L);

    DLOG("find_and_push_val oldn %d", oldn);

    if (g_load_getvar_string == 0) {
        const char *loadstr = "function dlua_getvarvalue (name, frame)\n"
                              "    local value, found\n"
                              "\n"
                              "    -- try local variables\n"
                              "    local i = 1\n"
                              "    while true do\n"
                              "        local n, v = debug.getlocal(frame + 2, i)\n"
                              "        if not n then\n"
                              "            break\n"
                              "        end\n"
                              "        if n == name then\n"
                              "            value = v\n"
                              "            found = true\n"
                              "        end\n"
                              "        i = i + 1\n"
                              "    end\n"
                              "    if found then\n"
                              "        return value, true\n"
                              "    end\n"
                              "\n"
                              "    -- try upvalues\n"
                              "    local func = debug.getinfo(frame + 2).func\n"
                              "    i = 1\n"
                              "    while true do\n"
                              "        local n, v = debug.getupvalue(func, i)\n"
                              "        if not n then\n"
                              "            break\n"
                              "        end\n"
                              "        if n == name then\n"
                              "            return v, true\n"
                              "        end\n"
                              "        i = i + 1\n"
                              "    end\n"
                              "\n"
                              "    return nil, false\n"
                              "end\n"
                              "";

        luaL_dostring(L, loadstr);
        lua_settop(L, oldn);
        g_load_getvar_string = 1;
    }

    lua_getglobal(L, "dlua_getvarvalue");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, oldn);
        return false;
    }

    lua_pushstring(L, param.c_str());
    lua_pushinteger(L, level);
    lua_pcall(L, 2, 2, 0);

    int newn = lua_gettop(L);
    if (newn > oldn) {
        bool ret = lua_toboolean(L, -1);
        if (ret) {
            lua_pop(L, 1);
            return true;
        } else {
            lua_settop(L, oldn);
            return false;
        }
    } else {
        lua_settop(L, oldn);
        return false;
    }
}

int get_input_val(std::string inputstr, std::map<std::string, int> &inputval, std::string &leftstr) {

    std::string str = inputstr;

    std::size_t left = str.find_first_of("[");
    std::size_t right = str.find_first_of("]");
    if (left == std::string::npos || right == std::string::npos || left >= right || left != 0) {
        return -1;
    }
    std::string inputvals = str.substr(left + 1, right - 1);

    inputstr.erase(0, right + 1);

    inputval.clear();
    std::string delimiter = ",";
    size_t pos = 0;
    while ((pos = inputvals.find(delimiter)) != std::string::npos) {
        std::string token = inputvals.substr(0, pos);
        token.erase(0, token.find_first_not_of(" "));
        token.erase(token.find_last_not_of(" ") + 1);
        if (token != "") {
            inputval[token] = 1;
        }
        inputvals.erase(0, pos + delimiter.length());
    }
    inputvals.erase(0, inputvals.find_first_not_of(" "));
    inputvals.erase(inputvals.find_last_not_of(" ") + 1);
    if (inputvals != "") {
        inputval[inputvals] = 1;
    }

    leftstr = inputstr;
    return 0;
}


void trim_inplace(std::string &s) {
    const char *ws = " \t";
    size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) {
        s.clear();
        return;
    }
    size_t e = s.find_last_not_of(ws);
    s.assign(s, b, e - b + 1);
}

bool is_digits(const std::string &s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), ::isdigit);
}

// Strip leading command verb as an exact token (not find_first_not_of char class).
// E.g. strip_command_verb("b bug.lua:1", "b") -> "bug.lua:1"
// Does not eat filename prefixes like leading 'b'/'p'/'r' or letters in "set".
void strip_command_verb(std::string &input, const std::string &verb) {
    trim_inplace(input);
    if (input.compare(0, verb.size(), verb) != 0) {
        return;
    }
    if (input.size() == verb.size()) {
        input.clear();
        return;
    }
    char next = input[verb.size()];
    if (next != ' ' && next != '\t') {
        return;
    }
    input.erase(0, verb.size());
    trim_inplace(input);
}

// Split "file:line" with optional spaces/tabs around ':'. Returns true if ':' found.
bool split_file_line(const std::string &bpos, std::string &file, std::string &linestr) {
    size_t cpos = bpos.find(':');
    if (cpos == std::string::npos) {
        return false;
    }
    file = bpos.substr(0, cpos);
    linestr = bpos.substr(cpos + 1);
    trim_inplace(file);
    trim_inplace(linestr);
    return true;
}

// Evaluate with locals shadowing upvalues shadowing globals. This is not a sandbox.
static int expression_index(lua_State *L) {
    lua_pushvalue(L, 2); lua_rawget(L, lua_upvalueindex(1));
    if (lua_toboolean(L, -1)) { lua_pushnil(L); return 1; }
    lua_pushvalue(L, 2); lua_gettable(L, lua_upvalueindex(2)); return 1;
}
int eval_in_frame(lua_State *L, int level, const std::string &expression) {
    int base = lua_gettop(L);
    if (luaL_loadstring(L, ("return (" + expression + ")").c_str()) != LUA_OK) return -1;
    int fn = lua_gettop(L);
    lua_newtable(L);
    int env = lua_gettop(L);
    lua_newtable(L); int names = lua_gettop(L);
    lua_Debug ar;
    if (lua_getstack(L, level, &ar) && lua_getinfo(L, "f", &ar)) {
        int closure = lua_gettop(L);
        for (int i = 1;; ++i) {
            const char *name = lua_getupvalue(L, closure, i);
            if (!name) break;
            lua_setfield(L, env, name);
            lua_pushboolean(L, 1); lua_setfield(L, names, name);
        }
        lua_pop(L, 1);
        for (int i = 1;; ++i) {
            const char *name = lua_getlocal(L, &ar, i);
            if (!name) break;
            if (name[0] != '(') {
                lua_setfield(L, env, name);
                lua_pushboolean(L, 1); lua_setfield(L, names, name);
            } else lua_pop(L, 1);
        }
    }
    lua_newtable(L);
    lua_pushvalue(L, names); lua_pushglobaltable(L);
    lua_pushcclosure(L, expression_index, 2); lua_setfield(L, -2, "__index");
    lua_setmetatable(L, env);
    lua_pop(L, 1); // names
    if (!lua_setupvalue(L, fn, 1)) lua_settop(L, fn);
    int status = lua_pcall(L, 0, 1, 0);
    assert(lua_gettop(L) == base + 1);
    return status == LUA_OK ? 0 : -1;
}

int process_b_command(lua_State *L, const std::vector <std::string> &result, char data[QUEUED_MESSAGE_MSG_LEN], bool temporary = false) {
    std::string file;
    std::string linestr;
    std::string ifparam = "";

    if (result.size() < 2) {
        if (g_step != 0) {
            // b
            lua_Debug entry;
            memset(&entry, 0, sizeof(entry));
            if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
                return 0;
            }
            int status = lua_getinfo(L, "Sln", &entry);
            if (status <= 0) {
                return 0;
            }
            file = entry.short_src;
            linestr = std::to_string(entry.currentline);
        } else {
            script_error("breakpoint need file:line\n");
            return 0;
        }
    } else {
        std::string input = data;
        strip_command_verb(input, "b");

        // Check if there is an 'if' condition
        // e.g.: b test.lua:33 if [a,b] a + b == 10
        // e.g.: b test.lua 33 if [a,b] a + b == 10
        size_t ifpos = std::string::npos;
        {
            // find word "if" with spaces around or preceded by space
            std::istringstream checkiss(input);
            std::string word;
            size_t curr = 0;
            while (checkiss >> word) {
                if (word == "if") {
                    ifpos = input.find("if", curr);
                    break;
                }
                curr = input.find(word, curr) + word.length();
            }
        }

        std::string bpos = "";
        if (ifpos != std::string::npos) {
            bpos = input.substr(0, ifpos);
            std::string rem = input.substr(ifpos);
            strip_command_verb(rem, "if");
            ifparam = rem;
        } else {
            bpos = input;
        }

        // Trim bpos (spaces and tabs)
        trim_inplace(bpos);

        DLOG("process_b_command start bpos %s ifparam %s", bpos.c_str(), ifparam.c_str());

        // Support formats:
        // 1) file:line (e.g., test.lua:34 or test.lua : 34, tabs ok)
        // 2) file line (e.g., test.lua 34)
        // 3) line (e.g., 34)
        // 4) func (e.g., funcname or table.funcname)
        if (split_file_line(bpos, file, linestr)) {
            if (file.empty() || !is_digits(linestr)) {
                agent_send(SHOW_MSG,
                         "invalid breakpoint location, expect file:line with numeric line, eg: b test.lua:123\n");
                return 0;
            }
        } else {
            std::vector<std::string> btokens;
            std::istringstream biss(bpos);
            for (std::string s; biss >> s;) {
                btokens.push_back(s);
            }
            if (btokens.size() == 2 && std::all_of(btokens[1].begin(), btokens[1].end(), ::isdigit)) {
                // e.g. b test.lua 123
                file = btokens[0];
                linestr = btokens[1];
            } else if (btokens.size() == 1 && std::all_of(btokens[0].begin(), btokens[0].end(), ::isdigit)) {
                // b 123
                lua_Debug entry;
                memset(&entry, 0, sizeof(entry));
                if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
                    return 0;
                }
                int status = lua_getinfo(L, "Sln", &entry);
                if (status <= 0) {
                    return 0;
                }
                file = entry.short_src;
                linestr = btokens[0];
            } else if (btokens.size() == 1) {
                // b xxx.xxx.xxx or b func
                std::string bpoint = btokens[0];
                std::string delimiter = ".";
                size_t pos = 0;
                std::vector <std::string> tokens;
                while ((pos = bpoint.find(delimiter)) != std::string::npos) {
                    std::string token = bpoint.substr(0, pos);
                    tokens.push_back(token);
                    bpoint.erase(0, pos + delimiter.length());
                }
                tokens.push_back(bpoint);

                int oldn = lua_gettop(L);

                lua_getglobal(L, tokens[0].c_str());
                for (int i = 0; i < (int)tokens.size() - 1; ++i) {
                    if (!lua_istable(L, -1)) {
                        lua_settop(L, oldn);
                        agent_send(SHOW_MSG, (std::string("can not find table ") + tokens[i]).c_str());
                        return 0;
                    }
                    lua_getfield(L, -1, tokens[i + 1].c_str());
                    lua_remove(L, -2);
                }

                lua_Debug entry;
                memset(&entry, 0, sizeof(entry));
                if (!lua_isfunction(L, -1)) {
                    lua_settop(L, oldn);
                    agent_send(SHOW_MSG,
                             (std::string("can not find function ") + tokens[tokens.size() - 1]).c_str());
                    return 0;
                }
                int status = lua_getinfo(L, ">S", &entry);
                if (status <= 0) {
                    lua_settop(L, oldn);
                    return 0;
                }

                lua_settop(L, oldn);

                file = entry.short_src;
                linestr = std::to_string(entry.linedefined + 1);
            } else {
                script_error("invalid breakpoint format, eg: b test.lua:123 or b test.lua 123\n");
                return 0;
            }
        }
    }

    DLOG("process_b_command start %s %s %s", file.c_str(), linestr.c_str(), ifparam.c_str());
    if (!is_digits(linestr)) {
        script_error("invalid line number, expect digits\n");
        return 0;
    }
    int line = atoi(linestr.c_str());

    std::string code = get_file_code(file, line);
    std::string tmpcode = code;
    tmpcode.erase(std::remove(tmpcode.begin(), tmpcode.end(), '\r'), tmpcode.end());
    tmpcode.erase(std::remove(tmpcode.begin(), tmpcode.end(), '\n'), tmpcode.end());
    tmpcode.erase(std::remove(tmpcode.begin(), tmpcode.end(), ' '), tmpcode.end());
    if (tmpcode == "") {
        std::string ret;
        char buff[128] = {0};
        snprintf(buff, sizeof(buff) - 1, "there is no code at %s:%d", file.c_str(), line);
        ret = buff;
        script_error(ret.c_str());
        return 0;
    }

    int bindex = -1;
    int maxno = -1;
    for (int i = 0; i < (int) g_blist.size(); ++i) {
        if (match_src(g_blist[i].file, file) && g_blist[i].line == line) {
            bindex = i;
        }
        if (g_blist[i].no > maxno) {
            maxno = g_blist[i].no;
        }
    }

    std::string iffunc = "";
    std::vector <std::string> iffuncparam;
    if (ifparam != "" && ifparam.find_first_not_of(" \t") != std::string::npos &&
        ifparam[ifparam.find_first_not_of(" \t")] != '[') {
        int top = lua_gettop(L);
        if (luaL_loadstring(L, ("return (" + ifparam + ")").c_str()) != LUA_OK) {
            script_error(lua_tostring(L, -1)); lua_settop(L, top); return 0;
        }
        lua_settop(L, top);
        iffunc = "@expression";
    } else if (ifparam != "") {
        std::string leftstr = "";
        std::map<std::string, int> inputval;
        if (get_input_val(ifparam, inputval, leftstr) != 0) {
            script_error("eg: b test.lua:33 if [a,b] a + b == 10 ");
            return 0;
        }
        ifparam = leftstr;

        int oldn = lua_gettop(L);
        std::string function_name = "dlua_debug_if_" + std::to_string(bindex < 0 ? maxno + 1 : g_blist[bindex].no);
        std::string loadstr = "function " + function_name + "(";
        for (auto it = inputval.begin(); it != inputval.end();) {
            loadstr = loadstr + it->first;
            it++;
            if (it != inputval.end()) {
                loadstr = loadstr + ",";
            }
        }
        loadstr = loadstr + ") return " + ifparam + " end";
        DLOG("process_b_command if %s", loadstr.c_str());
        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }
        lua_settop(L, oldn);

        iffunc = function_name;
        for (auto it = inputval.begin(); it != inputval.end(); it++) {
            iffuncparam.push_back(it->first);
        }
    }

    if (bindex == -1) {
        BreakPoint b;
        b.file = file;
        b.norm_file = normalize_src_path(file);
        b.line = line;
        b.no = maxno + 1;
        b.hit = 0;
        b.temporary = temporary;
        g_blist.push_back(b);
        bindex = g_blist.size() - 1;
    } else {
        g_blist[bindex].file = file;
        g_blist[bindex].norm_file = normalize_src_path(file);
        g_blist[bindex].temporary = temporary;
    }
    g_blist[bindex].en = true;
    g_blist[bindex].ifstr = ifparam;
    g_blist[bindex].iffunc = iffunc;
    g_blist[bindex].iffuncparam = iffuncparam;

    std::string ret;
    char buff[128] = {0};
    // Breakpoint 2 at 0x41458c: file lapi.c, line 968.
    snprintf(buff, sizeof(buff) - 1, "%s %d at file %s, line %d, if %s\n",
             temporary ? "Temporary breakpoint" : "Breakpoint", g_blist[bindex].no,
             g_blist[bindex].file.c_str(), g_blist[bindex].line, g_blist[bindex].ifstr.c_str());
    DLOG("process_b_command %d %s %d", g_blist[bindex].no, g_blist[bindex].file.c_str(), g_blist[bindex].line);
    ret = buff;
    agent_send(SHOW_MSG, ret.c_str());
    agent_send(SHOW_MSG, (std::string("code: ") + code).c_str());

    if (g_opening == RUNNING_STATE_RUNNING) scan_threads(L, false);
    update_hook_mask(L);
    return 0;
}

int process_i_command(lua_State *L, const std::vector <std::string> &result) {
    if (result.size() < 2) {
        script_error("info need param\n");
        return 0;
    }

    std::string param = result[1];
    if (param == "b" || param == "breakpoints") {
        std::string ret = "Num\tEnb\tDisp\tWhat\tHit\tIf\n";
        char buff[128] = {0};
        for (int i = 0; i < (int) g_blist.size(); ++i) {
            memset(buff, 0, sizeof(buff));
            snprintf(buff, sizeof(buff) - 1, "%d\t%s\t%s\t%s:%d\t%d\t%s\n", g_blist[i].no,
                     g_blist[i].en ? "y" : "n", g_blist[i].temporary ? "del" : "keep",
                     g_blist[i].file.c_str(), g_blist[i].line, g_blist[i].hit, g_blist[i].ifstr.c_str());
            ret = ret + buff;
        }
        DLOG("process_i_command b %s", ret.c_str());
        send_show_chunked(ret);
    } else if (param == "upvalues") {
        lua_Debug ar;
        if (!g_step || !lua_getstack(L, g_step_debug_level, &ar) || !lua_getinfo(L, "f", &ar)) {
            script_error("no stopped stack frame\n"); return 0;
        }
        int fn = lua_gettop(L);
        std::string output = "Upvalues:\n";
        for (int i = 1;; ++i) {
            const char *name = lua_getupvalue(L, fn, i);
            if (!name) break;
            std::string value;
            int type = lua_type(L, -1);
            if (type == LUA_TSTRING) value = std::string("\"") + lua_tostring(L, -1) + "\"";
            else if (type == LUA_TNUMBER) value = lua_isinteger(L, -1) ? std::to_string(lua_tointeger(L, -1)) : std::to_string(lua_tonumber(L, -1));
            else if (type == LUA_TBOOLEAN) value = lua_toboolean(L, -1) ? "true" : "false";
            else value = lua_typename(L, type);
            output += std::string("  ") + name + " = " + value + "\n";
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        send_show_chunked(output);
    } else if (param == "locals" || param == "l" || param == "args") {
        if (g_step == 0) {
            script_error("need in step mode\n");
            return 0;
        }
        lua_Debug entry;
        memset(&entry, 0, sizeof(entry));
        if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
            script_error("no stack frame\n");
            return 0;
        }
        lua_getinfo(L, "u", &entry);
        std::string ret = param == "args" ? "Arguments:\n" : "Locals:\n";
        char buff[256] = {0};
        int i = 1;
        int shown = 0;
        while (1) {
            if (param == "args" && i > entry.nparams) break;
            const char *name = lua_getlocal(L, &entry, i);
            if (name == NULL) {
                break;
            }
            if (name[0] != '(') {
                std::string val;
                int tp = lua_type(L, -1);
                if (tp == LUA_TNUMBER) {
                    if (lua_isinteger(L, -1)) {
                        val = std::to_string((long long) lua_tointeger(L, -1));
                    } else {
                        val = std::to_string(lua_tonumber(L, -1));
                    }
                } else if (tp == LUA_TSTRING) {
                    val = std::string("\"") + lua_tostring(L, -1) + "\"";
                } else if (tp == LUA_TBOOLEAN) {
                    val = lua_toboolean(L, -1) ? "true" : "false";
                } else if (tp == LUA_TNIL) {
                    val = "nil";
                } else {
                    val = lua_typename(L, tp);
                }
                memset(buff, 0, sizeof(buff));
                snprintf(buff, sizeof(buff) - 1, "  %s = %s\n", name, val.c_str());
                ret += buff;
                shown++;
            }
            lua_pop(L, 1);
            i++;
        }
        if (shown == 0) {
            ret += "  (none)\n";
        }
        send_show_chunked(ret);
    } else {
        script_error("param not support, try: i b / i locals\n");
        return 0;
    }

    return 0;
}

int process_n_command(lua_State *L) {
    if (g_step != 0) {
        g_step_next = 1;
        update_hook_mask(L);
    }
    return 0;
}

int process_fin_command(lua_State *L) {
    if (g_step != 0) {
        g_step_next_out = 1;
        update_hook_mask(L);
    }
    return 0;
}

int process_s_command(lua_State *L) {
    if (g_step != 0) {
        g_step_next_in = 1;
        update_hook_mask(L);
    }
    return 0;
}

int process_c_command(lua_State *L) {
    g_step = 0;
    g_step_next = 0;
    g_step_next_in = 0;
    g_step_next_out = 0;
    g_step_last_file = "";
    g_step_last_func = "";
    g_step_last_line = 0;
    g_step_last_level = 0;
    g_step_debug_level = 0;
    g_until_active = 0;
    update_hook_mask(L);
    return 0;
}

int process_dis_command(lua_State *L, const std::vector <std::string> &result) {
    int bid = -1;
    if (result.size() >= 2) {
        bid = atoi(result[1].c_str());
    }

    for (int i = 0; i < g_blist.size(); ++i) {
        if (g_blist[i].no == bid || bid == -1) {
            g_blist[i].en = false;
        }
    }

    char buff[128] = {0};
    if (bid != -1) {
        snprintf(buff, sizeof(buff) - 1, "disable breakpoint %d\n", bid);
    } else {
        snprintf(buff, sizeof(buff) - 1, "disable all breakpoint\n");
    }
    std::string ret = buff;
    agent_send(SHOW_MSG, ret.c_str());
    if (g_opening == RUNNING_STATE_RUNNING) scan_threads(L, false);
    update_hook_mask(L);
    return 0;
}

int process_en_command(lua_State *L, const std::vector <std::string> &result) {
    int bid = -1;
    if (result.size() >= 2) {
        bid = atoi(result[1].c_str());
    }

    for (int i = 0; i < g_blist.size(); ++i) {
        if (g_blist[i].no == bid || bid == -1) {
            g_blist[i].en = true;
        }
    }

    char buff[128] = {0};
    if (bid != -1) {
        snprintf(buff, sizeof(buff) - 1, "enable breakpoint %d\n", bid);
    } else {
        snprintf(buff, sizeof(buff) - 1, "enable all breakpoint\n");
    }
    std::string ret = buff;
    agent_send(SHOW_MSG, ret.c_str());
    if (g_opening == RUNNING_STATE_RUNNING) scan_threads(L, false);
    update_hook_mask(L);
    return 0;
}

int process_d_command(lua_State *L, const std::vector <std::string> &result) {
    int bid = -1;
    if (result.size() >= 2) {
        bid = atoi(result[1].c_str());
    }

    if (bid == -1) {
        g_blist.clear();
    } else {
        for (auto it = g_blist.begin(); it != g_blist.end(); ++it) {
            if (it->no == bid) {
                g_blist.erase(it);
                break;
            }
        }
    }

    char buff[128] = {0};
    if (bid != -1) {
        snprintf(buff, sizeof(buff) - 1, "delete breakpoint %d\n", bid);
    } else {
        snprintf(buff, sizeof(buff) - 1, "delete all breakpoint\n");
    }
    std::string ret = buff;
    agent_send(SHOW_MSG, ret.c_str());
    if (g_opening == RUNNING_STATE_RUNNING) scan_threads(L, false);
    update_hook_mask(L);
    return 0;
}

int process_p_command(lua_State *L, const std::vector <std::string> &result, char data[QUEUED_MESSAGE_MSG_LEN]) {
    if (result.size() < 2) {
        script_error("print need param\n");
        g_script_error = true; return 0;
    }

    if (g_step == 0) {
        script_error("need in step mode\n");
        g_script_error = true; return 0;
    }

    std::string input = data;
    strip_command_verb(input, "p");
    trim_inplace(input);

    std::string param = input;

    DLOG("process_p_command start %s", param.c_str());

    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
        g_script_error = true; return 0;
    }
    int status = lua_getinfo(L, "Sln", &entry);
    if (status <= 0) {
        g_script_error = true; return 0;
    }

    int oldn = lua_gettop(L);

    DLOG("process_p_command oldn %d", oldn);

    if (g_load_pprint_string == 0) {
        const char *loadstr = "local function dlua_unprintable_cb(s)\n"
                              "    return string.format(\"\\\\%03d\", string.byte(s, 1, 1))\n"
                              "end\n"
                              "\n"
                              "local function dlua_tostring (value)\n"
                              "    local typestr = type(value)\n"
                              "    local ptvalue = tostring(value)\n"
                              "\n"
                              "    if typestr == \"table\" or typestr == \"function\" or typestr == \"userdata\" then\n"
                              "        ptvalue = string.format(\"[%s]\", ptvalue)\n"
                              "    elseif typestr == \"string\" then\n"
                              "        ptvalue = string.gsub(ptvalue, \"\\r\", \"\\\\r\")\n"
                              "        ptvalue = string.gsub(ptvalue, \"\\n\", \"\\\\n\")\n"
                              "        ptvalue = string.gsub(ptvalue, \"%c\", dlua_unprintable_cb)\n"
                              "        ptvalue = string.format(\"\\\"%s\\\"\", ptvalue)\n"
                              "    end\n"
                              "\n"
                              "    return ptvalue\n"
                              "end\n"
                              "\n"
                              "local function dlua_tprint (tbl, indent, visit, path, max)\n"
                              "    if not indent then\n"
                              "        indent = 0\n"
                              "    end\n"
                              "    local ret = \"\"\n"
                              "    for k, v in pairs(tbl) do\n"
                              "        if type(v) ~= \"function\" and type(v) ~= \"userdata\" and type(v) ~= \"thread\" then\n"
                              "            local formatting = string.rep(\"  \", indent) .. dlua_tostring(k) .. \": \"\n"
                              "            if type(v) == \"table\" then\n"
                              "                if visit[v] then\n"
                              "                    ret = ret .. formatting .. \"*Recursion at \" .. visit[v] .. \"*\\n\"\n"
                              "                else\n"
                              "                    visit[v] = path .. \"/\" .. dlua_tostring(k)\n"
                              "                    ret = ret .. formatting .. \"\\n\" .. dlua_tprint(v, indent + 1, visit, path .. \"/\" .. dlua_tostring(k), max)\n"
                              "                end\n"
                              "            elseif type(v) == 'boolean' or type(v) == 'number' then\n"
                              "                ret = ret .. formatting .. dlua_tostring(v) .. \"\\n\"\n"
                              "            elseif type(v) == 'string' then\n"
                              "                ret = ret .. formatting .. \"'\" .. dlua_tostring(v) .. \"'\" .. \"\\n\"\n"
                              "            end\n"
                              "            if #ret > max then\n"
                              "                break\n"
                              "            end\n"
                              "        end\n"
                              "    end\n"
                              "    return ret\n"
                              "end\n"
                              "\n"
                              "function dlua_pprint (tbl)\n"
                              "    local path = \"\"\n"
                              "    local visit = {}\n"
                              "    if type(tbl) ~= \"table\" then\n"
                              "        return dlua_tostring(tbl)\n"
                              "    end\n"
                              "    local max = 1024 * 1024\n"
                              "    local ret = dlua_tprint(tbl, 0, visit, path, max)\n"
                              "    if #ret > max then\n"
                              "        ret = ret .. \"...\"\n"
                              "    end\n"
                              "    return ret\n"
                              "end\n"
                              "return _G.dlua_pprint(\"ok\")";

        luaL_dostring(L, loadstr);
        std::string ret = lua_tostring(L, -1);
        lua_settop(L, oldn);
        DLOG("luaL_dostring ret %s", ret.c_str());
        g_load_pprint_string = 1;
    }

    lua_getglobal(L, "dlua_pprint");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, oldn);
        script_error("get dlua_pprint fail\n");
        g_script_error = true; return 0;
    }

    if (result.size() >= 3 && param.length() > 0 && param[0] == '[') {
        // p [a] a.t
        std::string leftstr;
        std::map<std::string, int> inputval;
        if (get_input_val(param, inputval, leftstr) != 0) {
            script_error("eg: p [t] t.a");
            lua_settop(L, oldn);
            g_script_error = true; return 0;
        }

        std::string loadstr = "function dlua_p_val(";
        for (auto it = inputval.begin(); it != inputval.end();) {
            loadstr = loadstr + it->first;
            it++;
            if (it != inputval.end()) {
                loadstr = loadstr + ",";
            }
        }
        loadstr = loadstr + ")\n return " + leftstr + "\n end\n";
        DLOG("process_p_command p %s", loadstr.c_str());
        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            agent_send(SHOW_MSG, ret.c_str());
            g_script_error = true; return 0;
        }

        lua_getglobal(L, "dlua_p_val");
        if (!lua_isfunction(L, -1)) {
            lua_settop(L, oldn);
            script_error("get dlua_p_val fail\n");
            g_script_error = true; return 0;
        }

        for (auto it = inputval.begin(); it != inputval.end(); it++) {
            if (!find_and_push_val(L, it->first, g_step_debug_level)) {
                lua_settop(L, oldn);
                agent_send(SHOW_MSG, (std::string("can not find val ") + it->first).c_str());
                g_script_error = true; return 0;
            }
        }

        if (lua_pcall(L, inputval.size(), 1, 0) != LUA_OK) {
            script_error(lua_tostring(L, -1)); lua_settop(L, oldn); return 0;
        }

        if (lua_pcall(L, 1, 1, 0) != LUA_OK) g_script_error = true;
    } else {
        // p aa
        bool find = find_and_push_val(L, param, g_step_debug_level);
        if (!find) {
            if (eval_in_frame(L, g_step_debug_level, param) != 0) g_script_error = true;
            else if (lua_pcall(L, 1, 1, 0) != LUA_OK) g_script_error = true;
            DLOG("call dlua_pprint %s", param.c_str());
        } else {
            if (lua_pcall(L, 1, 1, 0) != LUA_OK) g_script_error = true;
        }
    }

    int newn = lua_gettop(L);
    if (newn > oldn) {
        std::string ret = lua_tostring(L, -1);

        std::string delimiter = "\n";
        size_t pos = 0;
        while ((pos = ret.find(delimiter)) != std::string::npos) {
            std::string token = ret.substr(0, pos);
            agent_send(SHOW_MSG, token.c_str());
            ret.erase(0, pos + delimiter.length());
        }
        agent_send(SHOW_MSG, ret.c_str());
    }

    lua_settop(L, oldn);

    return 0;
}

int process_l_command(lua_State *L, const std::vector <std::string> &result) {
    int width = 5;
    if (result.size() >= 2) {
        width = atoi(result[1].c_str());
        if (width <= 0) {
            width = 5;
        }
    }

    if (g_step == 0) {
        script_error("need in step mode\n");
        return 0;
    }

    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
        return 0;
    }
    int status = lua_getinfo(L, "Sln", &entry);
    if (status <= 0) {
        return 0;
    }
    std::string file = entry.short_src;
    std::string linestr = std::to_string(entry.currentline);
    int curline = atoi(linestr.c_str());

    for (int i = -width; i <= width; ++i) {
        int line = i + curline;
        if (curline <= 0) {
            continue;
        }
        std::string code = get_file_code(file, line);
        if (code == "") {
            continue;
        }
        std::string ret;
        char buff[128] = {0};
        snprintf(buff, sizeof(buff) - 1, "%d %s\n", line, code.c_str());
        ret = buff;
        agent_send(SHOW_MSG, ret.c_str());
    }

    return 0;
}

int process_f_command(lua_State *L, const std::vector <std::string> &result) {
    if (g_step == 0) {
        script_error("need in step mode\n");
        return 0;
    }

    int frame = g_step_debug_level;
    if (result.size() > 2 || (result.size() == 2 &&
        (!is_digits(result[1]) || result[1].size() > 8))) {
        script_error("invalid frame number\n");
        return 0;
    }
    if (result.size() == 2) frame = atoi(result[1].c_str());

    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, frame, &entry) <= 0) {
        char buff[128] = {0};
        g_script_error = true;
        snprintf(buff, sizeof(buff) - 1, "frame set fail %d\n", frame);
        std::string ret = buff;
        agent_send(SHOW_MSG, ret.c_str());
    } else {
        int status = lua_getinfo(L, "Sln", &entry);
        if (status <= 0) {
            char buff[128] = {0};
            g_script_error = true;
        snprintf(buff, sizeof(buff) - 1, "frame set fail %d\n", frame);
            std::string ret = buff;
            agent_send(SHOW_MSG, ret.c_str());
        } else {
            g_step_debug_level = frame;

            // #0  usage () at main.cpp:16
            char buff[128] = {0};
            std::string curfunc = entry.name ? entry.name : "?";
            std::string curfile = entry.short_src;
            int curline = entry.currentline;
            snprintf(buff, sizeof(buff) - 1, "#%d %s at %s:%d\n", frame, curfunc.c_str(), curfile.c_str(), curline);
            std::string ret = buff;
            agent_send(SHOW_MSG, ret.c_str());

            // 16          printf("dlua: pid\n");
            std::string code = get_file_code(curfile, curline);
            memset(buff, 0, sizeof(buff));
            snprintf(buff, sizeof(buff) - 1, "%d %s\n", curline, code.c_str());
            ret = buff;
            agent_send(SHOW_MSG, ret.c_str());
        }
    }

    return 0;
}

int process_set_command(lua_State *L, const std::vector <std::string> &result, char data[QUEUED_MESSAGE_MSG_LEN]) {
    if (result.size() < 2) {
        script_error("set need param\n");
        return 0;
    }

    if (g_step == 0) {
        script_error("need in step mode\n");
        return 0;
    }

    std::string input = data;
    strip_command_verb(input, "set");
    trim_inplace(input);

    std::map<std::string, int> inputval;
    if (result.size() >= 3 && input.length() > 0 && input[0] == '[') {
        // set [a] a.t = 123
        std::string leftstr;
        if (get_input_val(input, inputval, leftstr) != 0) {
            script_error("eg: set [t] t.a=1");
            return 0;
        }
        input = leftstr;
    }

    std::string delimiter = "=";
    size_t pos = input.find(delimiter);
    if (pos == std::string::npos) {
        agent_send(SHOW_MSG, "param is xxx=xxx\n");
        return 0;
    }
    std::string val = input.substr(0, pos);
    input.erase(0, pos + delimiter.length());

    val.erase(0, val.find_first_not_of(" "));
    val.erase(val.find_last_not_of(" ") + 1);
    input.erase(0, input.find_first_not_of(" "));
    input.erase(input.find_last_not_of(" ") + 1);

    DLOG("process_set_command set %s to %s", val.c_str(), input.c_str());

    int oldn = lua_gettop(L);

    if (g_load_setvar_string == 0) {
        const char *loadstr = "function dlua_setvarvalue (name, frame, val, level)\n"
                              "    local found\n"
                              "\n"
                              "    -- try local variables\n"
                              "    local i = 1\n"
                              "    while true do\n"
                              "        local n, v = debug.getlocal(frame + level, i)\n"
                              "        if not n then\n"
                              "            break\n"
                              "        end\n"
                              "        if n == name then\n"
                              "            debug.setlocal(frame + level, i, val)\n"
                              "            found = true\n"
                              "        end\n"
                              "        i = i + 1\n"
                              "    end\n"
                              "    if found then\n"
                              "        return true\n"
                              "    end\n"
                              "\n"
                              "    -- try upvalues\n"
                              "    local func = debug.getinfo(frame + level).func\n"
                              "    i = 1\n"
                              "    while true do\n"
                              "        local n, v = debug.getupvalue(func, i)\n"
                              "        if not n then\n"
                              "            break\n"
                              "        end\n"
                              "        if n == name then\n"
                              "            debug.setupvalue(func, i, val)\n"
                              "            return true\n"
                              "        end\n"
                              "        i = i + 1\n"
                              "    end\n"
                              "\n"
                              "    return false\n"
                              "end"
                              "";

        luaL_dostring(L, loadstr);
        lua_settop(L, oldn);
        g_load_setvar_string = 1;
    }

    if (inputval.empty()) {
        std::string loadstr =
                "if not dlua_setvarvalue(\"" + val + "\"," + std::to_string(g_step_debug_level) + "," + input + ", 3" +
                ") then\n";
        loadstr += val + "=" + input + "\n";
        loadstr += "end\n";
        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }
    } else {
        std::string loadstr = "function dlua_set_val(";
        for (auto it = inputval.begin(); it != inputval.end();) {
            loadstr = loadstr + it->first;
            it++;
            if (it != inputval.end()) {
                loadstr = loadstr + ",";
            }
        }
        loadstr = loadstr + ")\n" + val + "=" + input + "\n";
        loadstr = loadstr + "return ";
        for (auto it = inputval.begin(); it != inputval.end();) {
            loadstr = loadstr + it->first;
            it++;
            if (it != inputval.end()) {
                loadstr = loadstr + ",";
            }
        }
        loadstr = loadstr + "\n end\n";
        DLOG("process_set_command p %s", loadstr.c_str());
        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }

        lua_settop(L, oldn);

        lua_getglobal(L, "dlua_set_val");
        if (!lua_isfunction(L, -1)) {
            lua_settop(L, oldn);
            script_error("get dlua_set_val fail\n");
            return 0;
        }

        for (auto it = inputval.begin(); it != inputval.end(); it++) {
            if (!find_and_push_val(L, it->first, g_step_debug_level)) {
                lua_settop(L, oldn);
                script_error((std::string("can not find val ") + it->first).c_str());
                return 0;
            }
        }

        DLOG("process_set_command oldn %d", oldn);
        int ret = lua_pcall(L, inputval.size(), inputval.size(), 0);
        if (ret != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }
        DLOG("process_set_command newn %d", lua_gettop(L));
        DLOG("process_set_command top %d", lua_isinteger(L, -1) > 0 ? lua_tointeger(L, -1) : -2020);

        int index = -inputval.size();
        for (auto it = inputval.begin(); it != inputval.end(); it++) {
            std::string name = it->first;
            int curoldn = lua_gettop(L);

            lua_getglobal(L, "dlua_setvarvalue");
            if (!lua_isfunction(L, -1)) {
                lua_settop(L, oldn);
                script_error("get dlua_setvarvalue fail\n");
                return 0;
            }

            lua_pushstring(L, name.c_str());
            lua_pushinteger(L, g_step_debug_level);
            lua_pushnil(L);
            lua_pushinteger(L, 2);
            lua_copy(L, index - 5, -2);

            DLOG("process_set_command calln %d", lua_gettop(L));
            DLOG("process_set_command param1 %s", lua_isstring(L, -4) > 0 ? lua_tostring(L, -4) : "-2020");
            DLOG("process_set_command param2 %d", lua_isinteger(L, -3) > 0 ? lua_tointeger(L, -3) : -2020);
            DLOG("process_set_command param3 %d", lua_isinteger(L, -2) > 0 ? lua_tointeger(L, -2) : -2020);
            DLOG("process_set_command param4 %d", lua_isinteger(L, -1) > 0 ? lua_tointeger(L, -1) : -2020);

            ret = lua_pcall(L, 4, 1, 0);
            if (ret != 0) {
                std::string ret = lua_tostring(L, -1);
                lua_settop(L, oldn);
                script_error(ret.c_str());
                return 0;
            }

            bool suc = lua_toboolean(L, -1);
            if (!suc) {
                lua_settop(L, oldn);
                script_error((std::string("dlua_setvarvalue set ") + name + " fail").c_str());
                return 0;
            }

            DLOG("process_set_command set back %s %d", name.c_str(), index);

            lua_settop(L, curoldn);
            index++;
        }
    }

    DLOG("luaL_dostring ret ok");

    agent_send(SHOW_MSG, "set ok");
    lua_settop(L, oldn);

    return 0;
}

int process_r_command(lua_State *L, const std::vector <std::string> &result, char data[QUEUED_MESSAGE_MSG_LEN]) {
    if (result.size() < 2) {
        script_error("r need param\n");
        return 0;
    }

    if (g_step == 0) {
        script_error("need in step mode\n");
        return 0;
    }

    std::string input = data;
    strip_command_verb(input, "r");
    trim_inplace(input);

    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
        script_error("no stack frame\n"); return 0;
    }
    int status = lua_getinfo(L, "Sln", &entry);
    if (status <= 0) {
        return 0;
    }

    int oldn = lua_gettop(L);

    if (input[0] == '[') {
        // r [a] print(a.t)
        std::string leftstr;
        std::map<std::string, int> inputval;
        if (get_input_val(input, inputval, leftstr) != 0) {
            script_error("eg: p [t] t.a");
            return 0;
        }

        std::string loadstr = "function dlua_r_val(";
        for (auto it = inputval.begin(); it != inputval.end();) {
            loadstr = loadstr + it->first;
            it++;
            if (it != inputval.end()) {
                loadstr = loadstr + ",";
            }
        }
        loadstr = loadstr + ")\n  " + leftstr + "\n end\n";
        DLOG("process_r_command p %s", loadstr.c_str());
        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }

        lua_getglobal(L, "dlua_r_val");
        if (!lua_isfunction(L, -1)) {
            lua_settop(L, oldn);
            script_error("get dlua_r_val fail\n");
            return 0;
        }

        for (auto it = inputval.begin(); it != inputval.end(); it++) {
            if (!find_and_push_val(L, it->first, g_step_debug_level)) {
                lua_settop(L, oldn);
                script_error((std::string("can not find val ") + it->first).c_str());
                return 0;
            }
        }

        int ret = lua_pcall(L, inputval.size(), 0, 0);
        if (ret != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }
        lua_settop(L, oldn);
    } else {
        std::string loadstr = "function dlua_r_val(";
        loadstr = loadstr + ")\n  " + input + "\n end\n";
        DLOG("process_r_command p %s", loadstr.c_str());

        int status = luaL_dostring(L, loadstr.c_str());
        if (status != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }

        lua_getglobal(L, "dlua_r_val");
        if (!lua_isfunction(L, -1)) {
            lua_settop(L, oldn);
            script_error("get dlua_r_val fail\n");
            return 0;
        }

        int ret = lua_pcall(L, 0, 0, 0);
        if (ret != 0) {
            std::string ret = lua_tostring(L, -1);
            lua_settop(L, oldn);
            script_error(ret.c_str());
            return 0;
        }
        lua_settop(L, oldn);
    }

    return 0;
}

int process_until_command(lua_State *L, const std::vector <std::string> &result) {
    if (g_step == 0) {
        script_error("need in step mode\n");
        return 0;
    }

    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, g_step_debug_level, &entry) <= 0) {
        return 0;
    }
    int status = lua_getinfo(L, "Sln", &entry);
    if (status <= 0) {
        return 0;
    }

    int target_line = entry.currentline + 1;
    if (result.size() >= 2) {
        if (!is_digits(result[1])) {
            script_error("until need line number, eg: until 40\n");
            return 0;
        }
        target_line = atoi(result[1].c_str());
    }

    g_until_file = entry.short_src ? entry.short_src : "";
    g_until_line = target_line;
    g_until_level = lastlevel(L);
    g_until_active = 1;

    g_step = 0;
    g_step_next = 0;
    g_step_next_in = 0;
    g_step_next_out = 0;

    char buff[128] = {0};
    snprintf(buff, sizeof(buff) - 1, "until %s:%d\n", g_until_file.c_str(), g_until_line);
    agent_send(SHOW_MSG, buff);
    update_hook_mask(L);
    return 0;
}

int process_condition(lua_State *L, const std::vector<std::string> &words, const std::string &input) {
    if (words.size() < 2 || !is_digits(words[1]) || words[1].size() > 8) {
        script_error("condition requires a breakpoint number\n"); return 0;
    }
    int number = atoi(words[1].c_str());
    for (size_t i = 0; i < g_blist.size(); ++i) {
        if (g_blist[i].no != number) continue;
        if (words.size() == 2) {
            g_blist[i].ifstr.clear(); g_blist[i].iffunc.clear(); g_blist[i].iffuncparam.clear(); return 0;
        }
        std::string expression = input.substr(input.find(words[1]) + words[1].size());
        BreakPoint old = g_blist[i];
        std::string command = "b " + old.file + ":" + std::to_string(old.line) + " if " + expression;
        if (command.size() >= QUEUED_MESSAGE_MSG_LEN) { script_error("condition too long\n"); return 0; }
        char data[QUEUED_MESSAGE_MSG_LEN] = {0}; strncpy(data, command.c_str(), sizeof(data) - 1);
        process_b_command(L, {"b", old.file + ":" + std::to_string(old.line)}, data, old.temporary);
        g_blist[i].en = old.en;
        return 0;
    }
    script_error("breakpoint not found\n"); return 0;
}

int process_command(lua_State *L, long type, char data[QUEUED_MESSAGE_MSG_LEN]) {
    std::string command = data;
    if (command == "") {
        return 0;
    }
    std::vector <std::string> result;
    std::istringstream iss(command);
    for (std::string s; iss >> s;) {
        result.push_back(s);
    }
    if (result.empty()) {
        return 0;
    }
    std::string token = result[0];
    const std::map<std::string, std::string> aliases = {
        {"help", "h"}, {"backtrace", "bt"}, {"where", "bt"},
        {"break", "b"}, {"info", "i"}, {"next", "n"},
        {"step", "s"}, {"continue", "c"}, {"disable", "dis"},
        {"enable", "en"}, {"delete", "d"}, {"print", "p"},
        {"list", "l"}, {"frame", "f"}, {"finish", "fin"}
    };
    auto alias = aliases.find(token);
    if (alias != aliases.end()) {
        std::string rest = command;
        strip_command_verb(rest, token);
        token = alias->second;
        command = token + (rest.empty() ? "" : " " + rest);
        memset(data, 0, QUEUED_MESSAGE_MSG_LEN);
        strncpy(data, command.c_str(), QUEUED_MESSAGE_MSG_LEN - 1);
        result[0] = token;
    }
    if ((token == "l" && (result.size() > 2 || (result.size() == 2 &&
         (!is_digits(result[1]) || result[1].size() > 4)))) ||
        (token == "i" && result.size() != 2)) {
        script_error("invalid command arguments\n"); return 0;
    }
    if (token == "up" || token == "down") {
        if (g_step == 0 || result.size() > 2 ||
            (result.size() == 2 && (!is_digits(result[1]) || result[1].size() > 8))) {
            script_error("need stopped frame and nonnegative count\n");
            return 0;
        }
        int count = result.size() == 2 ? atoi(result[1].c_str()) : 1;
        int target = g_step_debug_level + (token == "up" ? count : -count);
        if (target < 0 || target > lastlevel(L)) {
            script_error("frame out of range\n");
            return 0;
        }
        return process_f_command(L, {"f", std::to_string(target)});
    }
    if (token == "i" && result.size() == 2 && result[1] == "frame")
        return process_f_command(L, {"f"});
    if (token == "en" || token == "dis" || token == "d") {
        if (result.size() > 2 || (result.size() == 2 && (!is_digits(result[1]) || result[1].size() > 8))) {
            script_error("invalid breakpoint number\n"); return 0;
        }
        if (result.size() == 2) {
            bool found = false;
            for (const auto &bp : g_blist) if (bp.no == atoi(result[1].c_str())) found = true;
            if (!found) { script_error("breakpoint not found\n"); return 0; }
        }
    }
    int ret = 0;

    if (token == "condition") {
        ret = process_condition(L, result, command);
    } else if (token == "h") {
        ret = process_help_command();
    } else if (token == "bt") {
        ret = process_bt_command(L);
    } else if (token == "b") {
        ret = process_b_command(L, result, data, false);
    } else if (token == "tbreak" || token == "tb") {
        std::string rest = data;
        strip_command_verb(rest, token);
        std::string fake = std::string("b ") + rest;
        char databuf[QUEUED_MESSAGE_MSG_LEN];
        memset(databuf, 0, sizeof(databuf));
        strncpy(databuf, fake.c_str(), QUEUED_MESSAGE_MSG_LEN - 1);
        std::vector <std::string> res2 = result;
        res2[0] = "b";
        ret = process_b_command(L, res2, databuf, true);
    } else if (token == "i") {
        ret = process_i_command(L, result);
    } else if (token == "n") {
        ret = process_n_command(L);
    } else if (token == "s") {
        ret = process_s_command(L);
    } else if (token == "c") {
        ret = process_c_command(L);
    } else if (token == "until" || token == "u") {
        ret = process_until_command(L, result);
    } else if (token == "dis") {
        ret = process_dis_command(L, result);
    } else if (token == "en") {
        ret = process_en_command(L, result);
    } else if (token == "d") {
        ret = process_d_command(L, result);
    } else if (token == "p") {
        ret = process_p_command(L, result, data);
    } else if (token == "l") {
        ret = process_l_command(L, result);
    } else if (token == "f") {
        ret = process_f_command(L, result);
    } else if (token == "set") {
        ret = process_set_command(L, result, data);
    } else if (token == "fin") {
        ret = process_fin_command(L);
    } else if (token == "r") {
        ret = process_r_command(L, result, data);
    } else {
        script_error("use h for help\n");
    }

    if (g_step != 0 && g_step_next_in == 0 && g_step_next == 0 && g_step_next_out == 0 && g_until_active == 0) {
        agent_send(INPUT_MSG, "");
    }

    return ret;
}

int process_msg(lua_State *L, long type, char data[QUEUED_MESSAGE_MSG_LEN]) {
    if (type == CLIENT_MSG) {
        std::string pid = data;
        if (is_digits(pid) && pid.size() <= 9 && atoi(data) > 0) g_client_pid = atoi(data);
        return 0;
    }
    if (type == RELEASE_MSG) {
        g_script_session = g_script_pending = false;
        if (g_script_sequence && !g_script_was_stopped) process_c_command(L);
        g_script_sequence = false;
        return 0;
    }
    if (type == SCRIPT_MSG) {
        g_script_idle_deadline = time(NULL) + 15;
        if (!g_script_sequence) {
            g_script_was_stopped = g_step != 0;
            g_script_sequence = true;
        }
        g_script_session = true;
        std::istringstream input(data);
        std::vector<std::string> words;
        for (std::string w; input >> w;) words.push_back(w);
        const std::set<std::string> run = {"s", "step", "n", "next", "c", "continue", "u", "until", "fin", "finish"};
        bool running = !words.empty() && run.count(words[0]);
        g_script_error = false;
        if (running && ((words.size() > 1 && words[0] != "until" && words[0] != "u") || words.size() > 2)) {
            script_error("invalid run-control arguments\n");
        } else if (words.empty()) {
            script_error("empty scripted command\n");
        } else if (running && (words[0] == "fin" || words[0] == "finish") && lastlevel(L) == 0) {
            script_error("cannot finish the outermost Lua frame\n");
        } else {
            g_step = 1;
            if (running) {
                lua_Debug ar;
                if (lua_getstack(L, 0, &ar) && lua_getinfo(L, "Sln", &ar)) {
                    g_step_last_file = ar.short_src;
                    g_step_last_line = ar.currentline;
                    g_step_last_level = lastlevel(L);
                    g_step_last_func = ar.name ? ar.name : "?";
                }
            }
            int top = lua_gettop(L);
            process_command(L, COMMAND_MSG, data);
            lua_settop(L, top);
            update_hook_mask(L);
        }
        if (running && !g_script_error) {
            g_script_session = false;
            g_script_pending = true;
            g_script_run_thread = L;
            g_script_skip_hook = !g_inside_stop;
            g_script_run_deadline = time(NULL) + 8;
            return 0; // completion ACK is sent at the next stop, not on dispatch
        }
        return agent_send(RESULT_MSG, g_script_error ? "error" : "ok");
    }
    if (type == COMMAND_MSG) {
        return process_command(L, type, data);
    }
    return 0;
}

bool check_client_lease() {
    bool dead = false;
    if (g_client_pid) {
        dead = kill(g_client_pid, 0) != 0 && errno == ESRCH;
        std::ifstream status("/proc/" + std::to_string(g_client_pid) + "/stat");
        std::string line;
        if (std::getline(status, line)) {
            size_t end = line.rfind(')');
            if (end != std::string::npos && end + 2 < line.size() && line[end + 2] == 'Z') dead = true;
        }
    }
    if (dead) {
        // Single-owner transfer only after the client is gone. The agent cleans
        // otherwise leaked queues, then restores hooks on this Lua VM thread.
        remove_msg_queue(g_qid_send); remove_msg_queue(g_qid_recv);
        unlink(dlua_ipc_tmp_path(g_pid, 1).c_str());
        unlink(dlua_ipc_tmp_path(g_pid, 2).c_str());
        g_script_session = g_script_pending = g_script_sequence = false;
        stop_agent(); return false;
    }
    if (g_script_sequence && !g_script_pending && g_script_session &&
        time(NULL) >= g_script_idle_deadline) {
        script_error("script idle lease expired\n");
        agent_send(RESULT_MSG, "error");
        g_script_session = g_script_sequence = false;
        process_c_command(g_L); stop_agent(); return false;
    }
    if (g_script_pending && time(NULL) >= g_script_run_deadline) {
        g_script_pending = false;
        g_script_session = true;
        g_script_idle_deadline = time(NULL) + 15;
        process_c_command(g_L);
        script_error("run-control timed out waiting for a stop\n");
        agent_send(RESULT_MSG, "error");
    }
    return true;
}

int loop_recv(lua_State *L) {
    if (!check_client_lease()) return -1;
    char msg[QUEUED_MESSAGE_MSG_LEN] = {0};
    long msgtype = 0;

    while (1) {
        if (recv_msg(g_qid_recv, msgtype, msg) != 0) {
            return -1;
        }

        if (msgtype == 0) {
            break;
        } else {
            if (process_msg(L, msgtype, msg) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

int check_bp(lua_State *L) {
    if (g_script_pending && L != g_script_run_thread) return 0;
    lua_Debug entry;
    memset(&entry, 0, sizeof(entry));
    if (lua_getstack(L, 0, &entry) <= 0) {
        return 0;
    }
    int status = lua_getinfo(L, "Sln", &entry);
    if (status <= 0) {
        return 0;
    }
    std::string curfile = entry.short_src;
    int curline = entry.currentline;

    int bindex = -1;

    for (int i = 0; i < (int) g_blist.size(); ++i) {
        if (g_blist[i].en && match_src(g_blist[i].file, curfile) && g_blist[i].line == curline) {
            bool hit = false;
            if (g_blist[i].iffunc == "@expression") {
                int top = lua_gettop(L);
                if (eval_in_frame(L, 0, g_blist[i].ifstr) != 0) {
                    script_error(lua_tostring(L, -1)); hit = true;
                } else hit = lua_toboolean(L, -1);
                lua_settop(L, top);
            } else if (g_blist[i].iffunc != "") {
                int oldn = lua_gettop(L);

                bool ini_ok = true;
                lua_getglobal(L, g_blist[i].iffunc.c_str());
                if (lua_isfunction(L, -1)) {
                    for (int j = 0; j < g_blist[i].iffuncparam.size(); ++j) {
                        if (!find_and_push_val(L, g_blist[i].iffuncparam[j], 0)) {
                            ini_ok = false;
                            break;
                        }
                    }
                } else {
                    ini_ok = false;
                }

                if (ini_ok) {
                    if (lua_pcall(L, g_blist[i].iffuncparam.size(), 1, 0) != LUA_OK)
                        g_script_error = true;

                    int newn = lua_gettop(L);
                    if (newn > oldn) {
                        if (lua_isstring(L, -1)) {
                            std::string ret = lua_tostring(L, -1);
                            agent_send(SHOW_MSG,
                                     (std::string("breakpoint if val return str ") + ret).c_str());
                            hit = true;
                        } else if (lua_isboolean(L, -1)) {
                            int ret = lua_toboolean(L, -1);
                            DLOG("b if return %s %d", g_blist[i].ifstr.c_str(), ret);
                            if (ret) {
                                hit = true;
                            }
                        } else {
                            int tp = lua_type(L, -1);
                            const char *tyname = lua_typename(L, tp);
                            agent_send(SHOW_MSG,
                                     (std::string("breakpoint if val type is ") + tyname).c_str());
                            hit = true;
                        }
                    } else {
                        agent_send(SHOW_MSG, "breakpoint if val no return");
                        hit = true;
                    }
                }
                lua_settop(L, oldn);
            } else {
                hit = true;
            }

            if (hit) {
                g_blist[i].hit++;
                bindex = i;
                g_step = 1;
                g_step_next = 0;
                g_step_next_in = 0;
                g_step_next_out = 0;
                g_until_active = 0;
            }
            break;
        }
    }

    std::string curfunc = entry.name ? entry.name : "?";
    int curlevel = lastlevel(L);

    std::string what = entry.what;
    if (what == "C") {
        return 0;
    }

    // until: stop at/after target line in file, or when leaving the frame.
    if (g_until_active && g_step == 0) {
        bool until_hit = false;
        if (curlevel < g_until_level) {
            until_hit = true;
        } else if (match_src(g_until_file, curfile) && curline >= g_until_line) {
            until_hit = true;
        }
        if (until_hit) {
            g_until_active = 0;
            g_step = 1;
            g_step_next = 0;
            g_step_next_in = 0;
            g_step_next_out = 0;
            char ubuf[128] = {0};
            snprintf(ubuf, sizeof(ubuf) - 1, "until hit at %s:%d\n", curfile.c_str(), curline);
            agent_send(SHOW_MSG, ubuf);
            update_hook_mask(L);
        }
    }

    if (bindex != -1) {
        std::string ret;
        char buff[128] = {0};
        snprintf(buff, sizeof(buff) - 1, "Breakpoint %d, %s at %s:%d\n", g_blist[bindex].no, curfunc.c_str(),
                 g_blist[bindex].file.c_str(), g_blist[bindex].line);
        ret = buff;
        agent_send(SHOW_MSG, ret.c_str());

        if (g_blist[bindex].temporary) {
            int delno = g_blist[bindex].no;
            for (auto it = g_blist.begin(); it != g_blist.end(); ++it) {
                if (it->no == delno) {
                    g_blist.erase(it);
                    break;
                }
            }
            update_hook_mask(L);
        }
    }

    if (g_step == 1) {
        bool need_stop = false;

        if (g_step_next == 0 && g_step_next_in == 0 && g_step_next_out == 0) {
            need_stop = true;
        } else if (g_step_next != 0) {
            if (curlevel > g_step_last_level || (curfile == g_step_last_file && curline == g_step_last_line)) {
            } else {
                need_stop = true;
            }
        } else if (g_step_next_in != 0) {
            if (curfile == g_step_last_file && curline == g_step_last_line) {
            } else {
                need_stop = true;
            }
        } else if (g_step_next_out != 0) {
            if (curlevel >= g_step_last_level) {
            } else {
                need_stop = true;
            }
        }

        if (need_stop) {
            g_step_debug_level = 0;

            if (curfunc != g_step_last_func) {
                // usage () at main.cpp:15
                std::string ret;
                char buff[128] = {0};
                snprintf(buff, sizeof(buff) - 1, "%s at %s:%d\n", curfunc.c_str(), curfile.c_str(), curline);
                ret = buff;
                agent_send(SHOW_MSG, ret.c_str());
            }

            // 968     in lapi.c
            std::string ret;
            char buff[128] = {0};
            std::string code = get_file_code(curfile, curline);
            snprintf(buff, sizeof(buff) - 1, "%d %s\n", curline, code.c_str());
            ret = buff;
            agent_send(SHOW_MSG, ret.c_str());

            g_step_last_file = curfile;
            g_step_last_line = curline;
            g_step_last_func = curfunc;
            g_step_last_level = curlevel;

            g_step_next = 0;
            g_step_next_in = 0;
            g_step_next_out = 0;
            if (g_script_pending) {
                g_script_pending = false;
                g_script_session = true;
                g_script_idle_deadline = time(NULL) + 15;
                agent_send(RESULT_MSG, g_script_error ? "error" : "ok");
            }
            agent_send(INPUT_MSG, "");

            g_inside_stop = true;
            while (1) {
                if (loop_recv(L) != 0) {
                    DERR("loop_recv fail");
                    stop_agent();
                    fini_agent(); g_opening = RUNNING_STATE_STOP;
                    g_inside_stop = false;
                    return -1;
                }
                if (g_step == 0 || g_step_next != 0 || g_step_next_in != 0 || g_step_next_out != 0 ||
                    g_opening != RUNNING_STATE_RUNNING) {
                    break;
                }
                usleep(100);
            }
            g_inside_stop = false;
        }
    }

    return 0;
}

void hook_handler(lua_State *L, lua_Debug *par) {
    if (par->event != LUA_HOOKLINE && par->event != LUA_HOOKCOUNT) {
        DERR("diff event %d", par->event);
        return;
    }

    if (g_opening == RUNNING_STATE_BEGIN) {
        if (ini_agent() != 0) {
            return;
        }
        g_opening = RUNNING_STATE_RUNNING;
        update_hook_mask(L);
        return;
    } else if (g_opening == RUNNING_STATE_END) {
        if (fini_agent() != 0) {
            return;
        }
        g_opening = RUNNING_STATE_STOP;
        // fini_agent restores the hook only on g_L. lua_newthread copies the
        // hook to later coroutines; disarm leftovers on this thread.
        return;
    } else if (g_opening == RUNNING_STATE_STOP) {
        if (L != g_L) {
            lua_sethook(L, NULL, 0, 0);
        } else {
            DERR("hook_handler fail");
        }
        return;
    }

    if (!tracked_threads.count(L)) {
        lua_pushthread(L); remember_thread(L, -1); lua_pop(L, 1);
    }

    // Drain commands before BP checks so newly installed BPs cannot race past this line.
    if (loop_recv(L) != 0) {
        if (g_opening != RUNNING_STATE_END) DERR("loop_recv fail");
        stop_agent(); fini_agent(); g_opening = RUNNING_STATE_STOP;
        return;
    }

    // Keep one Lua stack snapshot stable across a sequence of scripted
    // commands. The client releases it explicitly; abandoned clients expire.
    while (g_script_session && g_opening == RUNNING_STATE_RUNNING) {
        if (loop_recv(L) != 0) {
            g_script_session = false;
            stop_agent();
            break;
        }
        usleep(1000);
    }
    if (g_opening != RUNNING_STATE_RUNNING) {
        if (g_opening == RUNNING_STATE_END) { fini_agent(); g_opening = RUNNING_STATE_STOP; }
        return;
    }

    if (g_script_skip_hook) { g_script_skip_hook = false; return; }

    // Fast path: free-running with no step/until and no enabled breakpoints.
    if (g_step == 0 && g_until_active == 0 && !has_enabled_breakpoint()) {
        return;
    }

    // If a command just enabled stepping/BPs during a count hook, switch to line hooks.
    if (need_line_hook()) {
        update_hook_mask(L);
    }

    if (check_bp(L) != 0) {
        DERR("check_bp fail");
        stop_agent();
        return;
    }
}

extern "C" int start_agent(lua_State *L, int pid) {

    if (g_opening != RUNNING_STATE_STOP || L == NULL || pid <= 0) {
        return -1;
    }
    g_opening = RUNNING_STATE_BEGIN;

    g_pid = pid;
    g_L = L;

    g_old_hook = lua_gethook(L);
    g_old_hook_count = lua_gethookcount(L);
    g_old_hook_mask = lua_gethookmask(L);

    // Start with count hook so ini_agent runs without assuming BPs; update_hook_mask
    // refines the mask after attach / command changes.
    lua_sethook(L, hook_handler, LUA_MASKCOUNT, 1);

    return 0;
}
