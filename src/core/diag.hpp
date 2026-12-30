// SPDX-License-Identifier: GPL-3.0-only
// Manual diagnostic bundle (FR-DIAG-05/06): never uploaded anywhere.
#pragma once
#include "core.hpp"
#include <string>
#include <vector>

namespace fidenne {

struct TarEntry { std::string name; std::string data; };
std::string make_tar_gz(const std::vector<TarEntry>& entries);
json diagnostic_status(json status);
// Writes the bundle under /config/diag and returns its path, or empty.
std::string export_diag_bundle(Core& core, const json& status);

} // namespace fidenne
