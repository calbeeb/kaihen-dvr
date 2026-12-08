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

// The installation half of LayeredFsInstallation: preparing, staging,
// mapping and activating the FS resident. layeredfs_views.cpp manages the
// views that the resident serves.
#include "layeredfs_install_plan.hpp"

#include "../../common/result.hpp"
#include <kaihen/patch.h>
#include <kaihen/protocol.h>
#include "layeredfs_heap_channel.hpp"
#include "layeredfs_heap_layout.hpp"
#include "layeredfs_snapshot.hpp"
#include "../../layeredfs/resident_memory_layout.h"
#include "../../layeredfs/resident_package.hpp"

extern "C" {
extern const u8 layeredfs_tail_image_start[];
extern const u8 layeredfs_tail_image_end[];
extern const u8 layeredfs_builtin_image_start[];
extern const u8 layeredfs_builtin_image_end[];
}

using namespace LayeredFsHeapLayout;

namespace {

constexpr u64 ReadyMarker = 0x4b48464c4d415030ull;
constexpr u64 PreparedMarker = 0x4b48464c4d415032ull;
constexpr u64 DoneMarker = 0x4b48464c4d415034ull;

using LayeredFs::ResidentEntry;
using LayeredFs::ResidentSlot;

struct SdCaptureReader {
    Service* ro;
    Handle fs_process;
};

bool readSdCaptureMemory(void* context, u64 address,
                         void* output, size_t size) {
    const auto& reader = *static_cast<const SdCaptureReader*>(context);
    // The domain row and SD object live in FS heap. The method table lives
    // in static code. RO deliberately exposes distinct qualified readers.
    if (R_SUCCEEDED(ouncehenReadFsHeap(reader.ro, reader.fs_process,
                                      address, output, size))) return true;
    return R_SUCCEEDED(ouncehenReadFsCode(reader.ro, reader.fs_process,
                                         address, output, size));
}

} // namespace

LayeredFsInstallation::~LayeredFsInstallation() {
    while (versions_) {
        LayeredFsSnapshot* next = versions_->next;
        delete versions_;
        versions_ = next;
    }
    closeSdFilesystem();
}

void LayeredFsInstallation::closeSdFilesystem() {
    if (serviceIsActive(&sd_.s)) fsFsClose(&sd_);
}

Result LayeredFsInstallation::captureSdFilesystem(
    Handle fs_root, u64 domain_table, Service* ro, Handle fs_process) {
    if (!domain_table || !ro || fs_process == INVALID_HANDLE ||
        fs_root == INVALID_HANDLE)
        return InvalidState;

    SdCaptureReader reader = {ro, fs_process};

    Service borrowed_root = {};
    serviceCreate(&borrowed_root, fs_root);
    borrowed_root.own_handle = false;

    prepare_step_ = LayeredFsPrepareStep::OpenSdFilesystem;
    Result result = serviceDispatch(&borrowed_root, 18,
        .out_num_objects = 1,
        .out_objects = &sd_.s);
    if (R_FAILED(result)) {
        closeSdFilesystem();
        return result;
    }

    Service locator = {};
    prepare_step_ = LayeredFsPrepareStep::CloneSdFilesystem;
    result = serviceClone(&sd_.s, &locator);
    if (R_SUCCEEDED(result)) {
        prepare_step_ = LayeredFsPrepareStep::ConvertSdClone;
        result = serviceConvertToDomain(&locator);
    }
    const LayeredFs::FsProfile& profile = plan_.image.plan->profile;
    const LayeredFs::FsSdVtables sd_vtables = {
        plan_.image.text_base + profile.sd_vtable,
        plan_.image.text_base + profile.sd_interface_vtable,
    };
    LayeredFs::CapturedFsSdFilesystem sd = {};
    bool qualified = false;
    if (R_SUCCEEDED(result)) {
        prepare_step_ = LayeredFsPrepareStep::ReadSdDomainRow;
        u32 failure_step = 0;
        qualified = LayeredFs::captureFsSdFilesystem(
            readSdCaptureMemory, &reader, domain_table,
            serviceGetObjectId(&locator), sd_vtables,
            &sd, &failure_step);
        if (!qualified && failure_step)
            prepare_step_ = static_cast<LayeredFsPrepareStep>(failure_step);
    }
    if (serviceIsActive(&locator)) serviceClose(&locator);
    if (!qualified) {
        closeSdFilesystem();
        return R_FAILED(result) ? result : InvalidState;
    }
    prepare_step_ = LayeredFsPrepareStep::ConfirmSdLease;
    if (!LayeredFs::confirmFsSdFilesystemLease(
            readSdCaptureMemory, &reader,
            sd, sd_vtables)) {
        closeSdFilesystem();
        return InvalidState;
    }
    plan_.sd_interface = sd.interface;
    fsFsDeleteDirectoryRecursively(&sd_, LayeredFsMetadataCacheDirectory);
    return 0;
}

