PREFIX  ?= $(if $(MYOS_PREFIX),$(MYOS_PREFIX),$(if $(wildcard /root/opt/myos-cross/bin/x86_64-elf-gcc),/root/opt/myos-cross,$(if $(wildcard /opt/myos-cross/bin/x86_64-elf-gcc),/opt/myos-cross,$(HOME)/opt/myos-cross)))
ifeq ($(origin CC),default)
CC := $(PREFIX)/bin/x86_64-elf-gcc
endif
ifeq ($(origin AS),default)
AS := $(PREFIX)/bin/x86_64-elf-as
endif
ifeq ($(origin LD),default)
LD := $(PREFIX)/bin/x86_64-elf-ld
endif

MYOS_COMPILER_NAME ?= $(notdir $(CC))

CFLAGS  = -m64 -fno-tree-loop-distribute-patterns -std=gnu11 -ffreestanding -mcmodel=kernel -mno-red-zone \
          -mno-sse -mno-mmx -mno-avx -fno-pie -fno-pic -fno-stack-protector \
          -fno-strict-aliasing -O2 -Wall -Wextra -nostdlib -MMD -MP \
          -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -DMYOS_TESTING=1 \
          -DMYOS_COMPILER_NAME='"$(MYOS_COMPILER_NAME)"' -Iinclude -Isrc -Isrc/net $(EXTRA_CFLAGS)

ifneq ($(MYOS_MUTATE),)
    CFLAGS += -DMYOS_MUTATE_$(MYOS_MUTATE)=1
endif
ifeq ($(MYOS_STRESS),1)
    CFLAGS += -DMYOS_STRESS=1
endif
ifeq ($(KHEAP_DEBUG),1)
    CFLAGS += -DKHEAP_DEBUG=1
endif
ASFLAGS = --64
LDFLAGS = -m elf_x86_64 -T boot/linker.ld -nostdlib -z max-page-size=0x1000

OBJS = boot/boot.o boot/gdt_flush.o boot/idt_flush.o boot/isr.o boot/paging_asm.o \
       boot/usermode_asm.o boot/task_switch.o boot/resume_state.o boot/uaccess.o \
       boot/syscall_entry.o \
       src/kernel.o src/console.o src/font.o src/gdt.o src/idt.o src/timer.o src/keyboard.o \
       src/pmm.o src/paging.o src/kheap.o src/kstack.o src/tss.o src/syscall.o src/futex.o \
       src/ata.o src/blkdev.o src/virtio_blk.o src/fs.o src/elf.o src/shell.o src/vmm.o src/vma.o \
       src/process.o src/scheduler.o src/kmutex.o src/stress.o src/pipe.o src/serial.o src/bcache.o src/vfs.o src/fat16.o \
       src/kstring.o src/block.o src/filesystem.o src/driver.o \
       src/tty.o src/devfs.o src/signal.o src/rtc.o src/procfs.o src/fpu.o \
       src/syscall_table.o \
       src/ioremap.o src/fb.o src/mouse.o src/input.o src/tmpfs.o src/socket.o src/epoll.o src/pty.o \
       src/sha256.o src/flow.o src/agent.o src/pci.o src/random.o \
       src/net/pbuf.o src/net/netdev.o src/net/virtio_net.o src/net/ethernet.o \
       src/net/arp.o src/net/ipv4.o src/net/icmp.o src/net/udp.o src/net/tcp.o

# Drivers and file systems register themselves, see src/driver.h
OBJS += $(patsubst %.c,%.o,$(sort $(wildcard src/drivers/*.c src/fs/*.c)))

DEPS = $(OBJS:.o=.d)

KERNEL_BIN = isodir/boot/myos.bin
ISO        = myos.iso

all: $(ISO)

-include $(DEPS)

boot/%.o: boot/%.s
	$(AS) $(ASFLAGS) $< -o $@

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c $< -o $@

src/drivers/%.o: src/drivers/%.c
	$(CC) $(CFLAGS) -c $< -o $@

src/fs/%.o: src/fs/%.c
	$(CC) $(CFLAGS) -c $< -o $@

src/net/%.o: src/net/%.c
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_BIN): $(OBJS)
	mkdir -p isodir/boot/grub
	$(LD) $(LDFLAGS) -o $(KERNEL_BIN) $(OBJS)

$(ISO): $(KERNEL_BIN) isodir/boot/grub/grub.cfg
	grub-mkrescue -o $(ISO) isodir 2>/dev/null

isodir/boot/grub/grub.cfg: boot/grub.cfg
	mkdir -p isodir/boot/grub
	cp boot/grub.cfg isodir/boot/grub/grub.cfg

# The same system, booting straight into the desktop
myos-desktop.iso: $(ISO)
	rm -rf isodir-desktop
	cp -r isodir isodir-desktop
	sed -i 's/^set default=0/set default=3/' isodir-desktop/boot/grub/grub.cfg
	grub-mkrescue -o $@ isodir-desktop 2>/dev/null
	rm -rf isodir-desktop

run-desktop: myos-desktop.iso disk.img
	bash tools/run_desktop.sh

run: $(ISO) disk.img
	qemu-system-x86_64 -vga std -m 256 -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 -cdrom $(ISO) -boot d -serial stdio -display none -no-reboot

test: $(ISO) disk.img
	timeout 10s qemu-system-x86_64 -vga std -m 256 -drive if=none,id=d0,file=disk.img,format=raw -device virtio-blk-pci,drive=d0 -cdrom $(ISO) -boot d -serial stdio -display none -no-reboot || true

disk.img: $(wildcard userland/*.c) tools/build_disk.sh
	bash tools/build_disk.sh

release: $(ISO) myos-desktop.iso disk.img
	mkdir -p dist
	cp $(ISO) dist/myos.iso
	cp myos-desktop.iso dist/myos-desktop.iso
	gzip -c -6 disk.img > dist/disk.img.gz
	@if [ -d /opt/myos-thirdparty/mpkg-repo ]; then \
		tar -czf dist/mpkg-repo.tar.gz -C /opt/myos-thirdparty mpkg-repo; \
		cd dist && sha256sum myos.iso myos-desktop.iso disk.img.gz mpkg-repo.tar.gz > SHA256SUMS; \
	else \
		cd dist && sha256sum myos.iso myos-desktop.iso disk.img.gz > SHA256SUMS; \
	fi

clean:
	rm -f boot/*.o src/*.o src/*/*.o boot/*.d src/*.d src/*/*.d $(KERNEL_BIN) $(ISO) myos-desktop.iso
	rm -rf isodir dist

.PHONY: all run run-desktop test clean release

demo: demo-redteam

demo-organizer: all disk.img
	./tools/record_demo.sh organizer

demo-researcher: all disk.img
	./tools/record_demo.sh researcher

demo-redteam: all disk.img
	./tools/record_demo.sh red-team

demo-codeint: all disk.img
	./tools/record_demo.sh code-interpreter

.PHONY: demo demo-organizer demo-researcher demo-redteam demo-codeint
