# Quick local build (macOS / Linux). CI uses CMake (see CMakeLists.txt).
CXX      ?= clang++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -pthread
OPT      := -O3 -DNDEBUG
ASAN     := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
TSAN     := -O1 -g -fno-omit-frame-pointer -fsanitize=thread
HDRS     := $(wildcard src/*.hpp)
TESTS    := tests test_spsc test_itch
BINS     := $(TESTS) benchmark bench_spsc feed_handler udp_replay

.PHONY: all test test-asan test-tsan bench bench5 bench-all clean
all: $(addprefix build/,$(BINS))

build:
	mkdir -p build

build/%: src/%.cpp $(HDRS) | build
	$(CXX) $(CXXFLAGS) $(OPT) $< -o $@

build/asan_%: src/%.cpp $(HDRS) | build
	$(CXX) $(CXXFLAGS) $(ASAN) $< -o $@

build/tsan_%: src/%.cpp $(HDRS) | build
	$(CXX) $(CXXFLAGS) $(TSAN) $< -o $@

test: $(addprefix build/,$(TESTS))
	@for t in $(TESTS); do ./build/$$t || exit 1; done

test-asan: $(addprefix build/asan_,$(TESTS))
	@for t in $(TESTS); do ./build/asan_$$t || exit 1; done

test-tsan: build/tsan_test_spsc build/tsan_test_itch
	./build/tsan_test_spsc && ./build/tsan_test_itch

bench: build/benchmark
	./build/benchmark

# 5 separate runs of the order-book micro-benchmark, median-of-medians.
bench5: build/benchmark
	python3 scripts/bench5.py ./build/benchmark 5

# Everything behind the README numbers (writes results/latest_<date>.txt).
bench-all: all
	./scripts/bench_all.sh

clean:
	$(RM) -r build
