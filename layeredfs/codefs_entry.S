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

/* Built-in CodeFS entry points.
 * Each original FS entry begins with PACIBSP. The staged callable-original
 * continuation repeats it. HEN fills the slots below from its profile of the
 * qualified FS image before mapping this image RX (resident_image.hpp).
 * Slots are read with PC-relative literal loads, which work wherever the
 * image is placed.
 */
.arch armv8.5-a

#include "entry_count.h"

.macro codefs_call name, implementation
.section .text.\name, "ax", %progbits
.balign 4
.global \name
.type \name, %function
\name:
    bti jc
    pacibsp
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    resident_enter
    bl \implementation
    resident_leave
    ldp x29, x30, [sp], #16
    retab
.size \name, . - \name
.endm

codefs_call layeredfsCodeFsGetTypeEntry, layeredfsGetCodeFsEntryType
codefs_call layeredfsCodeFsOpenFileEntry, layeredfsOpenCodeFsFile
codefs_call layeredfsCodeFsOpenDirectoryEntry, layeredfsOpenCodeFsDirectory
codefs_call layeredfsCodeFsDirectoryReadEntry, layeredfsReadCodeFsDirectory
codefs_call layeredfsCodeFsDirectoryCountEntry, layeredfsCountCodeFsDirectory
codefs_call layeredfsCodeFsFileReadEntry, layeredfsReadCodeFsFile
codefs_call layeredfsCodeFsFileSizeEntry, layeredfsSizeCodeFsFile
codefs_call layeredfsCodeFsFileReleaseEntry, layeredfsReleaseCodeFsFile

/* Preserve the original mount result and output pointer. A successful
 * native mount supplies a CodeFS object at the output slot.
 */
.section .text.layeredfs_codefs_mount_entry, "ax", %progbits
.balign 4
.global layeredfsCodeFsMountEntry
.type layeredfsCodeFsMountEntry, %function
layeredfsCodeFsMountEntry:
    bti jc
    pacibsp
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    str x1, [sp, #16]
    str x4, [sp, #32]
    resident_enter
    ldr x16, layeredfsCodeFsMountOriginal
    cbz x16, 1f
    blr x16
    str x0, [sp, #24]
    ldr x1, [sp, #16]
    ldr x2, [sp, #32]
    bl layeredfsObserveCodeFsMount
    ldr x0, [sp, #24]
    b 2f
1:  mov w0, #0x401
2:  resident_leave
    ldp x29, x30, [sp], #48
    retab
.size layeredfsCodeFsMountEntry, . - layeredfsCodeFsMountEntry

/* The release hook is reached after the filesystem wrapper's reference
 * count reached zero, but before its fields are destroyed. The displaced load
 * runs in the callable continuation after the binding is retired.
 */
.section .text.layeredfs_codefs_release_entry, "ax", %progbits
.balign 4
.global layeredfsCodeFsReleaseEntry
.type layeredfsCodeFsReleaseEntry, %function
layeredfsCodeFsReleaseEntry:
    bti jc
    stp x0, x30, [sp, #-16]!
    resident_enter
    bl layeredfsRetireCodeFsMount
    resident_leave
    ldp x0, x30, [sp], #16
    ldr x16, layeredfsCodeFsReleaseOriginal
    br x16
.size layeredfsCodeFsReleaseEntry, . - layeredfsCodeFsReleaseEntry

/* The directory release hook is reached only after the directory
 * wrapper's reference count fell from one to zero. Retire its view cursor before the native
 * path releases the directory's retained parent filesystem.
 */
.section .text.layeredfs_codefs_directory_release_entry, "ax", %progbits
.balign 4
.global layeredfsCodeFsDirectoryReleaseEntry
.type layeredfsCodeFsDirectoryReleaseEntry, %function
layeredfsCodeFsDirectoryReleaseEntry:
    bti jc
    stp x0, x30, [sp, #-16]!
    resident_enter
    bl layeredfsRetireCodeFsDirectory
    resident_leave
    ldp x0, x30, [sp], #16
    ldr x16, layeredfsCodeFsDirectoryReleaseOriginal
    br x16
.size layeredfsCodeFsDirectoryReleaseEntry, . - layeredfsCodeFsDirectoryReleaseEntry

.section .data.layeredfs_codefs_originals, "aw", %progbits
.balign 8
.global layeredfsCodeFsGetTypeOriginal
layeredfsCodeFsGetTypeOriginal: .quad 0
.global layeredfsCodeFsOpenFileOriginal
layeredfsCodeFsOpenFileOriginal: .quad 0
.global layeredfsCodeFsOpenDirectoryOriginal
layeredfsCodeFsOpenDirectoryOriginal: .quad 0
.global layeredfsCodeFsMountOriginal
layeredfsCodeFsMountOriginal: .quad 0
.global layeredfsCodeFsReleaseOriginal
layeredfsCodeFsReleaseOriginal: .quad 0
.global layeredfsCodeFsDirectoryReadOriginal
layeredfsCodeFsDirectoryReadOriginal: .quad 0
.global layeredfsCodeFsDirectoryCountOriginal
layeredfsCodeFsDirectoryCountOriginal: .quad 0
.global layeredfsCodeFsDirectoryReleaseOriginal
layeredfsCodeFsDirectoryReleaseOriginal: .quad 0
.global layeredfsCodeFsFileReadOriginal
layeredfsCodeFsFileReadOriginal: .quad 0
.global layeredfsCodeFsFileSizeOriginal
layeredfsCodeFsFileSizeOriginal: .quad 0
.global layeredfsCodeFsFileReleaseOriginal
layeredfsCodeFsFileReleaseOriginal: .quad 0
.global layeredfsSdFilesystem
layeredfsSdFilesystem: .quad 0
.global layeredfsCodeFsBindings
layeredfsCodeFsBindings: .quad 0

/* FS functions the resident calls, from HEN's FS profile. */
.global layeredfsFsFileRead
layeredfsFsFileRead: .quad 0
.global layeredfsFsFileSize
layeredfsFsFileSize: .quad 0
.global layeredfsFsFileRelease
layeredfsFsFileRelease: .quad 0
.global layeredfsFsFileAddReference
layeredfsFsFileAddReference: .quad 0
.global layeredfsFsDirectoryRelease
layeredfsFsDirectoryRelease: .quad 0
.global layeredfsFsBlockAllocate
layeredfsFsBlockAllocate: .quad 0
.global layeredfsFsBlockRelease
layeredfsFsBlockRelease: .quad 0
/* FS's block manager object, the first argument of the two above. */
.global layeredfsFsBlockManager
layeredfsFsBlockManager: .quad 0
