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

#include <atomic>
#include <switch.h>
#include <kaihen/protocol.h>
#include "game_arm.hpp"
#include "sm_proxy.hpp"
#include "../../common/policy_package.hpp"

/// Starts, stops and restarts one plugin at a time, after startup.
///
/// It starts a plugin as the bootstrap does: it writes the plugin's package,
/// has PM launch HEN's own program, exchanges that program's code mount for
/// the package through the Loader gate, and hands the process its services
/// over mig:usr.
///
/// An action runs on a thread of its own. HEN's main loop goes on answering
/// requests meanwhile, which matters: RO has one thread, and a request to RO
/// can make it wait for HEN while this thread waits for RO. The main loop
/// does not step game arming or LayeredFS while ownsGate(), since they use
/// the same gate and memory channel, and does not call PM then: PM can be
/// waiting for Loader, and Loader for this thread.
class PluginLauncher {
  public:
    struct Request {
        HenPluginName name;
        HenPluginAction action;
        /// The running process to stop, or zero.
        u64 old_process;
        /// An earlier action asked it to exit already.
        bool old_closing;
        /// Its control session, or INVALID_HANDLE. Given back in Outcome
        /// when the process was not stopped, unless an exit request that
        /// the plugin has not answered still uses it.
        Handle old_control;
    };

    struct Outcome {
        Request request;
        Result result;
        bool stopped;    ///< The old process is gone.
        /// The old process was asked to exit, or is being ended. When
        /// neither this nor stopped is set, it runs as before.
        bool closing;
        bool ready;      ///< The new process signaled its ready event.
        u64 new_process; ///< Zero when none was started.
        /// The new process's control session, or INVALID_HANDLE. The caller owns it.
        Handle new_control;
    };

    static bool startsPlugin(u32 action) {
        return action != HenPluginAction_Stop && action != HenPluginAction_ForceStop;
    }

    PluginLauncher(GameArm& game, SmProxy& sm_proxy) : game_(game), sm_proxy_(sm_proxy) {}
    ~PluginLauncher();
    PluginLauncher(const PluginLauncher&) = delete;
    PluginLauncher& operator=(const PluginLauncher&) = delete;

    /// HEN's FS root and FS's SM session. HEN keeps both.
    void setFilesystemRoot(Handle root) { fs_root_ = root; }
    void setServiceManager(Handle session) { sm_session_ = session; }

    /// Starts the thread. On failure the request's handles stay the caller's.
    Result begin(const Request& request);
    bool busy() const { return busy_; }
    /// True while an action needs the Loader gate and FS's memory to itself.
    /// Stopping does not, and must not pause game arming: PM can be waiting
    /// for a game launch that game arming has to finish first.
    bool ownsGate() const {
        return busy_ && startsPlugin(outcome_.request.action);
    }
    /// True once the thread has finished; ends the action and returns it.
    bool takeOutcome(Outcome* out);
    /// A HEN reload runs the functions below on a thread of its own while no
    /// action runs.

    /// A plugin for stopPlugins.
    struct RunningPlugin {
        u64 process;
        Handle control; ///< Borrowed, or INVALID_HANDLE.
        bool closing;   ///< It was asked to exit already.
    };
    /// Gives a new HEN what it needs, on its mig:usr session.
    using HandOverHen = Result (*)(void* context, Service* hen);

    /// Starts the HEN at /kaihen/bin/hen/main beside this one and runs
    /// hand_over with it. On success *out_session is the caller's. On failure
    /// the new process is gone.
    Result startHen(HandOverHen hand_over, void* context, u64* out_process,
                    Handle* out_session);
    /// Starts the RO at /kaihen/bin/ro/main beside the running one, whose
    /// program it runs as. On failure the new process is gone.
    Result startRo(u64 program_id, u64* out_process);
    /// Asks the plugins to exit, waits 5 seconds, and ends those that are
    /// left, as well as every other process of HEN's program between
    /// own_process and new_process: a plugin starts after its HEN.
    Result stopPlugins(const RunningPlugin* plugins, u32 count, u64 own_process,
                       u64 new_process);
    bool processExists(u64 process) const;
    /// Ends a process and waits until it is gone.
    Result endProcess(u64 process);
    /// Gives Loader its session back.
    void restoreGate(GameGate& gate);

    HenPluginStage stage() const { return stage_.load(std::memory_order_relaxed); }

  private:
    struct LaunchCall;
    struct HandoffCall;
    struct ExitRequestCall;

    static void threadMain(void* argument);
    static void launchMain(void* argument);
    static void handoffMain(void* argument);
    static void exitRequestMain(void* argument);

    void mark(HenPluginStage stage) { stage_.store(stage, std::memory_order_relaxed); }
    Result run();
    Result openProcessManager();
    Result checkExecutable(const char* path);
    Result preparePackage();
    Result writePackage();
    Result stopOldProcess();
    Result waitForExit(bool* out_refused);
    Result sendExitRequest(u64 process, Handle control, bool takes_control);
    ExitRequestCall** findExitRequest(u64 process);
    void releaseExitRequest(ExitRequestCall** link, Handle* out_control);
    Result startNewProcess();
    Result startProcess(u64 process);
    Result launchProcess(u64 program_id, u64* out_process);
    Result parkAndLaunch(GameMemory& memory, GameMount& mount, LaunchCall& call,
                         bool* out_launched);
    Result exchangeCodeMount(GameGate& gate, GameMount& mount, const LaunchCall& call);
    Result startThreadAndHandOff(HandoffCall** call, u64 process);
    static Result adoptPlugin(HandoffCall& call);
    static Result adoptHen(HandoffCall& call);
    Result handOff(u64 process);
    bool abandonHandOff(HandoffCall& call, u64 process);
    Result terminate(u64 process);

    GameArm& game_;
    SmProxy& sm_proxy_;
    Handle fs_root_ = INVALID_HANDLE;
    Handle sm_session_ = INVALID_HANDLE;
    u64 program_id_ = 0;
    bool busy_ = false;
    Thread thread_ = {};
    std::atomic<bool> finished_{false};
    /// Exit requests without an answer yet. Only the action's thread uses it.
    ExitRequestCall* exit_requests_ = nullptr;
    std::atomic<HenPluginStage> stage_{HenPluginStage_None};
    Outcome outcome_ = {};
    // Too large for the thread's stack.
    SignedPolicy policy_ = {};
    char executable_path_[FS_MAX_PATH] = {};
    char package_path_[FS_MAX_PATH] = {};
    char package_name_[FS_MAX_PATH] = {};
    ounce::DomainEntry before_[ounce::MaxDomainEntries] = {};
    ounce::DomainEntry after_[ounce::MaxDomainEntries] = {};
};
