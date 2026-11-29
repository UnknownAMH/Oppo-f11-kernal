# Baseband Guard is a self-contained LSM; it uses only public LSM and
# SELinux hooks and does not touch SELinux's private structures.

obj-$(CONFIG_BBG) += bbg.o
bbg-y := baseband_guard.o blkdev_helper.o

ccflags-y += -DBBG_VERSION=\"vendored-028ff7f-clean\"
ccflags-y += -DBBG_REPO=\"https://github.com/vc-teahouse/Baseband-guard\"