Result LayeredFsInstallation::prepare(Service* ro, Handle fs_process,
                                     Handle fs_root, Handle ncm_session,
                                     u64 domain_table,
                                     const HenLayeredFsCarry& carry) {
    if (prepared_ || !ro || fs_process == INVALID_HANDLE ||
        fs_root == INVALID_HANDLE || ncm_session == INVALID_HANDLE ||
        !domain_table)
        return InvalidState;
    plan_ = {};
    carry_ = carry;
    const bool reuse = carry.state == HenLayeredFsCarryState_Reusable &&
        carry.region_size >= HeapExpansion;
    reuses_region_ = reuse;
    region_size_ = reuse ? carry.region_size : HeapExpansion;
    prepare_step_ = LayeredFsPrepareStep::QualifyImage;
    const Result image_result = LayeredFs::qualifyFsImage(
        ro, fs_process, reuse ? 0 : HeapExpansion,
        &plan_.image, &image_step_);
    if (R_FAILED(image_result)) return image_result;
    prepare_step_ = LayeredFsPrepareStep::ReadResidentImages;
    if (!tail_image_.load(layeredfs_tail_image_start,
                          layeredfs_tail_image_end -
                              layeredfs_tail_image_start) ||
        !builtin_image_.load(layeredfs_builtin_image_start,
                             layeredfs_builtin_image_end -
                                 layeredfs_builtin_image_start) ||
        builtin_image_.size() > BuiltinCodeSize ||
        !builtin_image_.hasEntry(ResidentEntry::MappedSelfTest))
        return InvalidState;

    trigger_.emplace(fs_root);
    prepare_step_ = LayeredFsPrepareStep::SelectRomFs;
    Result result = trigger_->select(ncm_session);
    if (R_FAILED(result)) {
        trigger_.reset();
        return result;
    }
    u64 romfs_size = 0;
    u8 signature[32] = {};
    prepare_step_ = LayeredFsPrepareStep::ReadRomFsIdentity;
    if (!trigger_->identity(&romfs_size, signature)) {
        trigger_.reset();
        return InvalidState;
    }

    if (plan_.image.heap_base > UINT64_MAX - plan_.image.heap_size) {
        trigger_.reset();
        return InvalidState;
    }
    // An earlier HEN's region is the last one of FS's heap.
    const u64 heap_end = plan_.image.heap_base + plan_.image.heap_size;
    if (reuse && (plan_.image.heap_size < region_size_ ||
                  carry.region_base != heap_end - region_size_)) {
        trigger_.reset();
        return InvalidState;
    }
    const u64 source = reuse ? carry.region_base : heap_end;
    if (source > UINT64_MAX - HeapExpansion) {
        trigger_.reset();
        return InvalidState;
    }
    const u64 future_heap_end = source + HeapExpansion;
    prepare_step_ = LayeredFsPrepareStep::ChooseCodeDestination;
    result = LayeredFs::findFsCodeDestination(
        ro, fs_process, source, future_heap_end, BuiltinCodeSize,
        &plan_.executable_destination);
    if (R_FAILED(result)) {
        trigger_.reset();
        return result;
    }

    plan_.heap_source = source;
    next_version_address_ = source + VersionStartOffset;
    plan_.expected_heap_size = future_heap_end - plan_.image.heap_base;
    plan_.probe_control = source + BuiltinCodeSize +
                          LAYEREDFS_RESIDENT_PAGE_SIZE;
    plan_.codefs_binding_table = source + CodeFsBindingsOffset;
    plan_.romfs_binding_table = source + RomfsBindingsOffset;
    const LayeredFs::SingleOverlaySpec spec = {
        romfs_size,
        0,
        signature,
        sizeof(signature),
        0,
        signature,
        1,
        plan_.expected_heap_size,
        source,
        residentEntry(ResidentEntry::MappedSelfTest),
        plan_.probe_control,
        plan_.executable_destination,
    };
    const u64 text_base = plan_.image.text_base;
    const LayeredFs::FsPlan& fs = *plan_.image.plan;
    const LayeredFs::TailPlacement placement = {
        text_base + fs.tail.resident_start,
        text_base + fs.callable_original_read.entry,
        text_base + fs.callable_original_size.entry,
    };
    prepare_step_ = LayeredFsPrepareStep::BuildTail;
    if (!LayeredFs::buildTailImage(
            plan_.tail_bytes, tail_image_, layeredfs_tail_image_start,
            placement, spec, &plan_.tail)) {
        trigger_.reset();
        return InvalidState;
    }
    prepare_step_ = LayeredFsPrepareStep::CaptureSdFilesystem;
    result = captureSdFilesystem(fs_root, domain_table, ro, fs_process);
    if (R_FAILED(result)) {
        trigger_.reset();
        return result;
    }
    prepared_ = true;
    ro_ = ro;
    fs_process_ = fs_process;
    domain_table_ = domain_table;
    adoptPinnedSdFilesystem();
    return 0;
}

