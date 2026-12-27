# SPDX-License-Identifier: GPL-2.0-or-later
# ic705-lite, native: make -C web/lite
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wno-unused-function -Wno-format
MACH = ../../qemu-machine/src
SRCS = main.c ../core/armv7.c $(wildcard ../shim/*.c) $(wildcard $(MACH)/*.c)
ic705-lite: $(SRCS) $(wildcard ../shim/*.h ../shim/include/*/*.h ../core/*.h $(MACH)/*.h)
	$(CC) $(CFLAGS) -std=gnu11 -DTHD7X_LITE -I../shim/include -I$(MACH) -o $@ $(SRCS) -lm
clean:
	rm -f ic705-lite
