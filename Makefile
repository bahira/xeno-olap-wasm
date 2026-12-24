CC ?= gcc
CFLAGS ?= -O3 -ffp-contract=off -Wall -Wextra
ZIG ?= python -m ziglang
WASM_FLAGS = -target wasm32-freestanding -O3 -msimd128 -nostdlib -ffp-contract=off -Wl,--no-entry -Wl,--export-memory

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

test-format: native
	python3 tools/make_csv.py build/demo.csv --rows 10000 --cols 8
	./build/olap_native pack build/demo.csv build/demo.xolap
	./build/olap_native query build/demo.xolap --thr 15 --col 3

test-wasm: wasm
	node web/test_wasm.mjs 4096 15

bench: native
	python tools/bench_duckdb.py --rows 200000

clean:
	rm -rf build web/olap.wasm

.PHONY: native wasm test-native test-format test-wasm bench clean
