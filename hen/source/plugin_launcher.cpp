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

#include <cstdio>
#include <cstring>
#include <new>
#include <switch/arm/counter.h>
#include "plugin_launcher.hpp"
#include "plugin_image.hpp"
#include "../../common/code_mount_request.hpp"
#include "../../common/result.hpp"
#include "../../common/sd_writer.hpp"
#include "../../libkaihen/source/cmif_server.hpp"
#include "../../libkaihen/source/plugin_startup.h"

namespace {

constexpr Result UnexpectedState = MAKERESULT(Module_Libnx, LibnxError_BadInput);
/// PM's result for a process ID that no process has.
constexpr Result ProcessNotFound = MAKERESULT(15, 1);
/// PM's result for StartProcess on a process that runs already.
constexpr Result ProcessAlreadyStarted = MAKERESULT(15, 2);
/// The service space that plugins register mig:usr in.
constexpr u32 MigrationServiceSpace = 1;
/// The content attributes of HEN's program, as the bootstrap reads it.
constexpr u8 ProgramAttributes = 1;

constexpr size_t ActionStackSize = 0x8000;
constexpr size_t CallStackSize = 0x4000;
constexpr int ThreadPriority = 0x2C;

constexpr u64 PollNs = 1000000;
constexpr u64 ProcessPollNs = 20000000;
constexpr u64 ExitNs = 5000000000;          ///< For the plugin to exit, before the caller is told.
constexpr u64 TerminateNs = 5000000000;     ///< For PM to drop a terminated process.
constexpr u64 LaunchNs = 15000000000;       ///< For Loader's two code mounts.
constexpr u64 HandoffNs = 8000000000;       ///< For the plugin to take its handles.
constexpr u64 ReadyNs = 5000000000;         ///< As the bootstrap waits for the ready event.
constexpr u32 AbandonPolls = 100;           ///< For a hung handoff to end, at ProcessPollNs.
constexpr u32 ParkAttempts = 3;

class Deadline {
  public:
    explicit Deadline(u64 ns) : tick_(armGetSystemTick() + armNsToTicks(ns)) {}
    bool passed() const { return armGetSystemTick() >= tick_; }

  private:
    u64 tick_;
};

Result startThread(Thread* thread, ThreadFunc entry, void* argument, size_t stack_size) {
    Result rc = threadCreate(thread, entry, argument, nullptr, stack_size, ThreadPriority, -2);
    if (R_FAILED(rc)) return rc;
    rc = threadStart(thread);
    if (R_FAILED(rc)) threadClose(thread);
    return rc;
}

void joinThread(Thread* thread) {
    threadWaitForExit(thread);
    threadClose(thread);
}

} // namespace

/// A request to exit on a plugin's control session. It outlives the action
/// when the plugin does not answer: only the plugin's exit ends it then.
struct PluginLauncher::ExitRequestCall {
    u64 process = 0;
    Handle control = INVALID_HANDLE;
    /// Nothing else closes the control session: the kernel could give its
    /// handle to another session while the thread still uses it.
    bool owns_control = false;
    Result result = 0;
    std::atomic<bool> finished{false};
    Thread thread = {};
    ExitRequestCall* next = nullptr;
};

/// PM's LaunchProgram, which returns only after Loader's code mounts.
struct PluginLauncher::LaunchCall {
    u64 program_id = 0;
    u64 process = 0;
    Result result = 0;
    std::atomic<bool> finished{false};
    Thread thread = {};
};

/// The lookup of the plugin's mig:usr and the handoff on it. SM holds the
/// lookup until some process registers the name.
struct PluginLauncher::HandoffCall {
    PluginLauncher* launcher = nullptr;
    /// Uses the session. On success it may take it by clearing it.
    Result (*transfer)(HandoffCall& call) = nullptr;
    HandOverHen hand_over = nullptr;
    void* context = nullptr;
    Handle session = INVALID_HANDLE;
    Handle hen_session = INVALID_HANDLE;
    Result result = 0;
    Handle release = INVALID_HANDLE;
    Handle ready = INVALID_HANDLE;
    Handle control = INVALID_HANDLE;
    std::atomic<bool> abandoned{false};
    std::atomic<bool> looked_up{false};
    std::atomic<bool> finished{false};
    Thread thread = {};
};

