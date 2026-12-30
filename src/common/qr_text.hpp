// SPDX-License-Identifier: Apache-2.0
// Text QR rendering shared by the CLI and the daemon's claim banner output.
#pragma once
#include <string>

namespace fidenne {

// Renders `text` as a Unicode block QR code; every line ends with '\n'.
std::string qr_text(const std::string& text);

} // namespace fidenne
