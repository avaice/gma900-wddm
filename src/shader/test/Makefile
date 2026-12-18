# Host-side tests for src/shader (gcc on any PC; not part of the driver build)
# If this folder is mounted noexec, run: make OUT=/tmp/test_shader
CC      ?= gcc
CFLAGS  ?= -std=c99 -Wall -Wextra -O1 -g
CPPFLAGS = -I.. -I../../third_party/mesa
OUT     ?= ./test_shader
SRCS     = test_shader.c ../ps_i915.c ../vs_interp.c ../shader_decode.c

all: test

$(OUT): $(SRCS) ../gma9_shader.h ../shader_internal.h ../d3d9_tokens.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $(OUT) $(SRCS) -lm

test: $(OUT)
	$(OUT)

dump: $(OUT)
	$(OUT) -d

clean:
	rm -f $(OUT)

.PHONY: all test dump clean
