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

#include <switch.h>
#include <kaihen/protocol.h>

/// Holds a newly created application only until HEN has observed its PID.
/// RomFS preparation can later run at this pre-start boundary, outside FS.
class ApplicationLaunchHook {
  public:
    ~ApplicationLaunchHook();

    /// True when PM holds an application, also one that step() has not seen
    /// yet. It asks PM nothing and changes nothing.
    bool launchArrived() const;
    /// Starts a held application and gives up the registration.
    void release();

    /// Call after GameArm has installed its borrowed pm:dmnt session.
    void step(bool allow_resume = true);
    bool readyToResume() const;
    /// True from the creation event until the application is started: PM
    /// holds the application in that time.
    bool holdingLaunch() const;
    /// Ends a held launch that another thread already started with
    /// StartProcess (the launch watchdog), without starting it again.
    void finishStartedElsewhere(u64 process_id, Result start_result);
    void recordOverlay(u32 stage, Result result, u32 files,
                       bool published = false);
    void recordOverlayRoute(u32 route);
    bool active() const;
    HenApplicationLaunchStatus status() const;

  private:
    enum class State {
        Unregistered,
        WaitingForEvent,
        WaitingForProcessId,
        ResumePending,
    };

    void registerHook();
    void finishLaunch();

    Event event_ = {};
    State state_ = State::Unregistered;
    HenApplicationLaunchStatus status_ = {};
    u64 next_registration_tick_ = 0;
};
