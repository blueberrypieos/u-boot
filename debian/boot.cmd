# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# usage: mkimage -A arm64 -T script -C none -d boot.cmd boot.scr
#
# U-Boot runs boot.scr from the boot partition. On the RG40XX H it runs
# boot.scr.rg40xxh from the same directory. If that script fails to load
# or returns, the board powers off after 5 seconds.
#
# On the RG353V it consumes the one-shot marker pie-trial/armed under
# the watchdog. It checks the hash of pie-trial/manifest.bin in the marker
# and the file hashes in the manifest before booting the trial.
# Otherwise it tries pie-recovery/ with its own manifest and file hashes.
# If recovery fails to load or fails verification, the board resets on
# the same card.
#
# A plain boot loads pieboot.bin with the device tree ${fdtfile} and
# xnu.bundle from the same directory. It applies the RG353V's panel data
# overlay when the file is there. It keeps a tree copy at 0x12080000.
# Trees above 0x70000 bytes skip the overlay.
# A failed apply restores the copy. The first line of cmdline.txt is the
# command line. U-Boot reads a backslash in it as an escape. cmdline.txt
# must be shorter than 1024 bytes for a plain boot.
if test "${soc}" = "sunxi"; then
	if load ${devtype} ${devnum}:${distro_bootpart} ${pxefile_addr_r} ${prefix}boot.scr.rg40xxh && test "${filesize}" != "0"; then
		source ${pxefile_addr_r}
	fi
	echo Could not start ${prefix}boot.scr.rg40xxh, powering off
	sleep 5
	poweroff
	while true; do
		echo The board did not power off. Hold the power key for 16 seconds
		sleep 60
	done
	exit
