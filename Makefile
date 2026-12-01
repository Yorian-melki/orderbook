CXX      := clang++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror
SAN      := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all

.PHONY: all test test-asan bench bench5 clean
all: build/tests build/tests_asan build/benchmark

build:
	mkdir -p build

build/tests: src/tests.cpp src/*.hpp | build
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG $< -o $@

build/tests_asan: src/tests.cpp src/*.hpp | build
	$(CXX) $(CXXFLAGS) $(SAN) $< -o $@

build/benchmark: src/benchmark.cpp src/*.hpp | build
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG $< -o $@

test: build/tests
	./build/tests

test-asan: build/tests_asan
	./build/tests_asan

bench: build/benchmark
	./build/benchmark

# 5 separate runs of the benchmark, then median-of-medians and spread.
bench5: build/benchmark
	python3 scripts/bench5.py ./build/benchmark 5

clean:
	$(RM) build/tests build/tests_asan build/benchmark
