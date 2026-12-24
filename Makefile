CC ?= gcc
CFLAGS ?= -O2 -ffp-contract=off -Wall -Wextra
ZIG ?= python -m ziglang
WASM_FLAGS = -target wasm32-freestanding -O2 -nostdlib -ffp-contract=off -Wl,--no-entry -Wl,--export-memory

native: build/olap_native

build/olap_native: src/olap.c
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ $<

wasm: build/olap.wasm

build/olap.wasm: src/olap.c
	mkdir -p build
	$(ZIG) cc $(WASM_FLAGS) -o $@ $<

test-native: native
	./build/olap_native --tiles 4096 --scan-gt

test-wasm: wasm
	node web/test_wasm.mjs 4096 15

clean:
	rm -rf build web/olap.wasm

.PHONY: native wasm test-native test-wasm clean
