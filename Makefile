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
# Whole kernel stacks for the profiler. Costs up to a quarter in some system calls, so it is not the default.
ifeq ($(PROFILE),1)
    CFLAGS += -fno-omit-frame-pointer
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
       src/kernel.o src/console.o src/font.o src/gdt.o src/idt.o src/timer.o src/clock.o boot/vdso_image.o src/keyboard.o \
       src/pmm.o src/paging.o src/kheap.o src/kstack.o src/tss.o src/syscall.o src/futex.o \
       src/ata.o src/blkdev.o src/virtio_blk.o src/fs.o src/elf.o src/shell.o src/vmm.o src/vma.o \
       src/process.o src/scheduler.o src/kmutex.o src/stress.o src/pipe.o src/serial.o src/bcache.o src/vfs.o src/fat16.o \
       src/kstring.o src/block.o src/filesystem.o src/driver.o \
       src/tty.o src/devfs.o src/signal.o src/rtc.o src/procfs.o src/fpu.o \
       src/syscall_table.o src/trace.o \
       src/ioremap.o src/fb.o src/mouse.o src/input.o src/tmpfs.o src/socket.o src/epoll.o src/pty.o \
       src/sha256.o src/flow.o src/agent.o src/pci.o src/random.o \
       src/net/pbuf.o src/net/netdev.o src/net/virtio_net.o src/net/ethernet.o \
       src/net/arp.o src/net/ipv4.o src/net/icmp.o src/net/udp.o src/net/tcp.o

# Drivers and file systems register themselves, see src/driver.h
OBJS += $(patsubst %.c,%.o,$(sort $(wildcard src/drivers/*.c src/fs/*.c src/myfs/*.c)))

DEPS = $(OBJS:.o=.d)

KERNEL_BIN = isodir/boot/myos.bin
ISO        = myos.iso

TINY_IMG   = myos-tiny.img
TINY_ISO   = myos-tiny.iso
ifeq ($(TINY),1)
all: $(TINY_IMG) $(TINY_ISO)
else
all: $(ISO)
endif

-include $(DEPS)

boot/%.o: boot/%.s
	$(AS) $(ASFLAGS) $< -o $@

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c $< -o $@

src/drivers/%.o: src/drivers/%.c
	$(CC) $(CFLAGS) -c $< -o $@

src/fs/%.o: src/fs/%.c
	$(CC) $(CFLAGS) -c $< -o $@

# The small library in every address space, see src/vdso/vdso.c
VDSO = src/vdso/vdso.so
$(VDSO): src/vdso/vdso.c src/vdso/clock_page.h src/vdso/vdso.lds
	$(CC) -shared -fPIC -O2 -std=gnu11 -Wall -Wextra -ffreestanding -nostdlib -mno-sse -mno-mmx -mno-avx \
	  -fno-stack-protector -fno-asynchronous-unwind-tables -fvisibility=hidden -s \
	  -Wl,-shared,-T,src/vdso/vdso.lds,-soname,linux-vdso.so.1,--hash-style=both,--build-id=none,-z,max-page-size=4096 -o $@ $<

boot/vdso_image.o: $(VDSO)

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

# --- Small build, see docs/tiny.md: make TINY=1. It has its own objects, in build/tiny. ---
TINY_DIR = build/tiny
TINY_LEFT_OUT = src/font.o src/fb.o src/mouse.o src/input.o src/keyboard.o src/fs.o src/shell.o src/stress.o src/net/% boot/vdso_image.o
TINY_OBJS = $(addprefix $(TINY_DIR)/,$(filter-out $(TINY_LEFT_OUT) src/drivers/% src/fs/% src/myfs/%,$(OBJS)) src/fs/romfs.o src/tiny.o)
TINY_CFLAGS = $(filter-out -O2 -DMYOS_TESTING=1,$(CFLAGS)) -Os -ffunction-sections -fdata-sections -DMYOS_TINY=1 -DKHEAP_DEBUG=0

-include $(TINY_OBJS:.o=.d)

$(TINY_DIR)/boot/%.o: boot/%.s
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) --defsym TINY=1 $< -o $@

$(TINY_DIR)/src/%.o: src/%.c
	@mkdir -p $(@D)
	$(CC) $(TINY_CFLAGS) -c $< -o $@

# Two links of the same objects: in low memory for the boot sector, at 1 MB for GRUB
$(TINY_DIR)/myos-tiny.elf: $(TINY_OBJS) boot/linker.ld
	$(LD) --defsym TINY_LMA=0x10000 $(LDFLAGS) --gc-sections -Map $(TINY_DIR)/myos-tiny.map -o $@ $(TINY_OBJS)

$(TINY_DIR)/iso/boot/myos.bin: $(TINY_OBJS) boot/linker.ld
	@mkdir -p $(@D)
	$(LD) $(LDFLAGS) --gc-sections -o $@ $(TINY_OBJS)

$(TINY_DIR)/tinybox.elf: userland/tiny/tinybox.c userland/tiny/sys.h userland/tiny/tiny.ld libmyos/include/agent.h
	$(CC) -Os -std=gnu11 -Wall -Wextra -ffreestanding -fno-pie -fno-stack-protector -mno-sse -mno-mmx \
	  -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections -nostdlib -static -Ilibmyos/include \
	  -Wl,-T,userland/tiny/tiny.ld,--gc-sections,-z,max-page-size=4096,--build-id=none -s -o $@ $<

TINY_FILES = $(wildcard userland/tiny/files/*)
$(TINY_IMG): boot/tiny_boot.s $(TINY_DIR)/myos-tiny.elf $(TINY_DIR)/tinybox.elf tools/build_tiny.py $(TINY_FILES)
	python3 tools/build_tiny.py --tools $(PREFIX)/bin/x86_64-elf- --boot $< --elf $(TINY_DIR)/myos-tiny.elf \
	  --work $(TINY_DIR) --out $@ /bin/ /sbin/ /dev/ /dev/shm/ /proc/ /tmp/ /run/ /mnt/ /etc/ /home/ /home/out/ \
	  /sbin/init=$(TINY_DIR)/tinybox.elf /bin/tinybox=$(TINY_DIR)/tinybox.elf \
	  $(foreach f,$(TINY_FILES),/home/$(notdir $(f))=$(f))

# For machines where GRUB has to start it. The root disk is the same image.
$(TINY_ISO): $(TINY_DIR)/iso/boot/myos.bin
	@mkdir -p $(TINY_DIR)/iso/boot/grub
	printf 'set timeout=0\nmultiboot2 /boot/myos.bin mode=text\nboot\n' > $(TINY_DIR)/iso/boot/grub/grub.cfg
	grub-mkrescue -o $@ $(TINY_DIR)/iso 2>/dev/null

run-tiny: $(TINY_IMG)
	qemu-system-x86_64 -m 2 -vga none -net none -drive if=none,id=d0,file=$(TINY_IMG),format=raw -device virtio-blk-pci,drive=d0 -cpu max -serial stdio -display none -no-reboot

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

disk.img: $(wildcard userland/*.c) tools/build_disk.sh | $(ISO)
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
	rm -f boot/*.o src/*.o src/*/*.o boot/*.d src/*.d src/*/*.d $(VDSO) $(KERNEL_BIN) $(ISO) myos-desktop.iso
	rm -rf isodir dist

.PHONY: all run run-tiny run-desktop test clean release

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

# Benchmarks against Alpine Linux on the same virtual machine, see docs/performance.md
bench: $(ISO) disk.img
	python3 tools/bench/run.py $(BENCH_ARGS)

.PHONY: bench
