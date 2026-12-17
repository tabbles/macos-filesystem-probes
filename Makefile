CFLAGS ?= -O2 -g
WARN := -std=c11 -Wall -Wextra -Wshadow -Wconversion -Werror

# Portable parsers and models: runs on Linux and macOS.
test: build/model_test
	build/model_test

build/model_test: tests/model_test.c src/model.c src/model.h | build
	$(CC) $(WARN) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ tests/model_test.c src/model.c

build:
	mkdir -p build

.PHONY: test

# The native probe: macOS only.
native: build/probe
build/probe: $(wildcard src/*.c) src/model.h src/probe.h | build
	xcrun clang -std=gnu11 -Wall -Wextra -Wshadow -Werror -O2 -g -o $@ $(wildcard src/*.c) -framework CoreServices

.PHONY: native