fi
setenv bootargs
setenv fdt_high 0xffffffffffffffff
setenv initrd_high 0xffffffffffffffff
setenv pie_panels 'if test "${fdtfile}" = "rockchip/rk3566-anbernic-rg353v.dtb" && itest 0x${filesize} -le 0x70000; then setenv pie_fdt_size ${filesize}; if load ${devtype} ${devnum}:${distro_bootpart} ${fdtoverlay_addr_r} ${prefix}rockchip/rk3566-anbernic-rg353v-panels.dtbo && cp.b ${fdt_addr_r} 0x12080000 0x${pie_fdt_size}; then fdt addr ${fdt_addr_r} && fdt resize 0x2000 && fdt apply ${fdtoverlay_addr_r} || cp.b 0x12080000 ${fdt_addr_r} 0x${pie_fdt_size}; else true; fi; else true; fi'
setenv pie_boot 'load ${devtype} ${devnum}:${distro_bootpart} 0x02000000 ${prefix}pieboot.bin && load ${devtype} ${devnum}:${distro_bootpart} ${fdt_addr_r} ${prefix}${fdtfile} && run pie_panels && load ${devtype} ${devnum}:${distro_bootpart} ${ramdisk_addr_r} ${prefix}xnu.bundle && booti 0x02000000 ${ramdisk_addr_r}:${filesize} ${fdt_addr_r}'
mw.b 0x00d08000 0 0x2000
mw.l 0x00d08000 0x41454950
mw.l 0x00d08004 0x00314d52
mw.l 0x00d08010 0x4d454950
mw.l 0x00d08014 0x0031464e
setenv pie_manifest_check 'itest 0x${filesize} -eq 0x400 && cmp.b 0x00d02000 0x00d08010 8 && itest.b *0x00d0210f -eq 0 && itest.b *0x00d02150 -eq 0 && itest.b *0x00d021a0 -eq 0 && itest.b *0x00d021f0 -eq 0 && itest.b *0x00d02240 -eq 0 && itest.b *0x00d02290 -eq 0 && itest.b *0x00d022e0 -eq 0 && itest.b *0x00d022f1 -eq 0 && itest.b *0x00d02307 -eq 0 && setexpr.s pie_root *0x00d02010 && setexpr.s pie_kernelset *0x00d02110 && setexpr.s pie_loader_hash *0x00d02160 && setexpr.s pie_bundle_hash *0x00d021b0 && setexpr.s pie_tree_hash *0x00d02200 && setexpr.s pie_cmdline_hash *0x00d02250 && setexpr.s pie_panel_hash *0x00d022a0 && setexpr.s pie_panel *0x00d022f0 && setexpr.s pie_deadline *0x00d02300 && setexpr pie_name_ok sub "^[A-Za-z][A-Za-z0-9_.:-]*/root/[A-Za-z0-9_.:-]+$" "valid" "${pie_root}" && test "${pie_name_ok}" = "valid" && setexpr pie_leaf sub "^.*/root/" "" "${pie_root}" && test "${pie_leaf}" != "." && test "${pie_leaf}" != ".." && setexpr pie_pool sub "/root/.*$" "" "${pie_root}" && test "${pie_pool}" != "mirror" && test "${pie_pool}" != "raidz" && test "${pie_pool}" != "draid" && env export -t 0x00d06000 pie_kernelset && itest 0x${filesize} -eq 0x50 && setexpr pie_hex_check gsub "[0-9a-f]" "" "${pie_kernelset}" && test -z "${pie_hex_check}" && setexpr pie_deadline_ok sub "^[1-9][0-9]*$" "valid" "${pie_deadline}" && test "${pie_deadline_ok}" = "valid" && test "${pie_deadline}" -ge 60 && test "${pie_deadline}" -le 86400 && if test "${pie_panel}" = "0" || test "${pie_panel}" = "1"; then true; else false; fi'
setenv pie_checked_file 'fatsize ${devtype} ${devnum}:${distro_bootpart} ${pie_image_prefix}${pie_image_file} && itest 0x${filesize} -gt 0 && itest 0x${filesize} -le ${pie_image_limit} && fatload ${devtype} ${devnum}:${distro_bootpart} ${pie_image_addr} ${pie_image_prefix}${pie_image_file} && hash sha256 ${pie_image_addr} 0x${filesize} pie_image_hash && test "${pie_image_hash}" = "${pie_image_expected}"'
setenv pie_checked_boot 'mw.b 0x00d04000 0 0x400 && setenv pie_image_file cmdline.txt && setenv pie_image_addr 0x00d04000 && setenv pie_image_limit 0x3ff && setenv pie_image_expected ${pie_cmdline_hash} && run pie_checked_file && setexpr.s bootargs *0x00d04000 && if test "${pie_protected}" = "1"; then setenv bootargs "${bootargs} pie_root=${pie_root} pie_trial=1 pie_watchdog=1 pie_watchdog_boot=${pie_deadline} pieboot.fallback=1"; else true; fi && env export -t 0x00d06000 bootargs && itest 0x${filesize} -le 0x40a && setenv pie_image_file pieboot.bin && setenv pie_image_addr 0x02000000 && setenv pie_image_limit 0x1000000 && setenv pie_image_expected ${pie_loader_hash} && run pie_checked_file && setenv pie_image_file rockchip/rk3566-anbernic-rg353v.dtb && setenv pie_image_addr ${fdt_addr_r} && setenv pie_image_limit 0x70000 && setenv pie_image_expected ${pie_tree_hash} && run pie_checked_file && if test "${pie_panel}" = "1"; then setenv pie_image_file rockchip/rk3566-anbernic-rg353v-panels.dtbo; setenv pie_image_addr ${fdtoverlay_addr_r}; setenv pie_image_limit 0x20000; setenv pie_image_expected ${pie_panel_hash}; run pie_checked_file && fdt addr ${fdt_addr_r} && fdt resize 0x2000 && fdt apply ${fdtoverlay_addr_r}; else true; fi && setenv pie_image_file xnu.bundle && setenv pie_image_addr ${ramdisk_addr_r} && setenv pie_image_limit 0x20000000 && setenv pie_image_expected ${pie_bundle_hash} && run pie_checked_file && booti 0x02000000 ${ramdisk_addr_r}:${filesize} ${fdt_addr_r}'
setenv pie_protected 0
setenv pie_marker_valid 0
setenv pie_trial_seen 0
if test "${fdtfile}" = "rockchip/rk3566-anbernic-rg353v.dtb"; then
	if fatsize ${devtype} ${devnum}:${distro_bootpart} ${prefix}pie-trial/armed; then
		if itest 0x${filesize} -eq 0x200 && fatload ${devtype} ${devnum}:${distro_bootpart} 0x00d00000 ${prefix}pie-trial/armed; then
			if cmp.b 0x00d00000 0x00d09000 0x200; then
				true
			else
				setenv pie_trial_seen 1
				if cmp.b 0x00d00000 0x00d08000 8 && itest.b *0x00d00050 -eq 0 && setexpr.s pie_expected_hash *0x00d00010; then
					setenv pie_marker_valid 1
				fi
				if wdt dev watchdog@fe600000 && wdt start 60000 && itest.l *0xfe600000 -eq 1 && setexpr.l pie_wdt_first *0xfe600008 && setexpr.l pie_wdt_second *0xfe600008 && itest ${pie_wdt_first} -ne ${pie_wdt_second} && fatwrite ${devtype} ${devnum}:${distro_bootpart} 0x00d09000 ${prefix}pie-trial/armed 0x200 && fatsize ${devtype} ${devnum}:${distro_bootpart} ${prefix}pie-trial/armed && itest 0x${filesize} -eq 0x200 && fatload ${devtype} ${devnum}:${distro_bootpart} 0x00d01000 ${prefix}pie-trial/armed && cmp.b 0x00d01000 0x00d09000 0x200; then
					if test "${pie_marker_valid}" = "1" && fatsize ${devtype} ${devnum}:${distro_bootpart} ${prefix}pie-trial/manifest.bin && itest 0x${filesize} -eq 0x400 && fatload ${devtype} ${devnum}:${distro_bootpart} 0x00d02000 ${prefix}pie-trial/manifest.bin && hash sha256 0x00d02000 0x400 pie_actual_hash && test "${pie_actual_hash}" = "${pie_expected_hash}" && run pie_manifest_check; then
						setenv pie_image_prefix ${prefix}pie-trial/
						setenv pie_protected 1
						run pie_checked_boot
					fi
				fi
			fi
		else
			setenv pie_trial_seen 1
			fatwrite ${devtype} ${devnum}:${distro_bootpart} 0x00d09000 ${prefix}pie-trial/armed 0x200
		fi
	fi
	setenv pie_protected 0
	if fatsize ${devtype} ${devnum}:${distro_bootpart} ${prefix}pie-recovery/manifest.bin; then
		if itest 0x${filesize} -eq 0x400 && fatload ${devtype} ${devnum}:${distro_bootpart} 0x00d02000 ${prefix}pie-recovery/manifest.bin && run pie_manifest_check; then
			setenv pie_image_prefix ${prefix}pie-recovery/
			run pie_checked_boot
		fi
		reset
		while true; do sleep 1; done
	fi
	if test "${pie_trial_seen}" = "1"; then
		reset
		while true; do sleep 1; done
	fi
fi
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
