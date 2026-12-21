// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// What platform/win/platform.cpp and platform/win/pty_child.cpp share.
// Windows only; nothing outside platform/win includes it.
#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace yrun::os::win
{
    // The argument that makes y-run the console-mode probe (run_internal_command).
    inline constexpr const char *kConsoleProbe = "__console-probe";

    // errno for a Win32 error code (ENOENT, EACCES, EEXIST, ENOSPC, …; EIO
    // when there is no close match).
    int errno_from_win32(DWORD error);

    // A process's current directory (another 64-bit process of this account,
    // read from its PEB). "" when it cannot be read.
    std::string process_cwd(DWORD pid);
    // A process's executable, full path. "" when it cannot be read.
    std::string process_image(DWORD pid);

    // The full path of the program `name` names: as given when it has a
    // directory part (".exe" etc. from PATHEXT added when it has no
    // extension), else the first match in the application directory, the
    // current directory and PATH. "" when there is none.
    std::string find_program(const std::string &name);

    // The current environment with `extra` set (a name matches whatever its
    // case), as a CREATE_UNICODE_ENVIRONMENT block.
    std::wstring environment_block(const std::vector<std::pair<std::string, std::string>> &extra);

} // namespace yrun::os::win