Result LayeredFsInstallation::installTail() {
    if (!prepared_ || tail_attempted_ || !ro_ ||
        fs_process_ == INVALID_HANDLE) return InvalidState;
    tail_attempted_ = true;
    const u64 text_base = plan_.image.text_base;
    const LayeredFs::FsPlan& fs = *plan_.image.plan;
    // Every staged span lies in the last page of FS's text (fs_plan.cpp).
    const u64 tail_page_address = text_base + fs.text_size - 0x1000;

    R_TRY(ouncehenSetFsTextTailPermission(ro_, fs_process_, tail_page_address,
                                         Perm_Rx));
    MemoryInfo tail_page = {};
    Result result = ouncehenQueryFsMemory(
        ro_, fs_process_, tail_page_address, &tail_page);
    if (R_SUCCEEDED(result) &&
        (tail_page.addr != tail_page_address ||
         tail_page.size != 0x1000 ||
         tail_page.type != MemType_CodeStatic ||
         tail_page.perm != Perm_Rx)) result = InvalidState;
    if (R_SUCCEEDED(result)) {
        result = LayeredFs::stageTail(ro_, fs_process_,
                                      text_base + fs.tail.resident_start,
                                      plan_.tail_bytes, &staged_tail_);
    }
    if (R_FAILED(result)) {
        if (staged_tail_.count) {
            const Result restore = LayeredFs::removeStagedTail(ro_,
                                                                &staged_tail_);
            if (R_FAILED(restore)) return restore;
        }
        const Result permission = ouncehenSetFsTextTailPermission(
            ro_, fs_process_, tail_page_address, Perm_X);
        return R_FAILED(permission) ? permission : result;
    }

    result = LayeredFs::installHooks(
        ro_, fs_process_, fs, text_base,
        plan_.tail.resident + tail_image_.entry(ResidentEntry::Read),
        plan_.tail.resident + tail_image_.entry(ResidentEntry::Size),
        &tail_hooks_);
    if (R_FAILED(result)) {
        if (tail_hooks_.count > 8) {
            const Result restore = LayeredFs::removeEntryHooks(ro_,
                                                                &tail_hooks_);
            if (R_FAILED(restore)) return restore;
        }
        // An entry attempt may have sent a worker through the tail even
        // though the original branch was restored. Keep those bytes mapped
        // until FS exits unless quiescence has been proved.
        if (tail_hooks_.entry_may_be_visible) return result;
        const Result unstaged = LayeredFs::removeStagedTail(ro_,
                                                            &staged_tail_);
        if (R_FAILED(unstaged)) return unstaged;
        const Result permission = ouncehenSetFsTextTailPermission(
            ro_, fs_process_, tail_page_address, Perm_X);
        return R_FAILED(permission) ? permission : result;
    }
    tail_installed_ = true;
    return 0;
}

u64 LayeredFsInstallation::residentEntry(ResidentEntry entry) const {
    return plan_.executable_destination + builtin_image_.entry(entry);
}

