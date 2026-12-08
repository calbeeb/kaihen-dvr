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
#include "layeredfs_controller.hpp"
#include "plugin_launcher.hpp"
#include "sm_proxy.hpp"
#include "../../common/hen_reload.h"

/// Replaces the running HEN with the one on the SD card.
///
/// It starts the new HEN beside this one, as a plugin is started, and gives
/// it everything that the bootstrap gave this one. Until then nothing has
/// changed, and a failure only ends the new process. After that it takes
/// LayeredFS out of FS, stops the plugins and points RO at the new HEN, which
/// begins its work once this process has exited: first it replaces RO too
/// (RoReloader).
///
/// cancel() withdraws the reload until LayeredFS is being removed. After that
/// it goes on to the end: FS, RO and the plugins need the new HEN then.
///
/// It runs on a thread of its own, so that HEN's main loop can answer RO. The
/// main loop steps nothing else and asks PM nothing while busy().
class HenReloader {
  public:
    struct Request {
        Handle fs_root;
        Handle sm_session;
        u64 own_process;
        u32 reload_count; ///< For the new HEN.
        /// A new session with this HEN, which RO is asked to switch to
        /// first: an RO that cannot switch must fail before anything changes.
        Handle own_session;
        PluginLauncher::RunningPlugin plugins[2 * HEN_MAX_PLUGINS];
        u32 plugin_count;
        /// The application that stays open, or zero, with the server end of
        /// its session with the new HEN. The handles are borrowed.
        u64 client_process;
        Handle client_session;
        Handle client_process_handle;
    };

    HenReloader(GameArm& game, SmProxy& sm_proxy, LayeredFsController& layeredfs,
                PluginLauncher& launcher)
        : game_(game), sm_proxy_(sm_proxy), layeredfs_(layeredfs), launcher_(launcher) {}
    HenReloader(const HenReloader&) = delete;
    HenReloader& operator=(const HenReloader&) = delete;

    /// Takes request.own_session, also on failure.
    Result begin(const Request& request);
    bool busy() const { return busy_; }
    /// Asks for the reload's withdrawal. False when it may be too late; the
    /// reload is then still withdrawn if removing LayeredFS fails harmlessly.
    /// A withdrawn reload's result is KERNELRESULT(Cancelled).
    bool cancel();
    /// True once the thread has finished. When *replaced is true the new HEN
    /// waits for this process to exit, whatever the result.
    bool takeOutcome(Result* result, bool* replaced);
    HenReloadStage stage() const { return stage_.load(std::memory_order_relaxed); }

  private:
    static void threadMain(void* argument);
    static Result handOver(void* context, Service* hen);

    void mark(HenReloadStage stage) { stage_.store(stage, std::memory_order_relaxed); }
    Result run();
    Result checkCancelled() const;
    Result removeLayeredFs(HenLayeredFsCarry* carry, bool* changed);

    GameArm& game_;
    SmProxy& sm_proxy_;
    LayeredFsController& layeredfs_;
    PluginLauncher& launcher_;
    Request request_ = {};
    Thread thread_ = {};
    bool busy_ = false;
    bool replaced_ = false;
    Result result_ = 0;
    std::atomic<bool> finished_{false};
    /// Each side sets its own flag before it reads the other's, so that a
    /// cancel() that returns true is always seen.
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> committed_{false};
    std::atomic<HenReloadStage> stage_{HenReloadStage_None};
};

/// Whether an application runs other than the given process. A failure to
/// ask counts as one that runs.
bool otherApplicationRuns(u64 allowed_process);
