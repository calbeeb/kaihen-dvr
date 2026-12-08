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

#include <switch.h>
#include <switch/arm/counter.h>
#include "application_launch_hook.hpp"

namespace {

constexpr Result ProcessNotFound = MAKERESULT(15, 1);
constexpr Result ProcessAlreadyStarted = MAKERESULT(15, 2);
constexpr u64 RegistrationRetryNs = 1000000000;
constexpr u64 ReleaseRetryNs = 50000000;
constexpr u32 ReleaseAttempts = 100;

} // namespace

ApplicationLaunchHook::~ApplicationLaunchHook() {
    release();
}

/// eventWait would clear the event, and step() would miss the launch.
bool ApplicationLaunchHook::launchArrived() const {
    return holdingLaunch() || (state_ == State::WaitingForEvent &&
        R_SUCCEEDED(svcWaitSynchronizationSingle(event_.revent, 0)));
}

/// An application that PM holds must be started before this process exits.
/// One can arrive until the registration is gone, so the event is checked
/// after that.
void ApplicationLaunchHook::release() {
    if (state_ == State::Unregistered) return;
    pmdmntClearHook(2);
    if (state_ == State::WaitingForEvent && R_SUCCEEDED(eventWait(&event_, 0)))
        state_ = State::WaitingForProcessId;
    for (u32 attempt = 0; holdingLaunch() && attempt < ReleaseAttempts; attempt++) {
        if (attempt) svcSleepThread(ReleaseRetryNs);
        u64 process_id = 0;
        if (state_ == State::WaitingForProcessId &&
            R_SUCCEEDED(pmdmntGetApplicationProcessId(&process_id)) && process_id) {
            status_.process_id = process_id;
            state_ = State::ResumePending;
        }
        if (state_ == State::ResumePending) {
            status_.resume_result = pmdmntStartProcess(status_.process_id);
            // PM no longer holds it in either of the other cases.
            if (R_SUCCEEDED(status_.resume_result) ||
                status_.resume_result == ProcessNotFound ||
                status_.resume_result == ProcessAlreadyStarted) break;
        }
    }
    eventClose(&event_);
    state_ = State::Unregistered;
}

HenApplicationLaunchStatus ApplicationLaunchHook::status() const {
    return status_;
}

bool ApplicationLaunchHook::active() const {
    return state_ != State::Unregistered;
}

bool ApplicationLaunchHook::readyToResume() const {
    return state_ == State::ResumePending;
}

bool ApplicationLaunchHook::holdingLaunch() const {
    return state_ == State::WaitingForProcessId ||
        state_ == State::ResumePending;
}

void ApplicationLaunchHook::finishStartedElsewhere(u64 process_id,
                                                   Result start_result) {
    if (!holdingLaunch()) return;
    if (!status_.process_id) status_.process_id = process_id;
    status_.resume_result = start_result;
    if (R_SUCCEEDED(start_result)) status_.resumed_count++;
    finishLaunch();
}

void ApplicationLaunchHook::recordOverlay(u32 stage, Result result,
                                          u32 files, bool published) {
    status_.overlay_stage = stage;
    status_.overlay_result = result;
    status_.overlay_files = files;
    if (published) status_.overlay_published++;
}

void ApplicationLaunchHook::recordOverlayRoute(u32 route) {
    status_.overlay_route = route;
}

void ApplicationLaunchHook::registerHook() {
    const u64 now = armGetSystemTick();
    if (now < next_registration_tick_) return;

    // The borrowed monitor session is installed by GameArm::openPackage.
    Service* monitor = pmdmntGetServiceSession();
    if (!serviceIsActive(monitor)) return;

    status_.hook_result = pmdmntHookToCreateApplicationProcess(&event_);
    if (R_SUCCEEDED(status_.hook_result)) {
        state_ = State::WaitingForEvent;
    } else {
        next_registration_tick_ = now + armNsToTicks(RegistrationRetryNs);
    }
}

void ApplicationLaunchHook::finishLaunch() {
    if (!status_.program_id) {
        u64 program_id = 0;
        if (R_SUCCEEDED(pmdmntGetProgramId(&program_id, status_.process_id)))
            status_.program_id = program_id;
    }
    eventClose(&event_);
    state_ = State::Unregistered;
    next_registration_tick_ = 0;
}

void ApplicationLaunchHook::step(bool allow_resume) {
    switch (state_) {
    case State::Unregistered:
        registerHook();
        return;
    case State::WaitingForEvent: {
        const Result result = eventWait(&event_, 0);
        if (result == KERNELRESULT(TimedOut)) return;
        if (R_FAILED(result)) {
            status_.hook_result = result;
            pmdmntClearHook(2);
            eventClose(&event_);
            state_ = State::Unregistered;
            return;
        }
        status_.observed_count++;
        status_.process_id = 0;
        status_.program_id = 0;
        status_.overlay_stage = 0;
        status_.overlay_result = 0;
        status_.overlay_files = 0;
        status_.overlay_route = 0;
        state_ = State::WaitingForProcessId;
        return;
    }
    case State::WaitingForProcessId: {
        u64 process_id = 0;
        const Result result = pmdmntGetApplicationProcessId(&process_id);
        if (R_FAILED(result) || !process_id) {
            status_.resume_result = R_FAILED(result) ? result : ProcessNotFound;
            return;
        }
        status_.process_id = process_id;
        // The pre-start title ID selects the SD catalog for this launch.
        // A failed lookup must never prevent StartProcess.
        u64 program_id = 0;
        if (R_SUCCEEDED(pmdmntGetProgramId(&program_id, process_id)))
            status_.program_id = program_id;
        state_ = State::ResumePending;
        return;
    }
    case State::ResumePending:
        if (!allow_resume) return;
        status_.resume_result = pmdmntStartProcess(status_.process_id);
        if (R_SUCCEEDED(status_.resume_result)) {
            status_.resumed_count++;
            finishLaunch();
        }
        return;
    }
}
