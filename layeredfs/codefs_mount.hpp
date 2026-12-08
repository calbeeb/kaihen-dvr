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

#pragma once

#include "codefs_identity.hpp"
#include "codefs_package.hpp"
#include "codefs_scan.hpp"
#include "sd_tree_scan.hpp"

namespace LayeredFs {

constexpr size_t CodeFsMaxFiles = 64;
constexpr size_t CodeFsModPathCapacity = 80;
constexpr size_t CodeFsMaxPatches = 64;
constexpr size_t CodeFsMaxGlobalModules = 8;

struct CodeFsPatchFile {
    char path[SdTreePathCapacity];
    uint64_t size;
};

/// One title's ExeFS view and what it was built from. loose_path is the
/// title's exefs folder and package_path its exefs.nsp beside it.
struct CodeFsMountWorkspace {
    CodeFsDirectoryEntry directory_entry;
    CodeFsScannedFile native_files[CodeFsMaxFiles];
    /// The exefs folder's files; a .stub file's name is cut to the name it
    /// hides.
    CodeFsScannedFile loose_files[CodeFsMaxFiles];
    CodeFsPackageFile package_files[CodeFsMaxFiles];
    CodeFsFileSpec native_specs[CodeFsMaxFiles];
    CodeFsFileSpec loose_specs[CodeFsMaxFiles];
    CodeFsFileSpec package_specs[CodeFsMaxFiles];
    const char* stub_names[CodeFsMaxFiles];
    CodeFsViewEntry view[CodeFsMaxFiles];
    CodeFsPatchFile patches[CodeFsMaxPatches];
    char loose_path[CodeFsModPathCapacity];
    /// For an R launch of a Switch 1 game (prepareCodeFsHomebrewMount): the
    /// SD file served as the game's rtld. Empty for a mod view.
    char rtld_path[CodeFsModPathCapacity];
    /// Global subsdk modules (kaiHEN's attach module + /kaihen/subsdks/*.nso).
    /// CodeFsViewEntry::source_index selects the path for CodeFsSource::Module.
    char module_paths[CodeFsMaxGlobalModules][CodeFsModPathCapacity];
    size_t module_count;
    char package_path[CodeFsModPathCapacity];
    char patch_scan_path[SdTreePathCapacity];
    size_t loose_count;
    size_t package_count;
    bool has_package;
    size_t patch_count;
    size_t native_count;
    size_t view_count;
    uint64_t program_id;
};

enum class CodeFsMountStatus {
    Ready,
    NativeOnly,
    InvalidInput,
};

struct CodeFsMountResult {
    CodeFsMountStatus status;
    CodeFsIdentityStatus identity_status;
    CodeFsScanResult scan;
    CodeFsViewResult view_result;
};

/// kaiHEN's attach module on the SD card, as the release installs it.
inline constexpr char AttachModulePath[] = "/kaihen/bin/attach/subsdk";
static_assert(sizeof(AttachModulePath) <= CodeFsModPathCapacity);

/// Global Switch 2 subsdk modules loaded into every 64-bit Switch 2 game.
inline constexpr char GlobalModulesDir[] = "/kaihen/subsdks";
static_assert(sizeof(GlobalModulesDir) + 2 < CodeFsModPathCapacity);

/// Global Switch 1 BC subsdk modules loaded into every Switch 1 game (0100...).
inline constexpr char GlobalSw1ModulesDir[] = "/kaihen/subsdks-sw1";
static_assert(sizeof(GlobalSw1ModulesDir) + 2 < CodeFsModPathCapacity);

/// Prepare an ExeFS view for one *already qualified native* CodeFS object.
/// This function does not install a hook or publish the workspace to readers.
/// The caller owns its FS-heap allocation and must retain it for the object's
/// full lifetime. It must call the unhooked FS methods to avoid recursion.
/// With @p add_module, a 64-bit Switch 2 game's view also gets kaiHEN's
/// attach module (AttachModulePath), when that file exists: such a game gets
/// a view even without mods.
CodeFsMountResult prepareCodeFsMount(void* native_filesystem,
                                     void* sd_filesystem,
                                     uint64_t requested_program_id,
                                     const CodeFsFileMethods& file_methods,
                                     const CodeFsDirectoryMethods& directory_methods,
                                     CodeFsMountWorkspace* workspace,
                                     bool add_module = false);

/// nx-hbloader on the SD card, as the release installs it.
inline constexpr char HomebrewLoaderPath[] = "/kaihen/bin/game/main";

/// Prepares the view of an R launch of a Switch 1 game: the native ExeFS
/// with nx-hbloader as its rtld, without the game's mods. rtld runs first in
/// the new process, so the game starts in nx-hbloader, while Loader still
/// creates the process from the game's own signed main.npdm. A 32-bit game,
/// which cannot run nx-hbloader, or a missing nx-hbloader leaves the native
/// CodeFS (NativeOnly), and the game starts normally.
CodeFsMountResult prepareCodeFsHomebrewMount(
    void* native_filesystem, void* sd_filesystem,
    uint64_t requested_program_id, const CodeFsFileMethods& file_methods,
    const CodeFsDirectoryMethods& directory_methods,
    CodeFsMountWorkspace* workspace);

} // namespace LayeredFs
