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

#include "codefs_mount.hpp"

#include "signed_policy.hpp"

#include "program_id.hpp"

namespace LayeredFs {
namespace {

constexpr char Hex[] = "0123456789abcdef";
constexpr char PathPrefix[] = "/kaihen/contents/";
constexpr char PathSuffix[] = "/exefs";
constexpr char PatchRoot[] = "/kaihen/exefs_patches";

struct PatchVisitorContext {
    CodeFsMountWorkspace* workspace;
};

bool isPatchName(const char* relative_path) {
    if (!relative_path || relative_path[0] != '/') return false;
    const char* filename = nullptr;
    for (const char* cursor = relative_path + 1; *cursor; cursor++) {
        if (*cursor == '/') {
            if (filename) return false;
            filename = cursor + 1;
        }
    }
    if (!filename || filename == relative_path + 1) return false;

    size_t length = 0;
    while (length <= 70 && filename[length]) length++;
    size_t extension = 0;
    if (length >= 6 && filename[length - 6] == '.' &&
        filename[length - 5] == 'i' && filename[length - 4] == 'p' &&
        filename[length - 3] == 's' && filename[length - 2] == '3' &&
        filename[length - 1] == '2') extension = 6;
    else if (length >= 4 && filename[length - 4] == '.' &&
             filename[length - 3] == 'i' && filename[length - 2] == 'p' &&
             filename[length - 1] == 's') extension = 4;
    const size_t digits = length - extension;
    if (!extension || digits < 2 || digits > 64 || (digits & 1))
        return false;
    for (size_t index = 0; index < digits; index++) {
        const char ch = filename[index];
        if (!((ch >= '0' && ch <= '9') ||
              (ch >= 'a' && ch <= 'f') ||
              (ch >= 'A' && ch <= 'F'))) return false;
    }
    return true;
}

bool recordPatch(void* context, const char* full_path,
                 const char* relative_path, uint64_t size) {
    if (!isPatchName(relative_path)) return true;
    auto& workspace = *static_cast<PatchVisitorContext*>(context)->workspace;
    if (workspace.patch_count == CodeFsMaxPatches) return false;
    CodeFsPatchFile& patch = workspace.patches[workspace.patch_count];
    size_t index = 0;
    while (index < sizeof(patch.path) && full_path[index]) {
        patch.path[index] = full_path[index];
        index++;
    }
    if (index == sizeof(patch.path)) return false;
    patch.path[index] = '\0';
    patch.size = size;
    workspace.patch_count++;
    return true;
}

void scanPatchRoot(void* sd_filesystem,
                   const CodeFsDirectoryMethods& methods,
                   CodeFsMountWorkspace* workspace) {
    PatchVisitorContext visitor = {workspace};
    const SdTreeScanResult scan = scanSdTree(
        sd_filesystem, PatchRoot, methods, &workspace->directory_entry,
        workspace->patch_scan_path, CodeFsMaxPatches * 4,
        recordPatch, &visitor);
    // A missing patch root is ordinary. A malformed or unreadable root
    // contributes no patches; the native CodeFS remains available.
    if (scan.status != SdTreeScanStatus::Success) workspace->patch_count = 0;
}

bool formatLoosePath(char (&path)[CodeFsModPathCapacity], uint64_t program_id) {
    // The folder is named after the program ID with its last three hex
    // digits cleared, as contentsFolderId in storage_bindings.cpp names it.
    if (!isApplicationProgramId(program_id)) return false;
    const uint64_t base_id = program_id & ~0xfffull;
    size_t position = 0;
    for (size_t index = 0; PathPrefix[index]; index++) {
        path[position++] = PathPrefix[index];
    }
    for (int shift = 60; shift >= 0; shift -= 4) {
        path[position++] = Hex[(base_id >> shift) & 0xf];
    }
    for (size_t index = 0; PathSuffix[index]; index++) {
        path[position++] = PathSuffix[index];
    }
    path[position] = '\0';
    return true;
}

void makeSpecs(const CodeFsScannedFile* files, size_t count,
               CodeFsFileSpec* specs) {
    for (size_t index = 0; index < count; index++) {
        specs[index] = {files[index].name, files[index].size};
    }
}

/// The package path: the exefs folder's path followed by ".nsp".
bool formatPackagePath(const char (&loose_path)[CodeFsModPathCapacity],
                       char (&path)[CodeFsModPathCapacity]) {
    constexpr char Suffix[] = ".nsp";
    size_t position = 0;
    for (; loose_path[position]; position++) {
        path[position] = loose_path[position];
    }
    if (position + sizeof(Suffix) > CodeFsModPathCapacity) return false;
    for (size_t index = 0; index < sizeof(Suffix); index++) {
        path[position + index] = Suffix[index];
    }
    return true;
}

/// Splits the exefs folder's files into loose files and stubs. A stub's name
/// is cut in place to the name it hides ("subsdk9.stub" to "subsdk9").
void splitStubs(CodeFsMountWorkspace* workspace, size_t* loose_count,
                size_t* stub_count) {
    constexpr char Suffix[] = ".stub";
    constexpr size_t SuffixLength = sizeof(Suffix) - 1;
    *loose_count = 0;
    *stub_count = 0;
    for (size_t index = 0; index < workspace->loose_count; index++) {
        CodeFsScannedFile& file = workspace->loose_files[index];
        size_t length = 0;
        while (file.name[length]) length++;
        bool stub = length > SuffixLength;
        for (size_t position = 0; stub && position < SuffixLength; position++) {
            stub = file.name[length - SuffixLength + position] ==
                   Suffix[position];
        }
        if (stub) {
            file.name[length - SuffixLength] = '\0';
            workspace->stub_names[(*stub_count)++] = file.name;
        } else {
            workspace->loose_specs[(*loose_count)++] = {file.name, file.size};
        }
    }
}

/// True when the exefs folder has a main.npdm with the native ACID and ACI0.
bool hasLoosePolicy(void* native_filesystem, void* sd_filesystem,
                    const CodeFsFileMethods& methods,
                    const CodeFsMountWorkspace* workspace,
                    size_t loose_count) {
    constexpr char Name[] = "main.npdm";
    bool found = false;
    for (size_t index = 0; index < loose_count && !found; index++) {
        const char* name = workspace->loose_specs[index].name;
        size_t position = 0;
        while (position < sizeof(Name) && name[position] == Name[position] &&
               name[position])
            position++;
        found = position == sizeof(Name) - 1 && !name[position];
    }
    if (!found) return false;
    char path[CodeFsModPathCapacity + sizeof(Name) + 1];
    size_t used = 0;
    for (; used < CodeFsModPathCapacity - 1 && workspace->loose_path[used];
         used++)
        path[used] = workspace->loose_path[used];
    path[used++] = '/';
    for (size_t index = 0; index < sizeof(Name); index++)
        path[used++] = Name[index];
    return sameSignedCodeFsPolicy(native_filesystem, sd_filesystem, path,
                                  methods);
}

void makePackageSpecs(CodeFsMountWorkspace* workspace) {
    for (size_t index = 0; index < workspace->package_count; index++) {
        const CodeFsPackageFile& file = workspace->package_files[index];
        workspace->package_specs[index] = {file.name, file.size};
    }
}

void resetWorkspace(CodeFsMountWorkspace* workspace) {
    workspace->view_count = 0;
    workspace->loose_count = 0;
    workspace->package_count = 0;
    workspace->has_package = false;
    workspace->patch_count = 0;
    workspace->native_count = 0;
    workspace->program_id = 0;
    workspace->rtld_path[0] = '\0';
    workspace->module_count = 0;
    for (size_t i = 0; i < CodeFsMaxGlobalModules; i++) {
        workspace->module_paths[i][0] = '\0';
    }
}

/// Scans @p dir_path for *.nso modules, appending paths and sizes up to
/// CodeFsMaxGlobalModules. Missing or unreadable directory adds 0 modules.
void scanGlobalModules(void* sd_filesystem,
                       const CodeFsDirectoryMethods& methods,
                       const char* dir_path,
                       size_t dir_len,
                       CodeFsMountWorkspace* workspace,
                       uint64_t (&sizes)[CodeFsMaxGlobalModules],
                       size_t* count) {
    void* directory = nullptr;
    CodeFsDirectoryOutput output = {&directory};
    if (methods.open(sd_filesystem, &output, dir_path, 3) || !directory) {
        if (directory) methods.release(directory);
        return;
    }

    const CodeFsDirectoryBuffer buffer = {&workspace->directory_entry,
                                          sizeof(workspace->directory_entry)};
    while (*count < CodeFsMaxGlobalModules) {
        uint64_t read_count = 0;
        if (methods.read(directory, &read_count, &buffer) || read_count == 0)
            break;
        auto& e = workspace->directory_entry;
        if (read_count != 1 || e.type != 1 || e.file_size <= 0 ||
            e.name[0] == '\0' || e.name[0] == '.')
            continue;
        size_t len = 0;
        while (len < CodeFsModPathCapacity && e.name[len] &&
               e.name[len] != '/' && e.name[len] != '\\')
            len++;
        if (len <= 4 || e.name[len] != '\0' || e.name[len - 4] != '.' ||
            ((e.name[len - 3] | 0x20) != 'n') ||
            ((e.name[len - 2] | 0x20) != 's') ||
            ((e.name[len - 1] | 0x20) != 'o'))
            continue;
        if (dir_len + 1 + len >= CodeFsModPathCapacity)
            continue;

        char* dest = workspace->module_paths[*count];
        for (size_t i = 0; i < dir_len; i++) dest[i] = dir_path[i];
        dest[dir_len] = '/';
        for (size_t i = 0; i <= len; i++) dest[dir_len + 1 + i] = e.name[i];
        sizes[*count] = static_cast<uint64_t>(e.file_size);
        (*count)++;
    }
    methods.release(directory);
}

/// The size of a file on SD, or false when it cannot be opened.
bool sdFileSize(void* sd_filesystem, const CodeFsFileMethods& methods,
                const char* path, uint64_t* size) {
    void* file = nullptr;
    CodeFsFileOutput output = {&file};
    if (methods.open(sd_filesystem, &output, path, 1) || !file)
        return false;
    int64_t signed_size = 0;
    const bool sized = !methods.get_size(file, &signed_size) && signed_size > 0;
    methods.release(file);
    *size = static_cast<uint64_t>(signed_size);
    return sized;
}

} // namespace

CodeFsMountResult prepareCodeFsHomebrewMount(
    void* native_filesystem, void* sd_filesystem,
    uint64_t requested_program_id, const CodeFsFileMethods& file_methods,
    const CodeFsDirectoryMethods& directory_methods,
    CodeFsMountWorkspace* workspace) {
    const CodeFsScanResult no_scan = {CodeFsScanStatus::InvalidInput, 0};
    if (!native_filesystem || !sd_filesystem || !workspace) {
        return {CodeFsMountStatus::InvalidInput,
                CodeFsIdentityStatus::InvalidInput, no_scan,
                CodeFsViewResult::InvalidInput};
    }
    resetWorkspace(workspace);

    const CodeFsIdentityResult identity = readCodeFsIdentity(
        native_filesystem, file_methods);
    if (identity.status != CodeFsIdentityStatus::Success) {
        return {CodeFsMountStatus::NativeOnly, identity.status, no_scan,
                CodeFsViewResult::InvalidInput};
    }
    if (identity.program_id != requested_program_id) {
        return {CodeFsMountStatus::NativeOnly,
                CodeFsIdentityStatus::RequestedProgramMismatch, no_scan,
                CodeFsViewResult::InvalidInput};
    }
    uint64_t loader_size = 0;
    if (!identity.is_64bit ||
        !sdFileSize(sd_filesystem, file_methods, HomebrewLoaderPath, &loader_size)) {
        return {CodeFsMountStatus::NativeOnly, identity.status, no_scan,
                CodeFsViewResult::InvalidInput};
    }
    workspace->program_id = identity.program_id;

    size_t native_count = 0;
    const CodeFsScanResult native_scan = scanCodeFsDirectory(
        native_filesystem, "/", directory_methods,
        &workspace->directory_entry, workspace->native_files,
        CodeFsMaxFiles, &native_count);
    if (native_scan.status != CodeFsScanStatus::Success) {
        return {CodeFsMountStatus::NativeOnly, identity.status, native_scan,
                CodeFsViewResult::InvalidInput};
    }

    // One loose file, rtld, opened from rtld_path (codefs_runtime.cpp).
    workspace->loose_specs[0] = {"rtld", loader_size};
    size_t position = 0;
    for (; HomebrewLoaderPath[position]; position++)
        workspace->rtld_path[position] = HomebrewLoaderPath[position];
    workspace->rtld_path[position] = '\0';
    makeSpecs(workspace->native_files, native_count, workspace->native_specs);
    const CodeFsViewSources sources = {
        workspace->native_specs, native_count,
        nullptr, 0, false,
        workspace->loose_specs, 1,
        nullptr, 0,
    };
    size_t view_count = 0;
    const CodeFsViewResult view_result = buildCodeFsView(
        sources, workspace->view, CodeFsMaxFiles, &view_count);
    if (view_result != CodeFsViewResult::Success) {
        workspace->rtld_path[0] = '\0';
        return {CodeFsMountStatus::NativeOnly, identity.status, native_scan,
                view_result};
    }
    workspace->native_count = native_count;
    workspace->view_count = view_count;
    return {CodeFsMountStatus::Ready, identity.status, native_scan,
            view_result};
}

CodeFsMountResult prepareCodeFsMount(void* native_filesystem,
                                     void* sd_filesystem,
                                     uint64_t requested_program_id,
                                     const CodeFsFileMethods& file_methods,
                                     const CodeFsDirectoryMethods& directory_methods,
                                     CodeFsMountWorkspace* workspace,
                                     bool add_module) {
    const CodeFsScanResult no_scan = {CodeFsScanStatus::InvalidInput, 0};
    if (!native_filesystem || !sd_filesystem || !workspace) {
        return {CodeFsMountStatus::InvalidInput,
                CodeFsIdentityStatus::InvalidInput, no_scan,
                CodeFsViewResult::InvalidInput};
    }

    resetWorkspace(workspace);
    if (!formatLoosePath(workspace->loose_path, requested_program_id) ||
        !formatPackagePath(workspace->loose_path, workspace->package_path)) {
        return {CodeFsMountStatus::NativeOnly,
                CodeFsIdentityStatus::NotChecked, no_scan,
                CodeFsViewResult::InvalidInput};
    }

    // The requested ID is only a path candidate. We read the signed policy
    // and compare its ID before publishing any replacement.
    scanPatchRoot(sd_filesystem, directory_methods, workspace);
    size_t loose_count = 0;
    const CodeFsScanResult loose_scan = scanCodeFsDirectory(
        sd_filesystem, workspace->loose_path, directory_methods,
        &workspace->directory_entry, workspace->loose_files,
        CodeFsMaxFiles, &loose_count);
    if (loose_scan.status != CodeFsScanStatus::Success) loose_count = 0;
    // A malformed package is ignored, as an absent one is.
    size_t package_count = 0;
    workspace->has_package = readCodeFsPackage(
        sd_filesystem, workspace->package_path, file_methods,
        workspace->package_files, CodeFsMaxFiles, &package_count) ==
        CodeFsPackageStatus::Success;
    const bool has_mods = loose_count || workspace->has_package || workspace->patch_count;
    // Switch 2 games run with 04 program IDs; Switch 1 BC games run with 01 program IDs.
    uint64_t module_sizes[CodeFsMaxGlobalModules] = {};
    size_t candidate_modules = 0;
    if ((requested_program_id >> 56) == 0x04) {
        uint64_t attach_size = 0;
        if (add_module &&
            sdFileSize(sd_filesystem, file_methods, AttachModulePath, &attach_size)) {
            size_t idx = 0;
            for (; AttachModulePath[idx]; idx++)
                workspace->module_paths[0][idx] = AttachModulePath[idx];
            workspace->module_paths[0][idx] = '\0';
            module_sizes[0] = attach_size;
            candidate_modules = 1;
        }
        scanGlobalModules(sd_filesystem, directory_methods,
                          GlobalModulesDir, sizeof(GlobalModulesDir) - 1,
                          workspace, module_sizes, &candidate_modules);
    } else if ((requested_program_id >> 56) == 0x01) {
        scanGlobalModules(sd_filesystem, directory_methods,
                          GlobalSw1ModulesDir, sizeof(GlobalSw1ModulesDir) - 1,
                          workspace, module_sizes, &candidate_modules);
    }
    if (!has_mods && candidate_modules == 0) {
        return {CodeFsMountStatus::NativeOnly,
                CodeFsIdentityStatus::NotChecked, loose_scan,
                CodeFsViewResult::InvalidInput};
    }

    const CodeFsIdentityResult identity = readCodeFsIdentity(
        native_filesystem, file_methods);
    if (identity.status != CodeFsIdentityStatus::Success) {
        return {CodeFsMountStatus::NativeOnly, identity.status, loose_scan,
                CodeFsViewResult::InvalidInput};
    }
    if (identity.program_id != requested_program_id) {
        return {CodeFsMountStatus::NativeOnly,
                CodeFsIdentityStatus::RequestedProgramMismatch,
                loose_scan, CodeFsViewResult::InvalidInput};
    }
    workspace->program_id = identity.program_id;

    size_t native_count = 0;
    const CodeFsScanResult native_scan = scanCodeFsDirectory(
        native_filesystem, "/", directory_methods,
        &workspace->directory_entry, workspace->native_files,
        CodeFsMaxFiles, &native_count);
    if (native_scan.status != CodeFsScanStatus::Success) {
        return {CodeFsMountStatus::NativeOnly, identity.status, native_scan,
                CodeFsViewResult::InvalidInput};
    }

    workspace->loose_count = loose_count;
    workspace->package_count = workspace->has_package ? package_count : 0;
    size_t loose_file_count = 0;
    size_t stub_count = 0;
    splitStubs(workspace, &loose_file_count, &stub_count);
    makePackageSpecs(workspace);
    makeSpecs(workspace->native_files, native_count, workspace->native_specs);
    const CodeFsViewSources sources = {
        workspace->native_specs, native_count,
        workspace->package_specs, workspace->package_count,
        workspace->has_package,
        workspace->loose_specs, loose_file_count,
        workspace->stub_names, stub_count,
        hasLoosePolicy(native_filesystem, sd_filesystem, file_methods,
                       workspace, loose_file_count),
    };
    size_t view_count = 0;
    const CodeFsViewResult view_result = buildCodeFsView(
        sources, workspace->view, CodeFsMaxFiles, &view_count);
    if (view_result != CodeFsViewResult::Success) {
        return {CodeFsMountStatus::NativeOnly, identity.status, native_scan,
                view_result};
    }

    // Global modules are for 64-bit code: a 32-bit game keeps its own modules.
    size_t added_modules = 0;
    if (identity.is_64bit) {
        for (size_t i = 0; i < candidate_modules; i++) {
            if (!addCodeFsModule(workspace->view, CodeFsMaxFiles, &view_count,
                                 module_sizes[i], static_cast<uint32_t>(i))) {
                break;
            }
            added_modules++;
        }
    }
    if (added_modules > 0) {
        workspace->module_count = added_modules;
    } else {
        for (size_t i = 0; i < candidate_modules; i++)
            workspace->module_paths[i][0] = '\0';
        workspace->module_count = 0;
        if (!has_mods) {
            return {CodeFsMountStatus::NativeOnly, identity.status, native_scan,
                    view_result};
        }
    }

    workspace->native_count = native_count;
    workspace->view_count = view_count;
    return {CodeFsMountStatus::Ready, identity.status, native_scan,
            view_result};
}

} // namespace LayeredFs
