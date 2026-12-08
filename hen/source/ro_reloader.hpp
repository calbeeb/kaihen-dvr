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
#include "game_arm.hpp"
#include "plugin_launcher.hpp"
#include "sm_proxy.hpp"

/// Gives RO a copy of a session with a HEN. An RO that has none accepts it
/// from anyone, and otherwise only from the HEN that it is connected to, or
/// from a new one for itself when that one has ended.
Result connectRoToHen(SmProxy& sm_proxy, Handle hen_session);

/// Replaces the running RO with the one on the SD card, as the last part of a
/// HEN reload. The new HEN does it once the old one has exited, before it
/// uses LayeredFS or the Loader gate for anything else.
///
/// HEN needs RO to start a process, so the new RO starts beside the old one
/// and tries to register its services until the old one has ended. Up to
/// there a failure leaves the old RO running, connected to this HEN.
///
/// It runs on a thread of its own, so that HEN's main loop can answer RO. The
/// main loop steps nothing else and asks PM nothing while busy().
class RoReloader {
  public:
    struct Outcome {
        Result result;
        bool lost;       ///< The old RO is gone and the new one does not answer.
        u64 new_process; ///< Zero when the old RO still runs.
    };

    RoReloader(GameArm& game, SmProxy& sm_proxy, PluginLauncher& launcher)
        : game_(game), sm_proxy_(sm_proxy), launcher_(launcher) {}
    RoReloader(const RoReloader&) = delete;
    RoReloader& operator=(const RoReloader&) = delete;

    /// Takes hen_session, a new session with this HEN, also on failure.
    /// Without replace it only connects the running RO to this HEN, and the
    /// outcome has no new process.
    Result begin(u64 own_process, Handle hen_session, bool replace);
    bool busy() const { return busy_; }
    /// True once the thread has finished.
    bool takeOutcome(Outcome* out);
    /// True when the old RO ended and the new one has registered nothing for
    /// too long. SM may never answer the thread, which then stays busy.
    bool stuck() const;

  private:
    static void threadMain(void* argument);
    Result run();
    Result replaceRunning();
    Result keepRunning();
    Result findRunning(u64* out_program);
    Result endRunning(u64 program, bool* out_ended);
    Result connect();

    GameArm& game_;
    SmProxy& sm_proxy_;
    PluginLauncher& launcher_;
    u64 own_process_ = 0;
    Handle hen_session_ = INVALID_HANDLE;
    bool replace_ = false;
    Thread thread_ = {};
    bool busy_ = false;
    Outcome outcome_ = {};
    std::atomic<bool> finished_{false};
    /// When connecting to the new RO has taken too long, or zero before that.
    std::atomic<u64> connect_deadline_{0};
};
