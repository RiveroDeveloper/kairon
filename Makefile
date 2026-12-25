CXX ?= g++
CXXFLAGS ?= -O2
BUILD ?= build
WARN = -Wall -Wextra -Wpedantic -Wshadow

.PHONY: all demo test clean

all: $(BUILD)/demo

$(BUILD)/%.o: %.cpp cowfs.hpp cowfs_metadata.hpp
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(WARN) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/demo: $(BUILD)/main.o $(BUILD)/cowfs.o $(BUILD)/cowfs_metadata.o
	$(CXX) $^ -o $@

$(BUILD)/tests/run: $(BUILD)/tests/test_cowfs.o $(BUILD)/cowfs.o $(BUILD)/cowfs_metadata.o
	$(CXX) $^ -o $@

demo: $(BUILD)/demo
	cd $(BUILD) && ./demo

test: $(BUILD)/tests/run
	cd $(BUILD)/tests && ./run

clean:
	rm -rf $(BUILD)
