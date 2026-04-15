# Makefile — OS-Jackfruit
# Builds: engine (user-space), monitor.ko (LKM), workload binaries

CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread
KDIR   ?= /lib/modules/$(shell uname -r)/build
PWD_    = $(shell pwd)

# User-space targets
USER_BINS = engine cpu_hog io_pulse memory_hog

# Kernel module
obj-m += monitor.o

.PHONY: all user kmod clean

all: user kmod

user: $(USER_BINS)

engine: engine.c monitor_ioctl.h
	$(CC) $(CFLAGS) -o $@ $<

cpu_hog: cpu_hog.c
	$(CC) $(CFLAGS) -o $@ $<

io_pulse: io_pulse.c
	$(CC) $(CFLAGS) -o $@ $<

memory_hog: memory_hog.c
	$(CC) $(CFLAGS) -o $@ $<

kmod:
	$(MAKE) -C $(KDIR) M=$(PWD_) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD_) clean
	rm -f $(USER_BINS)
