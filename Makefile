# Native (host) build of the Juno chorus, for testing on the development
# machine. The build that ships to the MOD device is ./build-mod.sh - it
# cross-compiles with the LoopPad rootfs toolchain and packages a tarball.
#
#   make            native bundle in juno_chorus.lv2/
#   make test       build native and run the offline DSP checks
#   make verify     load the native bundle with lilv and check it
#   make install    copy the bundle to ~/.lv2
#   make images     regenerate the modgui screenshot and thumbnail
#   make clean

CXX = g++
CC = gcc
CXXFLAGS = -Wall -Wextra -std=c++11 -fPIC -DPIC -O3 -ffast-math -fvisibility=hidden
LDFLAGS = -shared -Wl,-z,nodelete -Wl,--no-undefined

BUNDLE = juno_chorus.lv2
PLUGIN = juno_chorus.so
SRC = juno_chorus.cpp
OBJ = juno_chorus.o

# Everything that goes in the bundle. modgui/ is a directory, so it is handled
# separately below - the .ttl files are the only flat ones.
TTL = manifest.ttl juno_chorus.ttl modgui.ttl

TEST_BIN = build-test/test-dsp

all: $(BUNDLE)

$(BUNDLE): $(PLUGIN) $(TTL) modgui
	mkdir -p $(BUNDLE)
	cp $(PLUGIN) $(TTL) $(BUNDLE)
	cp -r modgui $(BUNDLE)/

$(PLUGIN): $(OBJ)
	$(CXX) $(LDFLAGS) -o $@ $^ -lm

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# --- offline DSP checks ----------------------------------------------------
# dlopens the native .so and drives the real LV2 entry points. See the header
# comment in tools/test-dsp.c for what each check is guarding against.
test: $(TEST_BIN) $(PLUGIN)
	@./$(TEST_BIN) ./$(PLUGIN)

$(TEST_BIN): tools/test-dsp.c
	@mkdir -p build-test
	$(CC) -Wall -Wextra -O2 -o $@ $< -ldl -lm

# --- modgui artwork --------------------------------------------------------
images:
	python3 tools/make-modgui-images.py

# --- lilv verification of the native bundle --------------------------------
# build-mod.sh runs the same check against the cross-built bundle.
verify: $(BUNDLE)
	python3 tools/verify-bundle.py $(BUNDLE)

install: $(BUNDLE)
	mkdir -p $(HOME)/.lv2
	cp -r $(BUNDLE) $(HOME)/.lv2/

clean:
	rm -f $(OBJ) $(PLUGIN)
	rm -rf $(BUNDLE) build-test

.PHONY: all test images verify install clean
