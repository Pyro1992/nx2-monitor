/*
 * Copyright (c) ouncebrew
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

// The start of a module that rtld loads as a game's subsdk: the word at
// offset 4 locates MOD0, which tells rtld where the module's dynamic section,
// BSS and module object are. rtld relocates the module, binds its imports
// and runs its DT_INIT (kaihenAttachInit); this entry is never called.

.section ".text.crt0", "ax"
.global __module_start
.hidden __module_start
__module_start:
    b .
    .word __nx_mod0 - __module_start

.section ".rodata.mod0", "a"
.align 2
__nx_mod0:
    .ascii "MOD0"
    .word __dynamic_start__ - __nx_mod0
    .word __bss_start__ - __nx_mod0
    .word __bss_end__ - __nx_mod0
    .word __eh_frame_hdr_start__ - __nx_mod0
    .word __eh_frame_hdr_end__ - __nx_mod0
    .word kaihenModuleObject - __nx_mod0
