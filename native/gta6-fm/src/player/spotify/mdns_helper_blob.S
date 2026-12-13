/* SPDX-License-Identifier: GPL-3.0-or-later */
.section .rodata
.balign 16
.global gta6fm_mdns_helper_start
.global gta6fm_mdns_helper_end
gta6fm_mdns_helper_start:
.incbin "src/svc/mdns_helper.elf"
gta6fm_mdns_helper_end:
