PREFIX ?= $(if $(MYOS_PREFIX),$(MYOS_PREFIX),$(if $(wildcard /root/opt/myos-cross),/root/opt/myos-cross,$(HOME)/opt/myos-cross))
TARGET = x86_64-elf

CC = $(PREFIX)/bin/$(TARGET)-gcc
AR = $(PREFIX)/bin/$(TARGET)-ar
RANLIB = $(PREFIX)/bin/$(TARGET)-ranlib

CFLAGS = -O2 -Wall -fno-pie -fno-stack-protector -mcmodel=small -Iinclude -isystem $(PREFIX)/$(TARGET)/include
ASFLAGS =

OBJS = stubs.o posix.o init.o setjmp_alias.o net.o

all: crt0.o libmyos.a install-headers

crt0.o: crt0.S
	$(CC) $(ASFLAGS) -c crt0.S -o crt0.o

setjmp_alias.o: setjmp_alias.S
	$(CC) $(ASFLAGS) -c setjmp_alias.S -o setjmp_alias.o

stubs.o: stubs.c syscall.h
	$(CC) $(CFLAGS) -c stubs.c -o stubs.o

posix.o: posix.c syscall.h include/dirent.h include/myos_syscalls.h include/flow.h
	$(CC) $(CFLAGS) -c posix.c -o posix.o

net.o: net.c syscall.h
	$(CC) $(CFLAGS) -c net.c -o net.o

init.o: init.c
	$(CC) $(CFLAGS) -c init.c -o init.o

libmyos.a: $(OBJS)
	$(AR) rcs libmyos.a $(OBJS)
	$(RANLIB) libmyos.a

install-headers:
	mkdir -p $(PREFIX)/$(TARGET)/include/sys
	cp -r include/* $(PREFIX)/$(TARGET)/include/
	mkdir -p $(PREFIX)/$(TARGET)/lib
	cp -f libmyos.a $(PREFIX)/$(TARGET)/lib/

clean:
	rm -f crt0.o $(OBJS) libmyos.a

.PHONY: all clean install-headers
