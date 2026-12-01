// Included by agent.cpp after agent globals and Lua headers.
// Public Lua API only: bounded, metamethod-free traversal of reachable objects.
struct ThreadHookRecord {
    lua_Hook hook;
    int mask, count, reference;
};
static std::map<lua_State *, ThreadHookRecord> tracked_threads;
static const void *active_registry = NULL;
static char hook_guard_key;
static int hook_anchor_ref = LUA_NOREF;
static const void *hook_anchor_id = NULL;
static bool thread_scan_complete = true;

static int state_closing(lua_State *L) {
    if (active_registry == lua_topointer(L, LUA_REGISTRYINDEX)) {
        tracked_threads.clear(); // Lua owns/freeing all registry references now
        active_registry = NULL;
        hook_anchor_ref = LUA_NOREF; hook_anchor_id = NULL;
        g_opening = RUNNING_STATE_STOP;
        g_L = NULL;
        g_client_pid = 0;
        g_script_sequence = g_script_session = g_script_pending = false;
    }
    return 0;
}
static void install_state_guard(lua_State *L) {
    active_registry = lua_topointer(L, LUA_REGISTRYINDEX);
    lua_newtable(L); hook_anchor_id = lua_topointer(L, -1);
    hook_anchor_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_newuserdata(L, 1);
    lua_newtable(L);
    lua_pushcfunction(L, state_closing); lua_setfield(L, -2, "__gc");
    lua_setmetatable(L, -2);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &hook_guard_key);
}
static void remember_thread(lua_State *L, int index) {
    index = lua_absindex(L, index);
    lua_State *thread = lua_tothread(L, index);
    if (!thread || tracked_threads.count(thread)) return;
    ThreadHookRecord record;
    record.hook = lua_gethook(thread);
    record.mask = lua_gethookmask(thread);
    record.count = lua_gethookcount(thread);
    if (record.hook == hook_handler) {
        record.hook = g_old_hook; record.mask = g_old_hook_mask; record.count = g_old_hook_count;
    }
    // Never add keys to the registry while lua_next is traversing it.
    // Pin in a private anchor table, which the scanner deliberately skips.
    lua_rawgeti(L, LUA_REGISTRYINDEX, hook_anchor_ref);
    lua_pushvalue(L, index);
    record.reference = luaL_ref(L, -2);
    lua_pop(L, 1);
    tracked_threads[thread] = record;
}
struct ThreadScanner {
    std::set<const void *> seen;
    int budget = 20000;
    void value(lua_State *L, int index, int depth) {
        if (budget-- <= 0 || depth > 48 || !lua_checkstack(L, 12)) {
            thread_scan_complete = false; return;
        }
        index = lua_absindex(L, index);
        int type = lua_type(L, index);
        if (type != LUA_TTABLE && type != LUA_TFUNCTION && type != LUA_TTHREAD && type != LUA_TUSERDATA) return;
        const void *id = lua_topointer(L, index);
        if (id == hook_anchor_id) return;
        if (seen.count(id)) return;
        seen.insert(id);
        if (type == LUA_TTABLE) {
            lua_pushnil(L);
            while (lua_next(L, index)) {
                value(L, -2, depth + 1); value(L, -1, depth + 1);
                lua_pop(L, 1);
                if (budget <= 0) { thread_scan_complete = false; lua_pop(L, 1); break; }
            }
        } else if (type == LUA_TFUNCTION) {
            for (int i = 1; budget > 0 && lua_getupvalue(L, index, i); ++i) {
                value(L, -1, depth + 1); lua_pop(L, 1);
            }
        } else if (type == LUA_TUSERDATA) {
#if LUA_VERSION_NUM >= 504
            for (int i = 1; budget > 0; ++i) {
                int tp = lua_getiuservalue(L, index, i);
                if (tp != LUA_TNONE) value(L, -1, depth + 1);
                lua_pop(L, 1); if (tp == LUA_TNONE) break;
            }
#else
            lua_getuservalue(L, index); value(L, -1, depth + 1); lua_pop(L, 1);
#endif
        } else {
            remember_thread(L, index);
            lua_State *T = lua_tothread(L, index);
            if (!lua_checkstack(T, 12)) { thread_scan_complete = false; return; }
            int top = lua_gettop(T);
            for (int i = 1; i <= top && budget > 0; ++i) value(T, i, depth + 1);
            lua_Debug ar;
            for (int level = 0; budget > 0 && lua_getstack(T, level, &ar); ++level) {
                if (lua_getinfo(T, "f", &ar)) { value(T, -1, depth + 1); lua_pop(T, 1); }
                for (int i = 1; budget > 0 && lua_getlocal(T, &ar, i); ++i) {
                    value(T, -1, depth + 1); lua_pop(T, 1);
                }
            }
            assert(lua_gettop(T) == top);
        }
        if (lua_getmetatable(L, index)) { value(L, -1, depth + 1); lua_pop(L, 1); }
    }
};
static void scan_threads(lua_State *L, bool install) {
    synchronized_mask = synchronized_count = -1;
    thread_scan_complete = true;
    ThreadScanner scanner;
    int top = lua_gettop(L);
    lua_pushthread(L); scanner.value(L, -1, 0); lua_pop(L, 1);
    std::vector<int> references;
    for (const auto &entry : tracked_threads) references.push_back(entry.second.reference);
    lua_rawgeti(L, LUA_REGISTRYINDEX, hook_anchor_ref);
    int anchor = lua_gettop(L);
    for (int ref : references) {
        lua_rawgeti(L, anchor, ref); scanner.value(L, -1, 0); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    lua_pushvalue(L, LUA_REGISTRYINDEX); scanner.value(L, -1, 0); lua_pop(L, 1);
    assert(lua_gettop(L) == top);
    if (install) for (const auto &entry : tracked_threads)
        lua_sethook(entry.first, hook_handler, LUA_MASKCOUNT, 1);
    if (scanner.budget <= 0) thread_scan_complete = false;
    if (!thread_scan_complete) agent_send(SHOW_MSG, "warning: coroutine scan reached its safety limit\n");
}
static void restore_threads(lua_State *L) {
    scan_threads(L, false); // find dormant threads created after attach too
    for (const auto &entry : tracked_threads) {
        lua_State *T = entry.first;
        const ThreadHookRecord &r = entry.second;
        if (lua_gethook(T) == hook_handler) lua_sethook(T, r.hook, r.mask, r.count);
    }
    // Disable the guard before dropping its registry root.
    lua_rawgetp(L, LUA_REGISTRYINDEX, &hook_guard_key);
    if (lua_getmetatable(L, -1)) {
        lua_pushnil(L); lua_setfield(L, -2, "__gc"); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    lua_pushnil(L); lua_rawsetp(L, LUA_REGISTRYINDEX, &hook_guard_key);
    luaL_unref(L, LUA_REGISTRYINDEX, hook_anchor_ref);
    hook_anchor_ref = LUA_NOREF; hook_anchor_id = NULL;
    tracked_threads.clear(); active_registry = NULL;
}