PluginLauncher::~PluginLauncher() {
    if (!busy_) return;
    joinThread(&thread_);
    ounce::closeHandle(&outcome_.request.old_control);
    ounce::closeHandle(&outcome_.new_control);
}

Result PluginLauncher::begin(const Request& request) {
    R_UNLESS(!busy_, MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized));
    R_UNLESS(fs_root_ != INVALID_HANDLE && sm_session_ != INVALID_HANDLE,
             MAKERESULT(Module_Libnx, LibnxError_NotInitialized));
    outcome_ = {};
    outcome_.request = request;
    outcome_.closing = request.old_closing;
    outcome_.new_control = INVALID_HANDLE;
    finished_.store(false, std::memory_order_relaxed);
    mark(HenPluginStage_None);
    R_TRY(startThread(&thread_, threadMain, this, ActionStackSize));
    busy_ = true;
    return 0;
}

bool PluginLauncher::takeOutcome(Outcome* out) {
    if (!busy_ || !finished_.load(std::memory_order_acquire)) return false;
    joinThread(&thread_);
    busy_ = false;
    *out = outcome_;
    return true;
}

void PluginLauncher::threadMain(void* argument) {
    auto* self = static_cast<PluginLauncher*>(argument);
    self->outcome_.result = self->run();
    self->finished_.store(true, std::memory_order_release);
}

/// Everything that can fail without touching the running plugin comes first,
/// so that a bad file leaves the old plugin running.
Result PluginLauncher::run() {
    const bool starts = startsPlugin(outcome_.request.action);
    R_TRY(openProcessManager());
    if (starts) R_TRY(preparePackage());
    if (outcome_.request.old_process) R_TRY(stopOldProcess());
    if (starts) R_TRY(startNewProcess());
    mark(HenPluginStage_Done);
    return 0;
}

