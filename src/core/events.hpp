// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "library/scanner.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

namespace fidenne {

// Registration/removal and the corresponding enqueue take one turn, in that
// order. The registry lock is released by update_live before publish runs.
// A bulk close may mark every session closed before any of them is erased.
// Only the first removal seeing no live session announces offline. A reopen
// before that removal leaves the device continuously present to observers.
class DevicePresence {
public:
    template<class Update, class Publish>
    void update(const std::string& id, Update update_live, Publish publish) {
        std::lock_guard<std::mutex> turn(turn_);
        const bool live = update_live();
        const bool changed = live ? online_.insert(id).second : online_.erase(id) != 0;
        if (changed) publish(json{{"change", live ? "online" : "offline"}, {"device_id", id}});
    }
private:
    std::mutex turn_;
    std::set<std::string> online_;
};

// PROTOCOL §6. The session's own thread subscribes, samples and sends; any thread may offer
// or restrict. Never take another lock, call out or log while holding mu_.
// No connection, scanner reference or cross-thread callback in the queue.
class SessionEvents {
public:
    static bool valid(bool subscribe, const json& args) {
        if (!args.is_object()) return false;
        if (args.empty()) return !subscribe;
        if (args.size() != 1 || !args.contains("topics")) return false;
        const auto& a = args["topics"];
        if (!a.is_array() || a.empty() || a.size() > 4) return false;
        for (const auto& t : a)
            if (t != "scan" && t != "health" && t != "devices" && t != "pairing") return false;
        return true;
    }

    // After validation and the current device lookup. Reject the whole request
    // before applying any of its topics.
    bool change(bool subscribe, const json& args, bool admin) {
        std::lock_guard<std::mutex> g(mu_);
        if (subscribe && !admin)
            for (const auto& t : args["topics"]) if (t == "devices" || t == "pairing") return false;
        if (args.empty()) topics_.clear();
        else for (const auto& t : args["topics"]) {
            if (subscribe) topics_.insert(t.get<std::string>());
            else topics_.erase(t.get<std::string>());
        }
        prune_locked();
        return true;
    }

    // Only the session thread changes public subscriptions or drains. A demotion
    // can concurrently remove privileged topics. Never restore those on rollback.
    template<class Check>
    bool change_checked(bool subscribe, const json& args, bool admin, Check still_admin) {
        bool restricted = false;
        if (subscribe)
            for (const auto& t : args["topics"]) if (t == "devices" || t == "pairing") restricted = true;
        if (!restricted || !admin) return change(subscribe, args, admin);
        const bool scan = wants("scan"), health = wants("health");
        if (!change(subscribe, args, admin)) return false;
        if (still_admin()) return true;   // no queue lock during the database lookup
        restrict_to_listener(scan, health);
        return false;
    }

    // Preserve pending public state except for newly added topics on a refused request.
    void restrict_to_listener(bool keep_scan = true, bool keep_health = true) {
        std::lock_guard<std::mutex> g(mu_);
        topics_.erase("devices");
        topics_.erase("pairing");
        if (!keep_scan) topics_.erase("scan");
        if (!keep_health) topics_.erase("health");
        prune_locked();
    }

    bool wants(const std::string& topic) const { std::lock_guard<std::mutex> g(mu_); return wants_locked(topic); }
    json topics() const { std::lock_guard<std::mutex> g(mu_); return topics_; }

    void offer(const std::string& topic, const json& data) {
        std::lock_guard<std::mutex> g(mu_);
        offer_locked(topic, data);
    }

    void sample(const ScanProgress& p) {
        std::lock_guard<std::mutex> g(mu_);
        if (!wants_locked("scan")) return;
        // A whole pass can fit between reads. Don't replay a historical
        // completion when first subscribing to an idle scanner.
        bool completed = last_pass_ >= 0 && last_pass_ != p.passes_finished;
        if (p.scanning && p.phase == "idle") return;
        last_pass_ = p.passes_finished;
        if (!p.scanning && !completed) return;
        // Scanner counters cover the entire pass. The walk discovers files
        // as it goes, so files_seen isn't a denominator.
        offer_locked("scan", {{"root_id", nullptr}, {"phase", p.scanning ? p.phase : "done"},
                       {"files_seen", p.files_seen}, {"files_done", p.files_done},
                       {"errors", p.errors}, {"percent", p.scanning ? json(nullptr) : json(100)}});
        if (completed) states_["scan"].pending = true;
    }

    // Take the snapshot before any potentially blocking transport operation.
    template<class Send>
    bool poll(const Scanner& scanner, int64_t now, Send send) {
        if (wants("scan")) sample(scanner.progress());
        return drain(now, send);
    }

    // The next frame that may go out now, or nullopt. seq and lost are given here, in the order of sending.
    std::optional<json> next(int64_t now) {
        std::lock_guard<std::mutex> g(mu_);
        auto frame = [&](const std::string& topic, const json& data) {
            next_[topic] = now + 500;
            return json{{"type", "event"}, {"topic", topic}, {"seq", ++seq_},
                        {"lost", std::exchange(lost_, 0)}, {"data", data}};
        };
        for (auto& [topic, s] : states_) {
            if (!s.pending || now < next_[topic]) continue;
            s.pending = false;
            return frame(topic, s.data);
        }
        if (occurrences_.empty() || now < next_[occurrences_.front().topic]) return std::nullopt;
        auto item = std::move(occurrences_.front());
        occurrences_.pop_front();
        return frame(item.topic, item.data);
    }

    template<class Send>
    bool drain(int64_t now, Send send) {
        while (auto f = next(now)) if (!send(*f)) return false;   // mu_ is not held while sending
        return true;
    }

private:
    struct Item { std::string topic; json data; };
    struct State { json data; bool pending = false; };
    bool wants_locked(const std::string& topic) const { return topics_.count(topic) != 0; }
    void offer_locked(const std::string& topic, const json& data) {
        if (!wants_locked(topic)) return;
        if (topic == "scan" || topic == "health") {
            auto& s = states_[topic];
            if (s.data != data) { s.data = data; s.pending = true; }
            return;
        }
        if (occurrences_.size() == 32) { occurrences_.pop_front(); ++lost_; }
        occurrences_.push_back({topic, data});
    }
    void prune_locked() {
        for (auto it = states_.begin(); it != states_.end();) {
            if (!wants_locked(it->first)) it = states_.erase(it);
            else ++it;
        }
        occurrences_.erase(std::remove_if(occurrences_.begin(), occurrences_.end(),
            [&](const Item& i) { return !wants_locked(i.topic); }), occurrences_.end());
        if (!wants_locked("scan")) last_pass_ = -1;
    }
    mutable std::mutex mu_;
    std::set<std::string> topics_;
    std::map<std::string, State> states_;
    std::deque<Item> occurrences_;
    std::map<std::string, int64_t> next_;
    int64_t last_pass_ = -1;
    uint64_t seq_ = 0, lost_ = 0;
};

} // namespace fidenne
