/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Every hook entry of the built-in resident counts itself in
 * CodeFsBindingTable::active_entries, the table's first field, for as long as
 * it can return into the image. HEN unmaps the image only after the count has
 * stayed at zero. x16 and x17 are free at each of these points.
 */
.macro resident_enter
    ldr x16, layeredfsCodeFsBindings
    mov x17, #1
    ldaddal x17, x17, [x16]
.endm

.macro resident_leave
    ldr x16, layeredfsCodeFsBindings
    mov x17, #-1
    ldaddal x17, x17, [x16]
.endm
