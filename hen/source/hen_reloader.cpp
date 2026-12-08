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

#include "hen_reloader.hpp"
#include "ro_reloader.hpp"
#include "../../common/control.h"
#include "../../common/result.hpp"
#include "../../libkaihen/source/cmif_server.hpp"

namespace {

/// PM's result when no application runs.
constexpr Result ProcessNotFound = MAKERESULT(15, 1);
constexpr size_t StackSize = 0x8000;
constexpr int ThreadPriority = 0x2C;
constexpr u32 ParkAttempts = 3;
/// Loader may still be closing the last program's code mounts.
constexpr u32 RemoveAttempts = 10;
constexpr u64 RemoveRetryNs = 300000000;
constexpr u32 ConnectAttempts = 5;
constexpr u64 ConnectRetryNs = 100000000;

} // namespace

bool otherApplicationRuns(u64 allowed_process) {
    u64 process = 0;
    const Result rc = pmdmntGetApplicationProcessId(&process);
    return rc != ProcessNotFound &&
        (R_FAILED(rc) || (process && process != allowed_process));
}

Result HenReloader::begin(const Request& request) {
    request_ = request;
    replaced_ = false;
    finished_.store(false, std::memory_order_relaxed);
    cancelled_.store(false);
    committed_.store(false);
    mark(HenReloadStage_None);
    Result rc = threadCreate(&thread_, threadMain, this, nullptr, StackSize, ThreadPriority, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&thread_);
        if (R_FAILED(rc)) threadClose(&thread_);
    }
    if (R_FAILED(rc)) {
        ounce::closeHandle(&request_.own_session);
        return rc;
    }
    busy_ = true;
    return 0;
}

bool HenReloader::cancel() {
    cancelled_.store(true);
    return !committed_.load();
}

Result HenReloader::checkCancelled() const {
    return cancelled_.load() ? KERNELRESULT(Cancelled) : 0;
}

bool HenReloader::takeOutcome(Result* result, bool* replaced) {
    if (!busy_ || !finished_.load(std::memory_order_acquire)) return false;
    threadWaitForExit(&thread_);
    threadClose(&thread_);
    busy_ = false;
    *result = result_;
    *replaced = replaced_;
    return true;
}

void HenReloader::threadMain(void* argument) {
    auto* self = static_cast<HenReloader*>(argument);
    self->result_ = self->run();
    ounce::closeHandle(&self->request_.own_session);
    self->finished_.store(true, std::memory_order_release);
}

/// The same messages as the bootstrap's, after the one that keeps the new
/// HEN from using any of it while this one lives. Every handle is copied.
Result HenReloader::handOver(void* context, Service* hen) {
    auto* self = static_cast<HenReloader*>(context);
    self->mark(HenReloadStage_HandOver);
    R_TRY(self->checkCancelled());
    HenStatus status = {};
    R_TRY(henGetStatus(hen, &status));
    R_TRY(status.initialization_result);
    const HenReloadBegin begin = {HenReloadVersion, 0, self->request_.own_process};
    R_TRY(henBeginReload(hen, &begin));
    R_TRY(henAdoptReloadClient(hen, self->request_.client_session,
                               self->request_.client_process_handle));
    R_TRY(henAdoptFilesystemRoot(hen, self->request_.fs_root));
    R_TRY(henAdoptServiceManager(hen, self->request_.sm_session));
    R_TRY(henReleaseControlPort(hen));
    return self->game_.handOver(hen);
}

/// Holds Loader's requests while LayeredFS leaves FS, so that no program is
/// loaded half with mods and half without. PM can wait for Loader then, so
/// nothing here asks it.
Result HenReloader::removeLayeredFs(HenLayeredFsCarry* carry, bool* changed) {
    GameMemory memory(game_.memoryChannel(), game_.readerSession(),
                      game_.filesystemProcessHandle());
    R_TRY(memory.begin());
    Result rc = 0;
    for (u32 attempt = 0; attempt < ParkAttempts; attempt++) {
        GameGate gate(memory, game_.gateConfig());
        rc = gate.park();
        const bool parked = R_SUCCEEDED(rc);
        if (parked) {
            rc = layeredfs_.launchArrived() ? KAIHEN_RESULT_PLUGIN_BUSY
                                            : layeredfs_.remove(carry, changed);
        }
        launcher_.restoreGate(gate);
        if (parked) break;
    }
    return rc;
}

Result HenReloader::run() {
    mark(HenReloadStage_CheckRo);
    R_TRY(connectRoToHen(sm_proxy_, request_.own_session));
    R_TRY(checkCancelled());

    mark(HenReloadStage_StartProcess);
    u64 process = 0;
    Handle session = INVALID_HANDLE;
    R_TRY(launcher_.startHen(handOver, this, &process, &session));

    HenReloadFinish finish = {};
    finish.reload_count = request_.reload_count;
    bool changed = false;
    Result rc = 0;
    for (u32 attempt = 0; attempt < RemoveAttempts; attempt++) {
        if (attempt) svcSleepThread(RemoveRetryNs);
        mark(HenReloadStage_CheckIdle);
        rc = otherApplicationRuns(request_.client_process) ? KAIHEN_RESULT_PLUGIN_BUSY : 0;
        if (R_FAILED(rc)) break;
        mark(HenReloadStage_LayeredFs);
        layeredfs_.retireViews();
        committed_.store(true);
        rc = checkCancelled();
        if (R_FAILED(rc)) break;
        rc = removeLayeredFs(&finish.layeredfs, &changed);
        if (R_SUCCEEDED(rc) || changed || layeredfs_.launchArrived()) break;
        committed_.store(false);
    }
    if (R_FAILED(rc) && !changed) {
        // One that PM will not end stays idle: it waits for this one's exit.
        launcher_.endProcess(process);
        svcCloseHandle(session);
        return rc;
    }

    // From here the new HEN takes over, whatever fails.
    replaced_ = true;
    Result first = rc;
    const auto note = [&first](Result result) {
        if (R_SUCCEEDED(first)) first = result;
    };
    layeredfs_.releaseLaunches();
    mark(HenReloadStage_Plugins);
    note(launcher_.stopPlugins(request_.plugins, request_.plugin_count,
                               request_.own_process, process));

    mark(HenReloadStage_SwitchRo);
    for (u32 attempt = 0; attempt < ConnectAttempts; attempt++) {
        if (attempt) svcSleepThread(ConnectRetryNs);
        rc = connectRoToHen(sm_proxy_, session);
        if (R_SUCCEEDED(rc)) break;
    }
    note(rc);

    mark(HenReloadStage_Finish);
    finish.result = first;
    Service hen = {};
    serviceCreate(&hen, session);
    note(henFinishReload(&hen, &finish));
    // RO holds the same session: a CMIF Close would end it for RO too.
    svcCloseHandle(session);
    return first;
}
