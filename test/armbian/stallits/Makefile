# 构建方法（本机或交叉编译，需目标内核头文件/构建树）：
#   make KDIR=/path/to/linux-build
#   make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- KDIR=/path/to/linux-arm64-build
obj-m := stallits.o
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
