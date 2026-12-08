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
#include "server.hpp"

extern "C" {
u32 __nx_applet_type = AppletType_None;
/// LayeredFS prepares each title's view here: its file catalog, overlay
/// ranges and view bytes are held together until the view is staged in FS,
/// so a title with many loose files needs several megabytes.
size_t __nx_heap_size = 0x800000;

void __appInit(void) {
}

void __appExit(void) {
}
}

int main(int argc, char** argv) {
    NX_IGNORE_ARG(argc);
    NX_IGNORE_ARG(argv);
    Result rc = smInitialize();
    if (R_FAILED(rc)) {
        return static_cast<int>(rc);
    }
    {
        HenServer server;
        rc = server.initialize();
        if (R_SUCCEEDED(rc)) {
            rc = server.run();
        }
        if (server.replaced()) {
            // Threads of HEN can still be in a request, and use the server's
            // sessions. The kernel ends them and closes everything at once.
            svcExitProcess();
        }
    }
    smExit();
    return static_cast<int>(rc);
}
