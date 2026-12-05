CXX := g++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -MMD -MP
TARGET := os_project2
SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(SOURCES))

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CXX) $(CXXFLAGS) $^ -o $@

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build:
	mkdir -p build

TEST_PROTOCOL := build/test_protocol

$(TEST_PROTOCOL): tests/test_protocol.cpp build/protocol.o | build
	$(CXX) $(CXXFLAGS) tests/test_protocol.cpp build/protocol.o -o $@

TEST_NUMERIC := build/test_numeric

$(TEST_NUMERIC): tests/test_numeric.cpp build/numeric.o | build
	$(CXX) $(CXXFLAGS) tests/test_numeric.cpp build/numeric.o -o $@

# Every test runs under `timeout` so a hang is reported as a failure.
test: all $(TEST_PROTOCOL) $(TEST_NUMERIC)
	timeout 60 ./$(TEST_PROTOCOL)
	timeout 60 ./$(TEST_NUMERIC)
	@# TODO (later steps): stage unit tests + end-to-end test against a Python reference

clean:
	rm -rf build $(TARGET)

# Automatically rebuild files when their included headers change.
-include $(OBJECTS:.o=.d)
