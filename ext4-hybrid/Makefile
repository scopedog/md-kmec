# Builds the prototype ext4.ko for the running kernel (or KVER=).
# Rocky/RHEL 10.2 and 10.3; for another kernel see "Other kernels" in README.md.
KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
EL ?= $(if $(findstring .el10_2,$(KVER)),el10_2,$(if $(findstring .el10_3,$(KVER)),el10_3))
OPTS := CONFIG_EXT4_FS=m CONFIG_EXT4_KUNIT_TESTS=n

all:
	@test -n "$(EL)" || { echo "kernel $(KVER) is neither el10_2 nor el10_3: see README.md"; exit 1; }
	$(MAKE) -C $(KDIR) M=$(CURDIR)/ext4-$(EL) $(OPTS) modules
	@echo "built ext4-$(EL)/ext4.ko, srcversion $$(modinfo -F srcversion ext4-$(EL)/ext4.ko)"

clean:
	for d in ext4-el10_2 ext4-el10_3; do $(MAKE) -C $(KDIR) M=$(CURDIR)/$$d $(OPTS) clean; done

.PHONY: all clean