/// Fills the built-in image's slots: its data, the continuations of the FS
/// functions it hooks, and the FS functions it calls, from the plan of the
/// FS image that qualified.
bool LayeredFsInstallation::fillResidentSlots(u8* image,
                                              u64 root_address) const {
    const u64 text_base = plan_.image.text_base;
    const LayeredFs::FsPlan& plan = *plan_.image.plan;
    const LayeredFs::FsProfile& fs = plan.profile;
    struct SlotValue {
        ResidentSlot slot;
        u64 value;
    };
    const SlotValue values[] = {
        {ResidentSlot::Context, root_address},
        {ResidentSlot::SdFilesystem, plan_.sd_interface},
        {ResidentSlot::CodeFsBindings, plan_.codefs_binding_table},
        {ResidentSlot::FsFileRead, text_base + fs.file_read},
        {ResidentSlot::FsFileSize, text_base + fs.file_size},
        {ResidentSlot::FsFileRelease, text_base + fs.file_release},
        {ResidentSlot::FsFileAddReference, text_base + fs.file_add_reference},
        {ResidentSlot::FsDirectoryRelease, text_base + fs.directory_release},
        {ResidentSlot::FsBlockAllocate, text_base + fs.block_allocate},
        {ResidentSlot::FsBlockRelease, text_base + fs.block_release},
        {ResidentSlot::FsBlockManager, text_base + fs.block_manager},
    };
    for (const SlotValue& entry : values) {
        if (!entry.value ||
            !builtin_image_.setSlot(image, entry.slot, entry.value))
            return false;
    }

    // Continuations, in FsPlan::open_hooks and codefs_hooks order.
    const ResidentSlot open_continuations[] = {
        ResidentSlot::OpenCurrentContinuation,
        ResidentSlot::OpenProgramContinuation,
        ResidentSlot::OpenIndexedContinuation,
        ResidentSlot::RetireContinuation,
    };
    static_assert(sizeof(open_continuations) /
                  sizeof(open_continuations[0]) ==
                  LayeredFs::FsOpenHookCount);
    for (size_t index = 0; index < LayeredFs::FsOpenHookCount; index++) {
        if (!builtin_image_.setSlot(
                image, open_continuations[index],
                text_base + plan.open_hooks[index].continuation))
            return false;
    }
    const ResidentSlot code_continuations[] = {
        ResidentSlot::CodeFsGetTypeOriginal,
        ResidentSlot::CodeFsOpenFileOriginal,
        ResidentSlot::CodeFsOpenDirectoryOriginal,
        ResidentSlot::CodeFsMountOriginal,
        ResidentSlot::CodeFsReleaseOriginal,
        ResidentSlot::CodeFsDirectoryReadOriginal,
        ResidentSlot::CodeFsDirectoryCountOriginal,
        ResidentSlot::CodeFsDirectoryReleaseOriginal,
        ResidentSlot::CodeFsFileReadOriginal,
        ResidentSlot::CodeFsFileSizeOriginal,
        ResidentSlot::CodeFsFileReleaseOriginal,
    };
    static_assert(sizeof(code_continuations) /
                  sizeof(code_continuations[0]) ==
                  LayeredFs::CodeFsHookCount);
    for (size_t index = 0; index < LayeredFs::CodeFsHookCount; index++) {
        if (!builtin_image_.setSlot(
                image, code_continuations[index],
                text_base + plan.codefs_hooks[index].continuation))
            return false;
    }
    return true;
}

