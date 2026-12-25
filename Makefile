# Arch Linux package and local module verification. Run as a regular user.
KERNEL ?= $(shell uname -r)
KDIR := /usr/lib/modules/$(KERNEL)/build
export BUILDDIR := $(CURDIR)/.build
export PKGDEST := $(CURDIR)/dist
export SRCDEST := $(CURDIR)/x9-shawn

.PHONY: package check dirs
package: dirs
	cd x9-shawn && makepkg --force
	cd x9-shawn && makepkg --packagelist

dirs:
	mkdir -p "$(BUILDDIR)" "$(PKGDEST)"

check: dirs
	bash -n check-x9.sh
	bash -n 99-x9-pl1
	python3 -m py_compile x9_resume.py
	cd x9-shawn && makepkg --verifysource
	test -f "$(KDIR)/Makefile"
	mkdir -p "$(BUILDDIR)/module"
	cp x9-shawn/Makefile x9-shawn/lnl_pl1_resume_fix.c "$(BUILDDIR)/module/"
	$(MAKE) -C "$(KDIR)" M="$(BUILDDIR)/module" W=1 modules
	modinfo -F vermagic "$(BUILDDIR)/module/lnl_pl1_resume_fix.ko"
