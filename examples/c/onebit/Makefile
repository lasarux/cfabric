CFABRIC ?= ../../../cfabric
CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra
SRC      = main.c cpu.c video.c

all: onebit

onebit: $(SRC) onebit.h carts/pattern.h
	$(CFABRIC) -o $@ $(SRC) --jobs 8

onebit-cc: $(SRC) onebit.h carts/pattern.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

carts/pattern.h: carts/pattern.asm asm.py
	python3 asm.py carts/pattern.asm -o $@ -n pattern_cart

run: onebit
	./onebit --frames 120 --fps 30

clean:
	rm -f onebit onebit-cc carts/pattern.h

.PHONY: all run clean
