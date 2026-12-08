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

#include <switch/arm/counter.h>
#include "ro_reloader.hpp"
#include "../../common/result.hpp"
#include "../../libkaihen/source/cmif_server.hpp"

namespace {

/// RO's command that gives it a session with HEN (RoCmd_ProvisionHenControl).
constexpr u32 RoProvisionHenControl = 65001;
/// RO's program ID without its top byte, which differs between consoles'
/// system programs (01 on Switch, 04 on Switch 2).
constexpr u64 RoProgram = 0x37;
constexpr u64 ProgramMask = 0x00ffffffffffffff;
constexpr Result RoNotFound = MAKERESULT(Module_Libnx, LibnxError_NotFound);
constexpr size_t StackSize = 0x8000;
constexpr int ThreadPriority = 0x2C;
/// A new RO that cannot run has ended by then.
constexpr u64 SettleNs = 500000000;
constexpr u32 ConnectAttempts = 50;
constexpr u32 KeepAttempts = 5;
constexpr u64 ConnectRetryNs = 100000000;
constexpr u64 ConnectNs = 15000000000;

} // namespace

Result connectRoToHen(SmProxy& sm_proxy, Handle hen_session) {
    Handle handle = INVALID_HANDLE;
    R_TRY(sm_proxy.openService("ldr:ro", &handle));
    Service ro = {};
    serviceCreate(&ro, handle);
    const u64 pid_placeholder = 0;
    u64 hen_process = 0;
    const Result rc = serviceDispatchInOut(
        &ro, RoProvisionHenControl, pid_placeholder, hen_process,
        .in_send_pid = true,
        .in_num_handles = 1,
        .in_handles = {hen_session},
    );
    serviceClose(&ro);
    return rc;
}

Result RoReloader::begin(u64 own_process, Handle hen_session, bool replace) {
    own_process_ = own_process;
    hen_session_ = hen_session;
    replace_ = replace;
    outcome_ = {};
    finished_.store(false, std::memory_order_relaxed);
    connect_deadline_.store(0, std::memory_order_relaxed);
    Result rc = threadCreate(&thread_, threadMain, this, nullptr, StackSize, ThreadPriority, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&thread_);
        if (R_FAILED(rc)) threadClose(&thread_);
    }
    if (R_FAILED(rc)) {
        ounce::closeHandle(&hen_session_);
        return rc;
    }
    busy_ = true;
    return 0;
}

bool RoReloader::takeOutcome(Outcome* out) {
    if (!busy_ || !finished_.load(std::memory_order_acquire)) return false;
    threadWaitForExit(&thread_);
    threadClose(&thread_);
    busy_ = false;
    *out = outcome_;
    return true;
}

bool RoReloader::stuck() const {
    const u64 deadline = connect_deadline_.load(std::memory_order_relaxed);
    return busy_ && deadline && armGetSystemTick() > deadline &&
        !finished_.load(std::memory_order_acquire);
}

void RoReloader::threadMain(void* argument) {
    auto* self = static_cast<RoReloader*>(argument);
    self->outcome_.result = self->run();
    // RO holds the same session: a CMIF Close would end it for RO too.
    ounce::closeHandle(&self->hen_session_);
    self->finished_.store(true, std::memory_order_release);
}

/// Finds RO's program. RO started before this HEN, so its process ID is
/// lower.
Result RoReloader::findRunning(u64* out_program) {
    *out_program = 0;
    for (u64 process = 1; process < own_process_; process++) {
        u64 program = 0;
        if (R_FAILED(pmdmntGetProgramId(&program, process)) ||
            (program & ProgramMask) != RoProgram) {
            continue;
        }
        R_UNLESS(!*out_program || *out_program == program, RoNotFound);
        *out_program = program;
    }
    R_UNLESS(*out_program, RoNotFound);
    return 0;
}

/// Ends every RO from before this HEN. One that an earlier reload could not
/// end would otherwise take the services.
Result RoReloader::endRunning(u64 program, bool* out_ended) {
    *out_ended = false;
    for (u64 process = 1; process < own_process_; process++) {
        u64 running = 0;
        if (R_FAILED(pmdmntGetProgramId(&running, process)) || running != program) continue;
        R_TRY(launcher_.endProcess(process));
        *out_ended = true;
    }
    return 0;
}

/// Gives the new RO its session with HEN, and HEN its session with RO. SM can
/// still have the old RO's services for a moment, so that a try fails.
Result RoReloader::connect() {
    Result rc = 0;
    for (u32 attempt = 0; attempt < ConnectAttempts; attempt++) {
        if (attempt) svcSleepThread(ConnectRetryNs);
        rc = connectRoToHen(sm_proxy_, hen_session_);
        if (R_SUCCEEDED(rc)) break;
    }
    R_TRY(rc);
    Handle reader = INVALID_HANDLE;
    for (u32 attempt = 0; attempt < ConnectAttempts; attempt++) {
        if (attempt) svcSleepThread(ConnectRetryNs);
        rc = sm_proxy_.openService("ro:dmnt", &reader);
        if (R_SUCCEEDED(rc)) break;
    }
    R_TRY(rc);
    return game_.replaceReaderSession(reader);
}

/// The old HEN may not have pointed RO at this one.
Result RoReloader::keepRunning() {
    Result rc = 0;
    for (u32 attempt = 0; attempt < KeepAttempts; attempt++) {
        if (attempt) svcSleepThread(ConnectRetryNs);
        rc = connectRoToHen(sm_proxy_, hen_session_);
        if (R_SUCCEEDED(rc)) break;
    }
    return rc;
}

Result RoReloader::run() {
    if (!replace_) return keepRunning();
    const Result rc = replaceRunning();
    if (!outcome_.new_process) keepRunning();
    return rc;
}

Result RoReloader::replaceRunning() {
    u64 program = 0;
    R_TRY(findRunning(&program));
    u64 process = 0;
    R_TRY(launcher_.startRo(program, &process));
    svcSleepThread(SettleNs);
    R_UNLESS(launcher_.processExists(process), KAIHEN_RESULT_PLUGIN_EXITED);

    bool ended = false;
    Result rc = endRunning(program, &ended);
    if (R_FAILED(rc) && !ended) {
        launcher_.endProcess(process);
        return rc;
    }
    outcome_.new_process = process;
    connect_deadline_.store(armGetSystemTick() + armNsToTicks(ConnectNs),
                            std::memory_order_relaxed);
    const Result connected = connect();
    outcome_.lost = R_FAILED(connected);
    return R_FAILED(connected) ? connected : rc;
}