Result LayeredFsInstallation::stageMapped(Handle storage,
                                          s64 pointer_offset,
                                          s64 data_offset) {
    if (!tail_installed_ || mapped_stage_attempted_ ||
        storage == INVALID_HANDLE) return InvalidState;
    mapped_stage_attempted_ = true;

    MemoryInfo source = {};
    MemoryInfo control = {};
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.heap_source, &source));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.probe_control,
                                &control));
    if (source.type != MemType_Heap || source.perm != Perm_Rw || source.attr ||
        control.type != MemType_Heap || control.perm != Perm_Rw || control.attr)
        return InvalidState;

    const size_t resident_size = builtin_image_.size();

    static u8 image[BuiltinCodeSize];
    static u8 data[0x1000];
    static u8 observed[0x1000];
    const u64 text_base = plan_.image.text_base;
    const LayeredFs::FsPlan& fs = *plan_.image.plan;
    const u64 destination = plan_.executable_destination;
    const u64 data_address = plan_.heap_source + DataOffset;
    const u64 root_address = data_address + VersionRootOffset;
    __builtin_memset(image, 0, sizeof(image));
    __builtin_memset(data, 0, sizeof(data));
    __builtin_memcpy(image, layeredfs_builtin_image_start, resident_size);
    if (!builtin_image_.relocate(image, destination) ||
        !fillResidentSlots(image, root_address))
        return InvalidState;

    u64 romfs_size = 0;
    u8 signature[32] = {};
    if (!trigger_ || !trigger_->identity(&romfs_size, signature))
        return InvalidState;
    const LayeredFs::SingleOverlaySpec spec = {
        romfs_size, 0, signature, sizeof(signature), 0, signature, 1,
        0, 0, 0, 0, 0,
    };
    if (!LayeredFs::buildSingleOverlay(
        data, sizeof(data), data_address,
        text_base + fs.callable_original_read.entry,
        text_base + fs.callable_original_size.entry,
        residentEntry(ResidentEntry::MemoryRead), spec))
        return InvalidState;

    const u64 bindings_address = plan_.heap_source + StorageBindingsOffset;
    const auto bindings = reinterpret_cast<LayeredFs::StorageBindingTable*>(
        static_cast<uintptr_t>(bindings_address));
    __builtin_memcpy(data + offsetof(LayeredFs::ResidentContext, bindings),
                     &bindings, sizeof(bindings));
    const auto romfs_bindings =
        reinterpret_cast<LayeredFs::RomfsMountBindingTable*>(
            static_cast<uintptr_t>(plan_.romfs_binding_table));
    __builtin_memcpy(data + offsetof(LayeredFs::ResidentContext,
                                      romfs_mounts),
                     &romfs_bindings, sizeof(romfs_bindings));
    LayeredFs::ResidentRoot root = {};
    static_assert(sizeof(root) <= 0xfe0 - VersionRootOffset);
    root.active = reinterpret_cast<const LayeredFs::ResidentContext*>(
        static_cast<uintptr_t>(data_address));
    root.fallback = root.active;
    // Do not perform SD I/O in FS's RomFS open callback. The resident remains
    // forwarding-only until HEN can publish a prepared view for each title.
    root.result = LayeredFs::ResidentForwardingOnly;
    root.wrapper_vtable = text_base + fs.profile.storage_wrapper_vtable;
    root.program_backing_vtable =
        text_base + fs.profile.program_backing_vtable;
    __builtin_memcpy(data + VersionRootOffset, &root, sizeof(root));

    LayeredFsHeapChannel writer(storage, pointer_offset, data_offset);
    R_TRY(writer.begin());
    Result result = writer.write(data_address, data, sizeof(data));
    for (size_t offset = 0; R_SUCCEEDED(result) && offset < sizeof(image);
         offset += sizeof(observed)) {
        result = writer.write(plan_.heap_source + offset,
                              image + offset, sizeof(observed));
    }
    // The mapped self-test reads this from the control page.
    const u64 pinned = sd_pinned_ ? 1 : 0;
    if (R_SUCCEEDED(result))
        result = writer.write(plan_.probe_control, &pinned, sizeof(pinned));
    static const u8 zero[0x1000] = {};
    for (u64 offset = StorageBindingsOffset;
         R_SUCCEEDED(result) &&
         offset < RomfsBindingsOffset +
                  sizeof(LayeredFs::RomfsMountBindingTable);
         offset += sizeof(zero)) {
        result = writer.write(plan_.heap_source + offset,
                              zero, sizeof(zero));
    }
    if (R_SUCCEEDED(result)) {
        result = writer.read(data_address, observed, sizeof(data));
        if (R_SUCCEEDED(result) &&
            __builtin_memcmp(data, observed, sizeof(data)))
            result = InvalidState;
    }
    for (size_t offset = 0; R_SUCCEEDED(result) && offset < sizeof(image);
         offset += sizeof(observed)) {
        result = writer.read(plan_.heap_source + offset,
                             observed, sizeof(observed));
        if (R_SUCCEEDED(result) &&
            __builtin_memcmp(image + offset, observed, sizeof(observed)))
            result = InvalidState;
    }
    if (R_SUCCEEDED(result)) {
        result = writer.write(data_address + 0xff0,
                              &ReadyMarker, sizeof(ReadyMarker));
    }
    const Result restore = writer.restore();
    if (R_FAILED(restore)) {
        memory_channel_safe_ = false;
        return restore;
    }
    if (R_FAILED(result)) return result;
    mapped_staged_ = true;
    return 0;
}

Result LayeredFsInstallation::mapResident(Handle storage,
                                          s64 pointer_offset,
                                          s64 data_offset) {
    if (!mapped_staged_ || mapped_ || storage == INVALID_HANDLE)
        return InvalidState;
    LayeredFsHeapChannel reader(storage, pointer_offset, data_offset);
    R_TRY(reader.begin());
    u64 marker = 0;
    Result result = reader.read(plan_.heap_source + DataOffset + 0xff0,
                                &marker, sizeof(marker));
    const Result restore = reader.restore();
    if (R_FAILED(restore)) {
        memory_channel_safe_ = false;
        return restore;
    }
    if (R_FAILED(result)) return result;

    MemoryInfo source = {};
    MemoryInfo control = {};
    MemoryInfo destination = {};
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.heap_source,
                                &source));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.probe_control,
                                &control));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_,
                                plan_.executable_destination,
                                &destination));
    if (marker != PreparedMarker ||
        source.type != MemType_Heap || source.perm != Perm_Rw || source.attr ||
        control.type != MemType_Heap || control.perm != Perm_R || control.attr ||
        destination.type != MemType_Unmapped) return InvalidState;

    result = ouncehenMapFsCode(ro_, fs_process_, plan_.heap_source,
                               plan_.executable_destination, BuiltinCodeSize);
    if (R_FAILED(result)) return result;
    // A successful map locks the source pages and makes the alias RX. Never
    // rewrite them, including when later activation fails.
    mapped_ = true;
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_,
                                plan_.executable_destination,
                                &destination));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.heap_source,
                                &source));
    return destination.perm == Perm_Rx && source.perm == Perm_None
               ? 0 : InvalidState;
}

