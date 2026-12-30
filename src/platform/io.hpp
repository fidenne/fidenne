// SPDX-License-Identifier: Apache-2.0
// Result of a bounded read on a pipe or local socket (platform layer, C-08).
#pragma once

namespace fidenne::platform {

enum class IoResult { Ok, Eof, Timeout, Error };

inline const char* io_result_name(IoResult r) {
    switch (r) {
        case IoResult::Ok: return "ok";
        case IoResult::Eof: return "eof";
        case IoResult::Timeout: return "timeout";
        default: return "error";
    }
}

} // namespace fidenne::platform
