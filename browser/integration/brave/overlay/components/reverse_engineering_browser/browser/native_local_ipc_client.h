// Copyright 2026 The Reverse Engineering Browser Authors
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_BROWSER_NATIVE_LOCAL_IPC_CLIENT_H_
#define BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_BROWSER_NATIVE_LOCAL_IPC_CLIENT_H_

#include <cstdint>
#include <string>

#include "base/command_line.h"
#include "base/files/file_path.h"
#include "build/build_config.h"

namespace reb {

// A switch that names a local socket, as the UTF-8 bytes sun_path takes. Windows
// keeps its command line in UTF-16, and the ASCII accessor refuses the rest.
inline std::string NativeSwitchText(const base::CommandLine& command_line, const char* name) {
#if BUILDFLAG(IS_WIN)
  return command_line.GetSwitchValuePath(name).AsUTF8Unsafe();
#else
  return command_line.GetSwitchValueASCII(name);
#endif
}

// Connects to a user-owned local receiver and authenticates the session before
// returning the descriptor (sending the hello is not a receiver acknowledgment).
// Connect and hello are non-blocking and fail closed on pending/backpressure.
// The token file must be a user-owned regular file
// with mode 0600; on Windows it must be neither a directory nor a reparse
// point. Returns -1 without leaving a connected descriptor on error.
[[nodiscard]] int ConnectNativeLocalIpc(const std::string& socket_path,
                                        const base::FilePath& token_path,
                                        std::uint64_t session_id,
                                        bool non_blocking);

}  // namespace reb

#endif  // BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_BROWSER_NATIVE_LOCAL_IPC_CLIENT_H_