Result LayeredFsInstallation::verifyMapped(Handle storage,
                                           s64 pointer_offset,
                                           s64 data_offset) {
    if (!mapped_ || mapped_verified_ || storage == INVALID_HANDLE)
        return InvalidState;
    LayeredFsHeapChannel reader(storage, pointer_offset, data_offset);
    R_TRY(reader.begin());
    u64 marker = 0;
    Result result = reader.read(plan_.heap_source + DataOffset + 0xff0,
                                &marker, sizeof(marker));
    const Result restore = reader.restore();
    if (R_FAILED(restore)) {
        memory_channel_safe_ = false;
        return restore;
    }
    if (R_FAILED(result)) return result;

    MemoryInfo destination = {};
    MemoryInfo source = {};
    MemoryInfo control = {};
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_,
                                plan_.executable_destination,
                                &destination));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.heap_source,
                                &source));
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.probe_control,
                                &control));
    if (marker != DoneMarker || destination.perm != Perm_Rx ||
        source.perm != Perm_None || control.perm != Perm_Rw)
        return InvalidState;
    mapped_verified_ = true;
    return 0;
}

Result LayeredFsInstallation::activateForwarding() {
    if (!mapped_verified_ || forwarding_active_) return InvalidState;
    const LayeredFs::MappedEntryOffsets entries = {
        builtin_image_.entry(ResidentEntry::Read),
        builtin_image_.entry(ResidentEntry::Size),
        builtin_image_.entry(ResidentEntry::OpenCurrent),
        builtin_image_.entry(ResidentEntry::OpenProgram),
        builtin_image_.entry(ResidentEntry::OpenIndexed),
        builtin_image_.entry(ResidentEntry::Retire),
    };
    const u64 text_base = plan_.image.text_base;
    const LayeredFs::FsPlan& fs = *plan_.image.plan;
    const u64 mapped_base = plan_.executable_destination;
    Result result = LayeredFs::switchToMappedHooks(
        ro_, fs_process_, fs, text_base, mapped_base, entries,
        &tail_hooks_, &mapped_hooks_);
    if (R_FAILED(result)) return result;

    result = LayeredFs::installOpenHooks(
        ro_, fs_process_, fs, text_base, mapped_base, entries, &open_hooks_);
    if (R_FAILED(result)) {
        const Result restore = LayeredFs::removeMappedEntryHooks(
            ro_, &mapped_hooks_);
        return R_FAILED(restore) ? restore : result;
    }

    // In FsPlan::codefs_hooks order.
    const ResidentEntry codefs_entry_names[] = {
        ResidentEntry::CodeFsGetType, ResidentEntry::CodeFsOpenFile,
        ResidentEntry::CodeFsOpenDirectory, ResidentEntry::CodeFsMount,
        ResidentEntry::CodeFsRelease, ResidentEntry::CodeFsDirectoryRead,
        ResidentEntry::CodeFsDirectoryCount,
        ResidentEntry::CodeFsDirectoryRelease, ResidentEntry::CodeFsFileRead,
        ResidentEntry::CodeFsFileSize, ResidentEntry::CodeFsFileRelease,
    };
    u64 codefs_entries[LayeredFs::CodeFsHookCount] = {};
    static_assert(sizeof(codefs_entry_names) /
                  sizeof(codefs_entry_names[0]) == LayeredFs::CodeFsHookCount);
    for (size_t index = 0; index < LayeredFs::CodeFsHookCount; index++)
        codefs_entries[index] = residentEntry(codefs_entry_names[index]);
    static_assert(sizeof(codefs_entries) / sizeof(codefs_entries[0]) ==
                  LayeredFs::CodeFsHookCount);
    result = LayeredFs::installCodeFsHooks(
        ro_, fs_process_, fs, text_base, codefs_entries, &codefs_hooks_);
    if (R_FAILED(result)) {
        const Result open_restore = LayeredFs::removeOpenEntryHooks(
            ro_, &open_hooks_);
        if (R_FAILED(open_restore)) return open_restore;
        const Result mapped_restore = LayeredFs::removeMappedEntryHooks(
            ro_, &mapped_hooks_);
        return R_FAILED(mapped_restore) ? mapped_restore : result;
    }
    forwarding_active_ = true;
    current_context_address_ = plan_.heap_source + DataOffset;
    return 0;
}

Result LayeredFsInstallation::restoreNativeEntries() {
    if (!tail_attempted_) return 0;
    if (!ro_) return InvalidState;
    if (codefs_hooks_.count >= LayeredFs::CodeFsStagingPatchCount)
        R_TRY(LayeredFs::removeCodeFsEntryHooks(ro_, &codefs_hooks_));
    if (open_hooks_.count >= 12)
        R_TRY(LayeredFs::removeOpenEntryHooks(ro_, &open_hooks_));
    if (mapped_hooks_.count >= 4)
        R_TRY(LayeredFs::removeMappedEntryHooks(ro_, &mapped_hooks_));
    if (tail_hooks_.count >= 8)
        R_TRY(LayeredFs::removeEntryHooks(ro_, &tail_hooks_));
    forwarding_active_ = false;
    tail_installed_ = false;
    return 0;
}

