CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra

all: build/tbd build/tb

build/tbd: src/daemon.cpp src/engine.cpp src/tui.cpp src/model.cpp src/*.h include/tb_plugin.h | build
	$(CXX) $(CXXFLAGS) src/daemon.cpp src/engine.cpp src/tui.cpp src/model.cpp -o $@ -ljack -lsndfile -ldl -pthread

build/tb: src/tb.cpp | build
	$(CXX) $(CXXFLAGS) $< -o $@

build/gensamples: tools/gensamples.cpp | build
	$(CXX) $(CXXFLAGS) $< -o $@ -lsndfile

# Synthesizes a basic drum kit into samples/
samples: build/gensamples
	build/gensamples samples

# Unit tests of the engine's parsers and MIDI output; `make test` runs everything on a private copy of the tree
build/unit: tests/unit.cpp src/engine.cpp src/model.cpp src/*.h include/tb_plugin.h | build
	$(CXX) $(CXXFLAGS) tests/unit.cpp src/engine.cpp src/model.cpp -o $@ -lsndfile -ldl -pthread

test:
	tests/run.sh

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all samples clean test
