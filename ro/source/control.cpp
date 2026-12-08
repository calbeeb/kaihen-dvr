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

#include "control.h"
#include "../../common/control.h"

namespace {

Service g_hen_control = {};
bool g_hen_control_ready = false;
u64 g_hen_pid = 0;

} // namespace

/// Only the connected HEN may name another one. When it has ended, as when a
/// reload fails halfway, a new HEN may connect itself.
Result roControlAdopt(Handle copied_session, u64 caller_pid, u64* out_hen_pid) {
    bool hen_ended = false;
    if (g_hen_control_ready && caller_pid != g_hen_pid) {
        HenStatus current = {};
        hen_ended = henGetStatus(&g_hen_control, &current) == KERNELRESULT(ConnectionClosed);
        if (!hen_ended) {
            svcCloseHandle(copied_session);
            return MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);
        }
    }

    Service incoming = {};
    serviceCreate(&incoming, copied_session);
    HenStatus status = {};
    Result rc = henGetStatus(&incoming, &status);
    if (R_SUCCEEDED(rc) && hen_ended && status.process_id != caller_pid)
        rc = MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);
    if (R_FAILED(rc)) {
        svcCloseHandle(copied_session);
        return rc;
    }

    // A CMIF Close would end the session for its other holders as well.
    if (g_hen_control_ready)
        svcCloseHandle(g_hen_control.session);
    g_hen_control = incoming;
    g_hen_control_ready = true;
    g_hen_pid = status.process_id;
    *out_hen_pid = status.process_id;
    return 0;
}

Result roControlCreateHomebrewSession(Handle process, Handle* out_client) {
    if (!g_hen_control_ready) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    return henCreateHomebrewSession(&g_hen_control, process, out_client);
}
