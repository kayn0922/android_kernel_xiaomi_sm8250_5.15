#
# Makefile for the touchscreen drivers.
#

obj-$(CONFIG_TOUCHSCREEN_ST_FTS_V521)		+= fts.o fts_proc.o fts_lib/

# PORT-FIX(umi): vendor 4.19 code, silence warnings promoted to errors on 5.15
subdir-ccflags-y += -Wno-error=format -Wno-format
subdir-ccflags-y += -Wno-error=sizeof-pointer-memaccess
subdir-ccflags-y += -Wno-error=implicit-fallthrough -Wno-implicit-fallthrough
subdir-ccflags-y += -Wno-error=address -Wno-address
subdir-ccflags-y += -Wno-error=format-extra-args -Wno-format-extra-args
