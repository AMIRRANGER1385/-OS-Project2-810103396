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

LIB_OBJECTS := $(filter-out build/main.o,$(OBJECTS))
TESTS := build/test_protocol build/test_numeric build/test_cli build/test_stages

# build/test_<name> is built from tests/test_<name>.cpp + every module except main.o
build/test_%: tests/test_%.cpp $(LIB_OBJECTS) | build
	$(CXX) $(CXXFLAGS) $< $(LIB_OBJECTS) -o $@

# Every test runs under `timeout` so a hang is reported as a failure.
test: all $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; timeout 120 ./$$t; done
	@echo "== tests/e2e.py"; python3 tests/e2e.py

clean:
	rm -rf build $(TARGET)

# Automatically rebuild files when their included headers change.
-include $(OBJECTS:.o=.d)
