# make            kernel, boot loader and EFI files in work/esp (Linux with docker, x86_64 or arm64)
# make install    the installer; on the board itself
# make deploy HOST=root@board DISK=/dev/nvme0n1    put a new work/esp on a board that runs Linux
# make release    files for a release in dist/
# make userland   programs for macOS; only on a Mac
WORK ?= $(CURDIR)/work
export WORK

all:
	tools/build.sh
toolchain sources kernel efi payload:
	tools/build.sh $@
install:
	sudo ./install.sh
userland:
	tools/build-userland.sh
release:
	tools/release.sh dist
deploy:
	test -d $(WORK)/esp/EFI && test -n "$(HOST)" && test -n "$(DISK)"
	tar c -C $(WORK)/esp EFI | ssh $(HOST) 'set -e; m=$$(mktemp -d); mount $(DISK)p1 $$m; rm -rf $$m/EFI.new; mkdir $$m/EFI.new; \
	  tar x --no-same-owner --strip-components=1 -C $$m/EFI.new; sync; rm -rf $$m/EFI; mv $$m/EFI.new $$m/EFI; umount $$m; rmdir $$m'
charts:
	python3 tools/charts.py
.PHONY: all toolchain sources kernel efi payload install userland release deploy charts
