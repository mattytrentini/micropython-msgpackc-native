# Build against MicroPython v1.29.0 source with GCC, pyelftools and mpy-cross:
#   make MPY_DIR=/path/to/micropython-1.29.0
#   make test MPY_DIR=/path/to/micropython-1.29.0 MICROPYTHON=/path/to/micropython
# Import msgpackc.mpy from the filesystem of an unmodified Unix x64 build.
.DEFAULT_GOAL := all

MPY_DIR ?= ../micropython
MICROPYTHON ?= micropython
ARCH := x64
MOD := msgpackc
SRC := msgpackc.c native_runtime.c incremental.c msgpackc_aio.py

include $(MPY_DIR)/py/dynruntime.mk

$(SRC_O): native_runtime.h

.PHONY: test test-upstream
test: $(MOD).mpy
	# Exercise map32 on a heap large enough for both the input and output maps.
	MICROPYPATH="$(CURDIR):.frozen" "$(MICROPYTHON)" -X heapsize=16M tests/test_codec.py

# MSGPACKC_UPSTREAM is the v1.0.0 checkout with test submodules initialized.
test-upstream: $(MOD).mpy
	@test -n "$(MSGPACKC_UPSTREAM)" || { echo 'Set MSGPACKC_UPSTREAM to the upstream v1.0.0 checkout'; exit 1; }
	MICROPYPATH="$(CURDIR):.frozen" MICROPY_MICROPYTHON="$(abspath $(shell command -v $(MICROPYTHON)))" \
	    $(PYTHON) "$(MPY_DIR)/tests/run-tests.py" --keep-path --heapsize 32M \
	    --result-dir "$(BUILD)/upstream-results" "$(MSGPACKC_UPSTREAM)"/tests/mp/msgpackc_*.py
	MICROPYPATH="$(CURDIR):.frozen" "$(MICROPYTHON)" "$(MSGPACKC_UPSTREAM)/tests/conformance/conformance.py" \
	    "$(MSGPACKC_UPSTREAM)/third_party/msgpack-test-suite/dist/msgpack-test-suite.json" > "$(BUILD)/conformance.log" || { cat "$(BUILD)/conformance.log"; exit 1; }
	cat "$(BUILD)/conformance.log"
	grep -qx 'RESULT: OK 318 checks' "$(BUILD)/conformance.log"
	MICROPYPATH="$(MSGPACKC_UPSTREAM)/third_party/micropython-msgpack:$(CURDIR):.frozen" \
	    "$(MICROPYTHON)" "$(MSGPACKC_UPSTREAM)/tests/diff/diff_umsgpack.py" quick > "$(BUILD)/differential.log" || { cat "$(BUILD)/differential.log"; exit 1; }
	cat "$(BUILD)/differential.log"
	grep -q '^RESULT: OK ' "$(BUILD)/differential.log"