/// Reuses the SD filesystem object that an earlier HEN pinned, so that a
/// reload does not pin another one for the rest of the boot.
void LayeredFsInstallation::adoptPinnedSdFilesystem() {
    const u64 interface = carry_.sd_interface;
    if (carry_.state != HenLayeredFsCarryState_Reusable || interface < 8 ||
        (interface & 7)) return;
    u64 vtables[2] = {};
    const LayeredFs::FsProfile& profile = plan_.image.plan->profile;
    if (R_SUCCEEDED(ouncehenReadFsHeap(ro_, fs_process_, interface - 8,
                                       vtables, sizeof(vtables))) &&
        vtables[0] == plan_.image.text_base + profile.sd_vtable &&
        vtables[1] == plan_.image.text_base + profile.sd_interface_vtable) {
        plan_.sd_interface = interface;
        sd_pinned_ = true;
    }
}

Result LayeredFsInstallation::clearReusedRegion(Handle storage,
                                                s64 pointer_offset,
                                                s64 data_offset) {
    if (!prepared_ || tail_attempted_) return InvalidState;
    if (!reuses_region_) return 0;
    static const u8 zero[0x1000] = {};
    LayeredFsHeapChannel writer(storage, pointer_offset, data_offset);
    R_TRY(writer.begin());
    const Result result = writer.write(plan_.heap_source + DataOffset,
                                       zero, sizeof(zero));
    const Result restore = writer.restore();
    if (R_FAILED(restore)) memory_channel_safe_ = false;
    return R_FAILED(result) ? result : restore;
}

/// Whether no code mount, directory or virtual file is bound in FS. Their
/// release hooks must still be in place when the last one closes.
Result LayeredFsInstallation::codeFsIdle(Handle storage, s64 pointer_offset,
                                         s64 data_offset, bool* idle) {
    using Table = LayeredFs::CodeFsBindingTable;
    *idle = false;
    LayeredFsHeapChannel reader(storage, pointer_offset, data_offset);
    R_TRY(reader.begin());
    u32 busy = 0;
    const auto add = [&](u64 offset) -> Result {
        u32 state = 0;
        const Result rc = reader.read(plan_.codefs_binding_table + offset,
                                      &state, sizeof(state));
        busy |= state;
        return rc;
    };
    Result result = 0;
    for (size_t i = 0; i < LayeredFs::CodeFsBindingCapacity &&
                       R_SUCCEEDED(result); i++)
        result = add(offsetof(Table, slots) +
                     i * sizeof(LayeredFs::CodeFsBinding) +
                     offsetof(LayeredFs::CodeFsBinding, state));
    for (size_t i = 0; i < LayeredFs::CodeFsDirectoryCapacity &&
                       R_SUCCEEDED(result); i++)
        result = add(offsetof(Table, directories) +
                     i * sizeof(LayeredFs::CodeFsDirectoryBinding) +
                     offsetof(LayeredFs::CodeFsDirectoryBinding, state));
    for (size_t i = 0; i < LayeredFs::CodeFsFileCapacity &&
                       R_SUCCEEDED(result); i++)
        result = add(offsetof(Table, files) +
                     i * sizeof(LayeredFs::CodeFsFileBinding) +
                     offsetof(LayeredFs::CodeFsFileBinding, state));
    const Result restore = reader.restore();
    if (R_FAILED(restore)) {
        memory_channel_safe_ = false;
        return restore;
    }
    *idle = R_SUCCEEDED(result) && !busy;
    return result;
}

/// Waits until no FS worker can return into the resident. The counters must
/// stay at zero for a while: a worker runs a few instructions before it
/// counts itself and after it stops. active_entries has every entry;
/// in_flight only the RomFS ones, for a shorter time.
Result LayeredFsInstallation::waitForWorkers(Handle storage,
                                             s64 pointer_offset,
                                             s64 data_offset) {
    constexpr u64 PollNs = 50000000;
    constexpr unsigned MaximumPolls = 200;
    constexpr unsigned QuietPolls = 20;
    const u64 in_flight_address = plan_.heap_source + DataOffset +
        VersionRootOffset + offsetof(LayeredFs::ResidentRoot, in_flight);
    unsigned quiet = 0;
    for (unsigned poll = 0; poll < MaximumPolls; poll++) {
        svcSleepThread(PollNs);
        u64 romfs = 0;
        u64 codefs = 0;
        LayeredFsHeapChannel reader(storage, pointer_offset, data_offset);
        R_TRY(reader.begin());
        Result result = reader.read(in_flight_address, &romfs, sizeof(romfs));
        if (R_SUCCEEDED(result))
            result = reader.read(
                plan_.codefs_binding_table +
                    offsetof(LayeredFs::CodeFsBindingTable, active_entries),
                &codefs, sizeof(codefs));
        const Result restore = reader.restore();
        if (R_FAILED(restore)) {
            memory_channel_safe_ = false;
            return restore;
        }
        R_TRY(result);
        quiet = romfs || codefs ? 0 : quiet + 1;
        if (quiet == QuietPolls) return 0;
    }
    return KERNELRESULT(TimedOut);
}

