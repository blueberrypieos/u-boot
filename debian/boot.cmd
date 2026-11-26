# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# usage: mkimage -A arm64 -T script -C none -d boot.cmd boot.scr
#
# U-Boot runs boot.scr from the boot partition. It boots pieboot.bin with
# the device tree ${fdtfile} and xnu.bundle, from the same directory. It
# applies the RG353V's panel data overlay when the file is there. It keeps
# a tree copy at 0x12080000. Trees above 0x70000 bytes skip the overlay.
# A failed apply restores the copy. The first line of cmdline.txt is the
# command line. U-Boot reads a backslash in it as an escape. cmdline.txt
# must be shorter than 1024 bytes: if it is not, boot.scr does not boot,
# and U-Boot tries the next boot device.
setenv bootargs
setenv fdt_high 0xffffffffffffffff
setenv initrd_high 0xffffffffffffffff
setenv pie_panels 'if test "${fdtfile}" = "rockchip/rk3566-anbernic-rg353v.dtb" && itest 0x${filesize} -le 0x70000; then setenv pie_fdt_size ${filesize}; if load ${devtype} ${devnum}:${distro_bootpart} ${fdtoverlay_addr_r} ${prefix}rockchip/rk3566-anbernic-rg353v-panels.dtbo && cp.b ${fdt_addr_r} 0x12080000 0x${pie_fdt_size}; then fdt addr ${fdt_addr_r} && fdt resize 0x2000 && fdt apply ${fdtoverlay_addr_r} || cp.b 0x12080000 ${fdt_addr_r} 0x${pie_fdt_size}; else true; fi; else true; fi'
setenv pie_boot 'load ${devtype} ${devnum}:${distro_bootpart} 0x02000000 ${prefix}pieboot.bin && load ${devtype} ${devnum}:${distro_bootpart} ${fdt_addr_r} ${prefix}${fdtfile} && run pie_panels && load ${devtype} ${devnum}:${distro_bootpart} ${ramdisk_addr_r} ${prefix}xnu.bundle && booti 0x02000000 ${ramdisk_addr_r}:${filesize} ${fdt_addr_r}'
mw.b 0x00e00000 0 0x1000
mw.b 0x00e00037 0x62
mw.b 0x00e00038 0x6f
mw.b 0x00e00039 0x6f
mw.b 0x00e0003a 0x74
mw.b 0x00e0003b 0x61
mw.b 0x00e0003c 0x72
mw.b 0x00e0003d 0x67
mw.b 0x00e0003e 0x73
mw.b 0x00e0003f 0x3d
if load ${devtype} ${devnum}:${distro_bootpart} 0x00e00040 ${prefix}cmdline.txt 0x400; then
	if itest 0x${filesize} -ge 0x400; then
		echo cmdline.txt is too long
	else
		env import -t -r 0x00e00037 0xfc9 bootargs
		run pie_boot
	fi
else
	run pie_boot
fi
