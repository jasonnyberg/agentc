SHELL:=bash
.SHELLFLAGS:=-eu -o pipefail -c
.ONESHELL:=true
.DELETE_ON_ERROR:=true

all: compile

build:; mkdir -p build
cmake: build; cd build && cmake ..
compile: cmake; make -C build
clean:; [ -d build ] && make -C build clean || true
distclean: ; rm -rf build

# Pi integration
pi_install:
	@echo "Installing/Updating Pi Package..."
	pi install $(PWD)/pi_integration

# Test targets
test: compile; cd build && ctest --output-on-failure

# Component specific tests
test_listree: compile; ./build/listree/listree_tests
test_edict: compile; ./build/edict/edict_tests
test_cartographer: compile; ./build/cartographer/cartographer_tests
test_kanren: compile; ./build/kanren/kanren_tests

# Run REPL (M10 fix: was referencing non-existent build/interpreter/j3interpreter;
# the actual REPL binary is produced by the edict/ subdirectory target)
repl: compile; ./build/edict/edict

# Utilities
debug: compile; cp build/edict/edict_tests ./a.out
test_debug: debug; ./a.out

.PHONY: all build cmake compile clean distclean test test_listree test_edict test_cartographer test_kanren repl debug test_debug
