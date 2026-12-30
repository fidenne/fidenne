// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "platform/ifaces.hpp"

#include <map>

namespace fidenne::platform::detail {

using NetworkCategories = std::map<std::string, NetCategory>;
enum class NetworkRead { Item, CategoryFailed, End, Failed };
struct NetworkSnapshot {
    NetworkCategories categories;
    bool complete = true;
};

// Build from scratch. A broken enumeration could hide a Public connection
// on any adapter; a failed category lookup invalidates its adapter only.
template<class Next>
NetworkSnapshot read_categories(Next next) {
    NetworkSnapshot result;
    for (;;) {
        std::string id;
        NetCategory category = NetCategory::Unknown;
        auto status = next(id, category);
        if (status == NetworkRead::End) return result;
        if (status == NetworkRead::Failed || id.empty()) return {{}, false};
        if (status == NetworkRead::CategoryFailed || category == NetCategory::NotApplicable) {
            result.complete = false;
            category = NetCategory::Unknown;
        }
        auto [it, fresh] = result.categories.emplace(id, category);
        if (!fresh && (category == NetCategory::Unknown ||
                       (category == NetCategory::Public && it->second != NetCategory::Unknown)))
            it->second = category;
    }
}

} // namespace fidenne::platform::detail
