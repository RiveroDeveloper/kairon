CXX ?= g++
CXXFLAGS ?= -O2
BUILD ?= build
WARN = -Wall -Wextra -Wpedantic -Wshadow
SANITIZE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all

.PHONY: all demo test sanitize clean

all: $(BUILD)/demo

$(BUILD)/%.o: %.cpp cowfs.hpp cowfs_metadata.hpp
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(WARN) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/san/%.o: %.cpp cowfs.hpp cowfs_metadata.hpp
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(WARN) $(SANITIZE) $(CPPFLAGS) -c $< -o $@

$(BUILD)/demo: $(BUILD)/main.o $(BUILD)/cowfs.o $(BUILD)/cowfs_metadata.o
	$(CXX) $^ -o $@

$(BUILD)/tests/run: $(BUILD)/tests/test_cowfs.o $(BUILD)/cowfs.o $(BUILD)/cowfs_metadata.o
	$(CXX) $^ -o $@

$(BUILD)/san/tests/run: $(BUILD)/san/tests/test_cowfs.o $(BUILD)/san/cowfs.o $(BUILD)/san/cowfs_metadata.o
	$(CXX) $(SANITIZE) $^ -o $@

demo: $(BUILD)/demo
	cd $(BUILD) && ./demo

# Cada prueba usa su propia carpeta, así que `make -j2 test sanitize` es seguro.
test: $(BUILD)/tests/run
	cd $(BUILD)/tests && ./run

sanitize: $(BUILD)/san/tests/run
	cd $(BUILD)/san/tests && ./run

clean:
	rm -rf $(BUILD)
