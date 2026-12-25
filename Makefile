CXX ?= g++
CXXFLAGS ?= -O2
BUILD ?= build
WARN = -Wall -Wextra -Wpedantic -Wshadow
SANITIZE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all

# Interfaz de terminal: FTXUI (MIT), 0,7 MB, solo dentro de $(BUILD)
FTXUI_VERSION = 7.0.3
FTXUI_SHA256 = 44fd622d2428f4dac56817e4e652b3d1ca263ede3bc02fa6d328f0ece9155bae
FTXUI_URL = https://github.com/ArthurSonzogni/FTXUI/releases/download/v$(FTXUI_VERSION)/ftxui-$(FTXUI_VERSION)-Linux.tar.gz
FTXUI = $(BUILD)/ftxui-$(FTXUI_VERSION)-Linux
FTXUI_LIBS = -L$(FTXUI)/lib -lftxui-component -lftxui-dom -lftxui-screen -pthread
DISK ?= kairon.img

.PHONY: all run demo test test-ui sanitize clean

all: $(BUILD)/kairon $(BUILD)/demo

run: $(BUILD)/kairon
	@$(BUILD)/kairon $(DISK)

$(BUILD)/%.o: %.cpp cowfs.hpp cowfs_metadata.hpp
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(WARN) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/san/%.o: %.cpp cowfs.hpp cowfs_metadata.hpp
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(WARN) $(SANITIZE) $(CPPFLAGS) -c $< -o $@

$(FTXUI)/include/ftxui/ftxui.hpp:
	@mkdir -p $(BUILD)
	curl -fsSL -o $(BUILD)/ftxui.tar.gz $(FTXUI_URL)
	echo "$(FTXUI_SHA256)  $(BUILD)/ftxui.tar.gz" | sha256sum -c -
	tar xzmf $(BUILD)/ftxui.tar.gz -C $(BUILD)

$(BUILD)/tui.o $(BUILD)/san/tui.o: CPPFLAGS = -isystem $(FTXUI)/include
$(BUILD)/tui.o $(BUILD)/san/tui.o: | $(FTXUI)/include/ftxui/ftxui.hpp

$(BUILD)/kairon: $(BUILD)/tui.o $(BUILD)/cowfs.o
	$(CXX) $^ $(FTXUI_LIBS) -o $@

$(BUILD)/san/kairon: $(BUILD)/san/tui.o $(BUILD)/san/cowfs.o
	$(CXX) $(SANITIZE) $^ $(FTXUI_LIBS) -o $@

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

# FTXUI viene ya compilada sin ASan: se omite la única comprobación que eso confunde.
test-ui: $(BUILD)/san/kairon
	ASAN_OPTIONS=detect_container_overflow=0 python3 tests/test_tui.py $(BUILD)/san/kairon $(SEEDS)

sanitize: $(BUILD)/san/tests/run
	cd $(BUILD)/san/tests && ./run

clean:
	rm -rf $(BUILD)
