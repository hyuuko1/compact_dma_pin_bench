obj-m := compact_dma_pin_bench.o

ccflags-y += -I$(srctree)/mm -Wall

ifeq ($(KERNELRELEASE),)
KDIR ?= /lib/modules/$(shell uname -r)/build
M := $(CURDIR)

all:
	$(MAKE) -C $(KDIR) M=$(M) modules

clean:
	$(MAKE) -C $(KDIR) M=$(M) clean
endif
