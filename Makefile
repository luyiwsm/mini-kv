CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra
DEBUG_FLAGS = -g -fsanitize=address,undefined
RELEASE_FLAGS = -O2

SERVER_HEADERS = unique_fd.hpp protocol.hpp lru_cache.hpp
UNIT_TESTS = test_unique_fd test_protocol test_lru_cache

all: kv_server $(UNIT_TESTS)

.PHONY: all release test bench clean

kv_server: kv_server.cpp $(SERVER_HEADERS) Makefile
	$(CXX) $(CXXFLAGS) $(DEBUG_FLAGS) $< -o $@

kv_server_release: kv_server.cpp $(SERVER_HEADERS) Makefile
	$(CXX) $(CXXFLAGS) $(RELEASE_FLAGS) $< -o $@

test_unique_fd: test_unique_fd.cpp unique_fd.hpp Makefile
	$(CXX) $(CXXFLAGS) $(DEBUG_FLAGS) $< -o $@

test_protocol: test_protocol.cpp protocol.hpp Makefile
	$(CXX) $(CXXFLAGS) $(DEBUG_FLAGS) $< -o $@

test_lru_cache: test_lru_cache.cpp lru_cache.hpp Makefile
	$(CXX) $(CXXFLAGS) $(DEBUG_FLAGS) $< -o $@

release: kv_server_release

test: all
	./test_unique_fd
	./test_protocol
	./test_lru_cache
	python3 test_e2e.py
	python3 test_chaos.py

bench: release
	python3 bench_kv.py

clean:
	$(RM) -- kv_server kv_server_release $(UNIT_TESTS) epoll_echo
