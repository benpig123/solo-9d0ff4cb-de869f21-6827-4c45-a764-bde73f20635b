# Build the C++ water-hammer solver, HTTP server, CLI, tests and linkable
# libraries.  No third-party dependencies.
#
#   make            build server, cli, test binary and libraries
#   make test       build and run the native acceptance tests
#   make static     build a fully static server (used by the Docker image)
#   make clean      remove build artefacts

CXX      ?= g++
CXXSTD   ?= -std=c++17
WARN     ?= -Wall -Wextra -Wpedantic -Wno-unused-parameter
OPT      ?= -O2
CXXFLAGS ?= $(CXXSTD) $(OPT) $(WARN) -fPIC
LDFLAGS  ?=
LDLIBS   ?= -pthread

CORE_SRC   := waterhammer.cpp
CORE_OBJ   := waterhammer.o
SERVER_SRC := server.cpp
CLI_SRC    := cli.cpp
TEST_SRC   := test_core.cpp

SERVER_BIN := water-hammer-server
CLI_BIN    := water-hammer-cli
TEST_BIN   := test_core
LIB_A      := libwaterhammer.a
LIB_SO     := libwaterhammer.so

.PHONY: all test static clean linkcheck

all: $(SERVER_BIN) $(CLI_BIN) $(TEST_BIN) $(LIB_A) $(LIB_SO)

$(CORE_OBJ): $(CORE_SRC) waterhammer.h json.hpp
	$(CXX) $(CXXFLAGS) -c $(CORE_SRC) -o $@

$(SERVER_BIN): $(SERVER_SRC) $(CORE_OBJ) waterhammer.h json.hpp
	$(CXX) $(CXXFLAGS) $(SERVER_SRC) $(CORE_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

$(CLI_BIN): $(CLI_SRC) $(CORE_OBJ) waterhammer.h json.hpp
	$(CXX) $(CXXFLAGS) $(CLI_SRC) $(CORE_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

$(TEST_BIN): $(TEST_SRC) $(CORE_OBJ) waterhammer.h json.hpp
	$(CXX) $(CXXFLAGS) $(TEST_SRC) $(CORE_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

$(LIB_A): $(CORE_OBJ)
	ar rcs $@ $^

$(LIB_SO): $(CORE_OBJ)
	$(CXX) $(CXXFLAGS) -shared $(CORE_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

# Fully static server for slim/scratch runtime images.
static:
	$(MAKE) clean
	$(MAKE) $(SERVER_BIN) CXXFLAGS="$(CXXSTD) $(OPT) $(WARN) -fPIC -static" \
	                      LDFLAGS="-static"
	@file $(SERVER_BIN) || true

test: $(TEST_BIN)
	./$(TEST_BIN)

# Compile a C bench program against the shared C ABI and run it.
link_check: link_check.c $(LIB_SO)
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -I. link_check.c \
		-L. -lwaterhammer -Wl,-rpath,'$$ORIGIN' -o $@
	./$@

linkcheck: link_check

clean:
	rm -f $(CORE_OBJ) $(SERVER_BIN) $(CLI_BIN) $(TEST_BIN) $(LIB_A) $(LIB_SO)