Result PluginLauncher::openProcessManager() {
    mark(HenPluginStage_OpenProcessManager);
    if (!program_id_) {
        R_TRY(svcGetInfo(&program_id_, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    }
    // HEN keeps this session for later actions.
    if (serviceIsActive(pmshellGetServiceSession())) return 0;
    Handle shell = INVALID_HANDLE;
    R_TRY(sm_proxy_.openService("pm:shell", &shell));
    serviceCreate(pmshellGetServiceSession(), shell);
    return 0;
}

//-----------------------------------------------------------------------------
// The package
//-----------------------------------------------------------------------------

/// Refuses a file that is not a complete NSO, such as one still being copied.
Result PluginLauncher::checkExecutable(const char* path) {
    SdReader reader;
    u64 size = 0;
    R_TRY(reader.begin(fs_root_, path, &size));
    u8 header[ounce::NsoHeaderSize] = {};
    u64 count = 0;
    R_TRY(reader.read(header, sizeof(header), &count));
    R_UNLESS(count == sizeof(header) && ounce::isCompleteNso(header, size),
             KAIHEN_RESULT_BAD_PLUGIN_FILE);
    return 0;
}

Result PluginLauncher::preparePackage() {
    mark(HenPluginStage_Package);
    const char* name = outcome_.request.name.name;
    std::snprintf(executable_path_, sizeof(executable_path_), "/kaihen/plugins/%s.nso", name);
    std::snprintf(package_path_, sizeof(package_path_), "/kaihen/plugin-packages/%s.nsp", name);
    std::snprintf(package_name_, sizeof(package_name_),
                  "@Sdcard:/kaihen/plugin-packages/%s.nsp", name);
    return writePackage();
}

Result PluginLauncher::writePackage() {
    R_TRY(checkExecutable(executable_path_));
    if (!policy_.size) {
        R_TRY(readSignedPolicy(game_.loaderRoot(), program_id_, NcmStorageId_BuiltInSystem,
                               ProgramAttributes, &policy_));
    }
    return writeExeFsPackage(fs_root_, executable_path_, package_path_, policy_);
}

//-----------------------------------------------------------------------------
// Stopping
//-----------------------------------------------------------------------------

/// PM's other failures do not show that the process is gone.
bool PluginLauncher::processExists(u64 process) const {
    u64 program = 0;
    return pmdmntGetProgramId(&program, process) != ProcessNotFound;
}

/// Ends a process by its process ID. HEN and every plugin share a program
/// ID, so TerminateProgram could end HEN.
Result PluginLauncher::terminate(u64 process) {
    const Result rc = pmshellTerminateProcess(process);
    const Deadline deadline(TerminateNs);
    while (processExists(process)) {
        if (deadline.passed()) return R_FAILED(rc) ? rc : KERNELRESULT(TimedOut);
        svcSleepThread(ProcessPollNs);
    }
    return 0;
}

void PluginLauncher::exitRequestMain(void* argument) {
    auto* call = static_cast<ExitRequestCall*>(argument);
    Service control = {};
    serviceCreate(&control, call->control);
    control.own_handle = false;
    call->result = serviceDispatch(&control, HEN_PLUGIN_CONTROL_REQUEST_EXIT);
    call->finished.store(true, std::memory_order_release);
}

PluginLauncher::ExitRequestCall** PluginLauncher::findExitRequest(u64 process) {
    ExitRequestCall** link = &exit_requests_;
    while (*link && (*link)->process != process) link = &(*link)->next;
    return link;
}

/// Waits for the call's thread to end and frees the call. Its control session
/// goes to *out_control, or is closed when that is null.
void PluginLauncher::releaseExitRequest(ExitRequestCall** link, Handle* out_control) {
    ExitRequestCall* call = *link;
    *link = call->next;
    joinThread(&call->thread);
    if (call->owns_control) {
        if (out_control)
            *out_control = call->control;
        else
            ounce::closeHandle(&call->control);
    }
    delete call;
}

/// The request has a thread of its own: a plugin that hangs never answers.
/// On failure the control session stays the caller's.
Result PluginLauncher::sendExitRequest(u64 process, Handle control, bool takes_control) {
    auto* call = new (std::nothrow) ExitRequestCall;
    R_UNLESS(call, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    call->process = process;
    call->control = control;
    call->owns_control = takes_control;
    const Result rc = startThread(&call->thread, exitRequestMain, call, CallStackSize);
    if (R_FAILED(rc)) {
        delete call;
        return rc;
    }
    call->next = exit_requests_;
    exit_requests_ = call;
    return 0;
}

/// Asks the plugin to exit, unless an earlier action did, and gives it 5
/// seconds. *out_refused is set when it answers that it does not know the
/// request.
Result PluginLauncher::waitForExit(bool* out_refused) {
    Request& request = outcome_.request;
    const u64 process = request.old_process;
    if (!request.old_closing) {
        R_TRY(sendExitRequest(process, request.old_control, true));
        request.old_control = INVALID_HANDLE;
    }
    outcome_.closing = true;

    const Deadline deadline(ExitNs);
    while (processExists(process)) {
        ExitRequestCall** link = findExitRequest(process);
        if (*link && (*link)->finished.load(std::memory_order_acquire)) {
            const Result answer = (*link)->result;
            releaseExitRequest(link, &request.old_control);
            // A closed session means that the plugin is exiting already.
            if (R_FAILED(answer) && answer != KERNELRESULT(ConnectionClosed)) {
                *out_refused = true;
                return 0;
            }
        }
        if (deadline.passed()) return KAIHEN_RESULT_PLUGIN_STILL_RUNNING;
        svcSleepThread(ProcessPollNs);
    }
    return 0;
}

/// Lets the plugin exit by itself when it can. One without a control session,
/// or that does not know the exit request, has no cleanup to wait for.
Result PluginLauncher::stopOldProcess() {
    mark(HenPluginStage_Stop);
    Request& request = outcome_.request;
    const u64 process = request.old_process;

    // Calls whose plugins have answered or exited since the last action.
    for (ExitRequestCall** link = &exit_requests_; *link;) {
        if ((*link)->process != process && (*link)->finished.load(std::memory_order_acquire))
            releaseExitRequest(link, nullptr);
        else
            link = &(*link)->next;
    }

    const bool force = request.action == HenPluginAction_ForceStop ||
        request.action == HenPluginAction_ForceRestart;
    bool end = force || (request.old_control == INVALID_HANDLE && !request.old_closing);
    bool refused = false;
    if (!end) R_TRY(waitForExit(&refused));
    if (end || refused) {
        const Result rc = terminate(process);
        if (R_FAILED(rc)) {
            // PM is still ending it, or would not. In the second case it is
            // closing only when an exit request may still reach it.
            outcome_.closing = rc == KERNELRESULT(TimedOut) || (request.old_closing && !refused);
            return rc;
        }
    }

    // The process's end closes its side of the session, which ends the call.
    if (ExitRequestCall** link = findExitRequest(process); *link)
        releaseExitRequest(link, nullptr);
    outcome_.stopped = true;
    ounce::closeHandle(&request.old_control);
    return 0;
}

//-----------------------------------------------------------------------------
// Starting
//-----------------------------------------------------------------------------

Result PluginLauncher::startProcess(u64 process) {
    const Result rc = pmdmntStartProcess(process);
    return rc == ProcessAlreadyStarted ? 0 : rc;
}

Result PluginLauncher::startNewProcess() {
    u64 process = 0;
    Result rc = launchProcess(program_id_, &process);
    if (R_SUCCEEDED(rc)) {
        mark(HenPluginStage_Start);
        rc = startProcess(process);
    }
    if (R_SUCCEEDED(rc)) rc = handOff(process);
    if (R_FAILED(rc)) {
        const HenPluginStage failed_stage = stage();
        // A process that PM will not end is reported, so that HEN lists it.
        if (process && R_FAILED(terminate(process))) outcome_.new_process = process;
        mark(failed_stage);
        return rc;
    }
    outcome_.new_process = process;
    return 0;
}

void PluginLauncher::launchMain(void* argument) {
    auto* call = static_cast<LaunchCall*>(argument);
    NcmProgramLocation location = {};
    location.program_id = call->program_id;
    location.storageID = NcmStorageId_BuiltInSystem;
    call->result = pmshellLaunchProgram(PmLaunchFlag_StartSuspended, &location, &call->process);
    call->finished.store(true, std::memory_order_release);
}

/// Creates the package's process, suspended. *out_process is also set when
/// it fails after PM made a process, which then has the stock program's
/// code: the caller ends it without starting it.
Result PluginLauncher::launchProcess(u64 program_id, u64* out_process) {
    mark(HenPluginStage_Launch);
    GameMemory memory(game_.memoryChannel(), game_.readerSession(),
                      game_.filesystemProcessHandle());
    R_TRY(memory.begin());

    ounce::DomainMountConfig config = game_.mountConfig();
    config.title = program_id;
    GamePackage package(memory, fs_root_);
    Result rc = package.open(package_name_, config);
    if (R_FAILED(rc)) {
        package.close();
        return rc;
    }

    GameMount mount(memory, config);
    LaunchCall call;
    call.program_id = program_id;
    for (u32 attempt = 0; attempt < ParkAttempts; attempt++) {
        bool launched = false;
        rc = parkAndLaunch(memory, mount, call, &launched);
        if (launched || R_SUCCEEDED(rc)) break;
    }
    // Loader has closed the package's object, or never had it.
    package.close();
    *out_process = call.process;
    return rc;
}

/// Parks Loader's FS session, has PM launch the program, and exchanges its
/// code mount. Loader runs again, and PM has answered, when it returns.
Result PluginLauncher::parkAndLaunch(GameMemory& memory, GameMount& mount, LaunchCall& call,
                                     bool* out_launched) {
    GameGate gate(memory, game_.gateConfig());
    Result rc = gate.park();
    if (R_SUCCEEDED(rc)) {
        rc = startThread(&call.thread, launchMain, &call, CallStackSize);
        *out_launched = R_SUCCEEDED(rc);
    }
    if (*out_launched) rc = exchangeCodeMount(gate, mount, call);
    restoreGate(gate);
    if (*out_launched) {
        joinThread(&call.thread);
        if (R_FAILED(call.result)) rc = call.result;
    }
    return rc;
}

/// Passes Loader's requests to FS one at a time. The program's code is
/// mounted twice: for its policy, then for its process, which gets the
/// package instead. Other programs' mounts pass through unchanged.
Result PluginLauncher::exchangeCodeMount(GameGate& gate, GameMount& mount,
                                         const LaunchCall& call) {
    const Deadline deadline(LaunchNs);
    u32 mounts = 0;
    while (!deadline.passed()) {
        bool ready = false;
        R_TRY(gate.pending(ready));
        if (!ready) {
            // PM answered, yet the exchange was never due.
            if (call.finished.load(std::memory_order_acquire)) return UnexpectedState;
            svcSleepThread(PollNs);
            continue;
        }

        u32 before_count = 0;
        u32 after_count = 0;
        R_TRY(mount.snapshot(before_, before_count));
        alignas(16) u8 request[ounce::LoaderRequestSize];
        R_TRY(gate.beginStep());
        for (bool complete = false; !complete;) {
            R_TRY(gate.pollStep(request, complete));
            if (!complete) svcSleepThread(PollNs);
        }
        R_TRY(mount.snapshot(after_, after_count));

        ounce::CodeMountRequest decoded;
        R_TRY(ounce::decodeCodeMountRequest(request, game_.mountConfig().root_id, decoded));
        if (!decoded.open_code || decoded.arguments.program_id != call.program_id) continue;
        R_UNLESS(decoded.arguments.content_attributes == ProgramAttributes &&
                     decoded.arguments.storage_id == NcmStorageId_BuiltInSystem,
                 UnexpectedState);
        ounce::DomainEntry added = {};
        R_TRY(mount.added(before_, before_count, after_, after_count, added));
        if (++mounts == 2) return mount.exchange(added);
    }
    return KERNELRESULT(TimedOut);
}

/// Gives Loader its session back. No launch works until this succeeds, so it
/// tries for as long as it takes, as game arming does.
void PluginLauncher::restoreGate(GameGate& gate) {
    const HenPluginStage previous = stage();
    while (R_FAILED(gate.restore(1))) {
        mark(HenPluginStage_Restore);
        svcSleepThread(PollNs);
    }
    mark(previous);
}

//-----------------------------------------------------------------------------
// The handoff
//-----------------------------------------------------------------------------

void PluginLauncher::handoffMain(void* argument) {
    auto* call = static_cast<HandoffCall*>(argument);
    PluginLauncher& self = *call->launcher;
    TipcService sm = {};
    tipcCreate(&sm, self.sm_session_);
    const SmServiceName name = smEncodeName("mig:usr");
    Result rc = tipcDispatchIn(&sm, 1, name,
        .out_handle_attrs = {SfOutHandleAttr_HipcMove},
        .out_handles = &call->session,
    );
    call->looked_up.store(true, std::memory_order_release);

    if (R_SUCCEEDED(rc) && call->abandoned.load(std::memory_order_acquire))
        rc = KERNELRESULT(TimedOut);
    if (R_SUCCEEDED(rc)) rc = call->transfer(*call);
    ounce::closeHandle(&call->session);
    call->result = rc;
    call->finished.store(true, std::memory_order_release);
}

Result PluginLauncher::adoptPlugin(HandoffCall& call) {
    PluginLauncher& self = *call.launcher;
    Handle plugin_sm = INVALID_HANDLE;
    Handle plugin_root = INVALID_HANDLE;
    Result rc = self.sm_proxy_.openSession(&plugin_sm);
    if (R_SUCCEEDED(rc)) rc = cmifCloneCurrentObject(self.fs_root_, &plugin_root);
    if (R_SUCCEEDED(rc)) {
        Service plugin = {};
        serviceCreate(&plugin, call.session);
        rc = pluginAdoptHandles(&plugin, plugin_sm, plugin_root,
                                &call.release, &call.ready, &call.control);
    }
    ounce::closeHandle(&plugin_sm);
    ounce::closeHandle(&plugin_root);
    return rc;
}

Result PluginLauncher::adoptHen(HandoffCall& call) {
    Service hen = {};
    serviceCreate(&hen, call.session);
    R_TRY(call.hand_over(call.context, &hen));
    call.hen_session = call.session;
    call.session = INVALID_HANDLE;
    return 0;
}

/// Ends a handoff that the plugin will not complete. SM answers requests on
/// FS's session in turn, so a lookup of a name that nobody registers would
/// stop every program's lookups. HEN registers the name itself to end it.
/// Returns false when the thread does not end: the process hangs in the
/// handoff and PM will not end it.
bool PluginLauncher::abandonHandOff(HandoffCall& call, u64 process) {
    call.abandoned.store(true, std::memory_order_release);
    terminate(process);
    Handle port = INVALID_HANDLE;
    u32 polls = 0;
    while (!call.finished.load(std::memory_order_acquire) && polls < AbandonPolls) {
        if (call.looked_up.load(std::memory_order_acquire)) {
            polls++;
        } else if (port == INVALID_HANDLE) {
            if (R_FAILED(smRegisterServiceInSpace(&port, MigrationServiceSpace,
                                                  smEncodeName("mig:usr"), false, 1)))
                port = INVALID_HANDLE;
        }
        svcSleepThread(ProcessPollNs);
    }
    if (port != INVALID_HANDLE) {
        smUnregisterServiceInSpace(MigrationServiceSpace, smEncodeName("mig:usr"));
        svcCloseHandle(port);
    }
    return call.finished.load(std::memory_order_acquire);
}

/// Runs the call's lookup and transfer on a thread of their own, for as long
/// as the process lives and takes no more than 8 seconds. A thread that will
/// not end keeps the call, and *call_link is then null.
Result PluginLauncher::startThreadAndHandOff(HandoffCall** call_link, u64 process) {
    HandoffCall& call = **call_link;
    call.launcher = this;
    R_TRY(startThread(&call.thread, handoffMain, &call, CallStackSize));
    const Deadline deadline(HandoffNs);
    bool abandoned = false;
    while (!call.finished.load(std::memory_order_acquire)) {
        if (deadline.passed() || !processExists(process)) {
            if (!abandonHandOff(call, process)) {
                *call_link = nullptr;
                return KERNELRESULT(TimedOut);
            }
            abandoned = true;
            break;
        }
        svcSleepThread(ProcessPollNs);
    }
    joinThread(&call.thread);
    return abandoned ? KAIHEN_RESULT_PLUGIN_EXITED : call.result;
}

/// Gives the plugin its SM session and FS root, as the bootstrap does, and
/// waits for it to be ready. A plugin that is not ready in time keeps
/// running without its service.
Result PluginLauncher::handOff(u64 process) {
    mark(HenPluginStage_Handoff);
    auto* allocated = new (std::nothrow) HandoffCall;
    R_UNLESS(allocated, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    allocated->transfer = adoptPlugin;
    Result rc = startThreadAndHandOff(&allocated, process);
    if (!allocated) return rc;
    HandoffCall& call = *allocated;
    if (R_SUCCEEDED(rc)) {
        mark(HenPluginStage_Ready);
        rc = svcSignalEvent(call.release);
    }
    if (R_SUCCEEDED(rc)) {
        const Deadline ready(ReadyNs);
        do {
            rc = svcWaitSynchronizationSingle(call.ready, ProcessPollNs);
            if (rc == KERNELRESULT(TimedOut) && !processExists(process))
                rc = KAIHEN_RESULT_PLUGIN_EXITED;
        } while (rc == KERNELRESULT(TimedOut) && !ready.passed());
        outcome_.ready = R_SUCCEEDED(rc);
        if (rc == KERNELRESULT(TimedOut)) rc = 0;
    }
    ounce::closeHandle(&call.release);
    ounce::closeHandle(&call.ready);
    if (outcome_.ready)
        outcome_.new_control = call.control;
    else
        ounce::closeHandle(&call.control);
    delete allocated;
    return rc;
}

//-----------------------------------------------------------------------------
// HEN reloads
//-----------------------------------------------------------------------------

Result PluginLauncher::startHen(HandOverHen hand_over, void* context, u64* out_process,
                                Handle* out_session) {
    *out_process = 0;
    *out_session = INVALID_HANDLE;
    R_TRY(openProcessManager());
    std::snprintf(executable_path_, sizeof(executable_path_), "/kaihen/bin/hen/main");
    std::snprintf(package_path_, sizeof(package_path_), "/kaihen/bin/hen/reload.nsp");
    std::snprintf(package_name_, sizeof(package_name_), "@Sdcard:/kaihen/bin/hen/reload.nsp");
    R_TRY(writePackage());

    u64 process = 0;
    Handle hen_session = INVALID_HANDLE;
    auto* call = new (std::nothrow) HandoffCall;
    R_UNLESS(call, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    call->transfer = adoptHen;
    call->hand_over = hand_over;
    call->context = context;
    Result rc = launchProcess(program_id_, &process);
    if (R_SUCCEEDED(rc)) rc = startProcess(process);
    if (R_SUCCEEDED(rc)) rc = startThreadAndHandOff(&call, process);
    if (call) hen_session = call->hen_session;
    delete call;
    if (R_FAILED(rc)) {
        ounce::closeHandle(&hen_session);
        if (process) terminate(process);
        return rc;
    }
    *out_process = process;
    *out_session = hen_session;
    return 0;
}

Result PluginLauncher::startRo(u64 program_id, u64* out_process) {
    *out_process = 0;
    R_TRY(openProcessManager());
    constexpr char ExecutablePath[] = "/kaihen/bin/ro/main";
    constexpr char PackagePath[] = "/kaihen/bin/ro/reload.nsp";
    std::snprintf(package_name_, sizeof(package_name_), "@Sdcard:%s", PackagePath);
    R_TRY(checkExecutable(ExecutablePath));
    auto* policy = new (std::nothrow) SignedPolicy;
    R_UNLESS(policy, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    Result rc = readSignedPolicy(game_.loaderRoot(), program_id, NcmStorageId_BuiltInSystem,
                                 ProgramAttributes, policy);
    if (R_SUCCEEDED(rc)) rc = writeExeFsPackage(fs_root_, ExecutablePath, PackagePath, *policy);
    delete policy;
    R_TRY(rc);

    u64 process = 0;
    rc = launchProcess(program_id, &process);
    if (R_SUCCEEDED(rc)) rc = startProcess(process);
    if (R_FAILED(rc)) {
        if (process) terminate(process);
        return rc;
    }
    *out_process = process;
    return 0;
}

Result PluginLauncher::endProcess(u64 process) {
    R_TRY(openProcessManager());
    return terminate(process);
}

Result PluginLauncher::stopPlugins(const RunningPlugin* plugins, u32 count, u64 own_process,
                                   u64 new_process) {
    for (u32 index = 0; index < count; index++) {
        const RunningPlugin& plugin = plugins[index];
        if (plugin.process && plugin.control != INVALID_HANDLE && !plugin.closing)
            sendExitRequest(plugin.process, plugin.control, false);
    }

    // Only a plugin that is working on its exit is worth waiting for.
    const Deadline deadline(ExitNs);
    for (bool waiting = true; waiting && !deadline.passed();) {
        waiting = false;
        for (ExitRequestCall* call = exit_requests_; call; call = call->next) {
            const bool refused = call->finished.load(std::memory_order_acquire) &&
                R_FAILED(call->result) && call->result != KERNELRESULT(ConnectionClosed);
            waiting = waiting || (!refused && processExists(call->process));
        }
        for (u32 index = 0; index < count; index++) {
            waiting = waiting || (plugins[index].closing && plugins[index].process &&
                                  processExists(plugins[index].process));
        }
        if (waiting) svcSleepThread(ProcessPollNs);
    }

    Result rc = 0;
    for (u64 process = own_process + 1; process < new_process; process++) {
        u64 program = 0;
        if (R_FAILED(pmdmntGetProgramId(&program, process)) || program != program_id_) continue;
        const Result ended = terminate(process);
        if (R_FAILED(ended)) rc = ended;
    }
    // A call that is left belongs to a process that PM would not end. This
    // process's exit ends it.
    return rc;
}