/// Puts FS's text back as it was before installTail().
Result LayeredFsInstallation::removeStagedCode() {
    const auto remove = [this](OuncehenCodePatch* patches,
                               unsigned* count) -> Result {
        while (*count) {
            OuncehenCodePatch& patch = patches[*count - 1];
            if (patch.active) R_TRY(ouncehenRemoveFsCodePatch(ro_, &patch));
            (*count)--;
        }
        return 0;
    };
    R_TRY(remove(codefs_hooks_.patches, &codefs_hooks_.count));
    R_TRY(remove(open_hooks_.patches, &open_hooks_.count));
    R_TRY(remove(mapped_hooks_.patches, &mapped_hooks_.count));
    R_TRY(LayeredFs::removeStagingHooks(ro_, &tail_hooks_));
    R_TRY(LayeredFs::removeStagedTail(ro_, &staged_tail_));
    return ouncehenSetFsTextTailPermission(
        ro_, fs_process_,
        plan_.image.text_base + plan_.image.plan->text_size - 0x1000, Perm_X);
}

Result LayeredFsInstallation::uninstall(Handle storage, s64 pointer_offset,
                                        s64 data_offset,
                                        HenLayeredFsCarry* carry,
                                        bool* changed) {
    *changed = false;
    *carry = carry_;
    // Preparing changes nothing in FS.
    if (!tail_attempted_) return 0;
    if (!memory_channel_safe_) return InvalidState;
    *carry = {};
    carry->state = HenLayeredFsCarryState_Unusable;
    // An installation that stopped halfway has no counters that could prove
    // its code idle. It stays as it is.
    if (!forwarding_active_) return 0;

    bool idle = false;
    R_TRY(codeFsIdle(storage, pointer_offset, data_offset, &idle));
    if (!idle) return KAIHEN_RESULT_PLUGIN_BUSY;

    *changed = true;
    R_TRY(restoreNativeEntries());
    R_TRY(waitForWorkers(storage, pointer_offset, data_offset));
    R_TRY(removeStagedCode());
    R_TRY(ouncehenUnmapFsCode(ro_, fs_process_, plan_.heap_source,
                              plan_.executable_destination, BuiltinCodeSize));
    mapped_ = false;

    // The next HEN may lay the region out differently: all of it must be
    // ordinary heap again.
    MemoryInfo region = {};
    R_TRY(ouncehenQueryFsMemory(ro_, fs_process_, plan_.heap_source, &region));
    if (region.type != MemType_Heap || region.perm != Perm_Rw || region.attr ||
        region.addr > plan_.heap_source ||
        region.addr + region.size < plan_.heap_source + region_size_)
        return InvalidState;
    carry->state = HenLayeredFsCarryState_Reusable;
    carry->region_base = plan_.heap_source;
    carry->region_size = region_size_;
    carry->sd_interface = plan_.sd_interface;
    // Views that could not be retired first: nothing reads them any more.
    for (const LayeredFsSnapshot* view = versions_; view; view = view->next)
        deleteCacheFile(view->cache_path);
    return 0;
}

Result LayeredFsInstallation::pulse() {
    if (!tail_installed_ || !trigger_) return InvalidState;
    return trigger_->pulse();
}

const LayeredFsInstallPlan* LayeredFsInstallation::plan() const {
    return prepared_ ? &plan_ : nullptr;
}

bool LayeredFsInstallation::tailInstalled() const {
    return tail_installed_;
}

bool LayeredFsInstallation::mappedStaged() const {
    return mapped_staged_;
}

bool LayeredFsInstallation::mappedVerified() const {
    return mapped_verified_;
}

bool LayeredFsInstallation::forwardingActive() const {
    return forwarding_active_;
}

bool LayeredFsInstallation::memoryChannelSafe() const {
    return memory_channel_safe_;
}

u64 LayeredFsInstallation::prepareStep() const {
    if (prepare_step_ == LayeredFsPrepareStep::QualifyImage)
        return static_cast<u64>(image_step_);
    return static_cast<u64>(prepare_step_);
}
