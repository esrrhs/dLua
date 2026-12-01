#! /bin/sh
set -e

# Optional overrides for non-default Lua installs, e.g.:
#   LUA_INC=/usr/local/include LUA_LIB="-L/usr/local/lib -llua" ./build.sh
LUA_INC="${LUA_INC:-}"
LUA_LIB="${LUA_LIB:--llua}"

CXX="${CXX:-g++}"
CPPFLAGS="${CPPFLAGS:-}"
CXXFLAGS="${CXXFLAGS:--g3}"
LDFLAGS="${LDFLAGS:-}"
READLINE_LIB="${READLINE_LIB:--lreadline}"

INCFLAGS=""
if [ -n "$LUA_INC" ]; then
  INCFLAGS="-I${LUA_INC}"
fi

${CXX} ${CPPFLAGS} ${CXXFLAGS} -o dlua main.cpp -std=c++11 ${READLINE_LIB} ${LDFLAGS}

${CXX} ${CPPFLAGS} ${CXXFLAGS} -shared -o dluaagent.so agent.cpp -fPIC -std=c++11 ${INCFLAGS} ${LDFLAGS}

${CXX} ${CPPFLAGS} ${CXXFLAGS} -o test_unit test_unit.cpp agent.cpp -std=c++11 ${INCFLAGS} ${LUA_LIB} -ldl ${READLINE_LIB} ${LDFLAGS}

${CXX} ${CPPFLAGS} ${CXXFLAGS} -o test_scenarios test_scenarios.cpp agent.cpp -std=c++11 ${INCFLAGS} ${LUA_LIB} -ldl ${READLINE_LIB} -lpthread ${LDFLAGS}
