# Build against a MicroPython v1.29.0 source tree with GCC and pyelftools:
#   make MPY_DIR=/path/to/micropython-1.29.0
#   make test MPY_DIR=/path/to/micropython-1.29.0 MICROPYTHON=/path/to/micropython
# Import msgpackc.mpy from the filesystem of an unmodified Unix x64 build.
.DEFAULT_GOAL := all

MPY_DIR ?= ../micropython
MICROPYTHON ?= micropython
ARCH := x64
MOD := msgpackc
SRC := msgpackc.c

include $(MPY_DIR)/py/dynruntime.mk

.PHONY: test
test: $(MOD).mpy
	# Exercise map32 on a heap large enough for both the input and output maps.
	MICROPYPATH="$(CURDIR)" "$(MICROPYTHON)" -X heapsize=16M tests/test_codec.py
