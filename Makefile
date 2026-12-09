CC ?= cc
PREFIX ?= $(HOME)/.local

CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -pthread
CPPFLAGS += -Ivendor/tree-sitter-r -DRLS_WORKER_FILE='"$(abspath R/worker.R)"'
LDLIBS += -ltree-sitter -pthread

SRC := $(wildcard src/*.c)
OBJ := $(SRC:src/%.c=build/%.o) build/ts_parser.o build/ts_scanner.o

build/rls: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

build/%.o: src/%.c $(wildcard src/*.h) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

build/rworker.o: R/worker.R # (built in)

# the R grammar (vendored, generated code: no warnings)
build/ts_parser.o: vendor/tree-sitter-r/parser.c | build
	$(CC) -O2 -std=gnu11 -Ivendor/tree-sitter-r -w -c -o $@ $<
build/ts_scanner.o: vendor/tree-sitter-r/scanner.c | build
	$(CC) -O2 -std=gnu11 -Ivendor/tree-sitter-r -w -c -o $@ $<

build:
	mkdir -p build

# for clangd
compile_flags.txt:
	printf '%s\n' -std=gnu11 -Wall -Wextra -Ivendor/tree-sitter-r '-DRLS_WORKER_FILE="$(abspath R/worker.R)"' > $@

install: build/rls
	install -Dm755 build/rls $(PREFIX)/bin/rls
	install -Dm644 R/console.R $(PREFIX)/share/rls/console.R

test: build/rls
	python3 tests/run.py

clean:
	rm -rf build

.PHONY: install test clean compile_flags.txt
