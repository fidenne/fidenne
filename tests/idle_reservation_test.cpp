// SPDX-License-Identifier: Apache-2.0
// Standalone C++17 synthetic regression. Link like unit_tests.cpp, without its main.
#include "core/server.hpp"
#include <future>

namespace fidenne {
struct IdleReservationTest {
    Server::IdleReservation gate;
    std::mutex mu;
    std::map<uint64_t, ActiveStream> streams;
    std::map<std::string, Ticket> tickets;
    std::map<std::string, PlayingTrack> playing;
    bool pending = false;
    std::atomic<int> workers{0}, unauth{0};
    int reserved = 0;
    std::map<uint64_t, std::shared_ptr<Session>> sessions;
    std::map<TlsConn*, bool> handshakes;
    bool stopping = false;
    bool pairing_and_approval_clear = true; // synthetic evidence only

    Server::Admission admission() {
        return {workers, unauth, reserved, sessions, handshakes, stopping, pairing_and_approval_clear};
    }

    bool connect() {
        std::lock_guard<std::mutex> lock(mu);
        return gate.admit_connection_locked(admission()) == Server::IdleReservation::Connection::Accepted;
    }

    bool reserve(int64_t now) {
        std::lock_guard<std::mutex> lock(mu);
        return gate.try_close_locked(admission(), now, streams, tickets, pending, playing,
                                     [] { return true; }) == detail::IdleReservation::Reserved;
    }

    bool issue() {
        std::lock_guard<std::mutex> lock(mu);
        if (gate.closed) return false;
        tickets["a"].expires_ms = 100;
        return true;
    }

    // Hold the second contender just before registration until the first commits.
    static bool ordered(bool issue_first) {
        IdleReservationTest t;
        std::promise<void> ready, release;
        auto barrier = release.get_future();
        bool second = true;
        std::thread worker([&] {
            ready.set_value();
            barrier.wait();
            second = issue_first ? t.reserve(90) : t.issue();
        });
        ready.get_future().wait();
        const bool first = issue_first ? t.issue() : t.reserve(90);
        release.set_value();
        worker.join();
        return first && !second && t.tickets.size() == (issue_first ? 1u : 0u)
            && t.gate.closed == !issue_first;
    }

    static bool final_response(bool diag, bool error) {
        IdleReservationTest t;
        Ticket ticket;
        if (diag) ticket.kind = "diag";
        t.streams[1].diag = diag;
        auto respond = [&] {
            Server::StreamRegistration registration{t.mu, t.streams, t.playing, ticket, 1};
            if (t.reserve(100)) return false;   // stream.end
            if (error) return !t.reserve(101);   // error close and early return
            return !t.reserve(101);             // normal close
        };
        return respond() && t.streams.empty() && t.reserve(102);
    }

    static bool connection_race(bool connection_first) {
        IdleReservationTest t;
        std::promise<void> ready, release;
        auto barrier = release.get_future();
        bool second = true;
        std::thread worker([&] {
            ready.set_value();
            barrier.wait();
            second = connection_first ? t.reserve(100) : t.connect();
        });
        ready.get_future().wait();
        const bool first = connection_first ? t.connect() : t.reserve(100);
        release.set_value();
        worker.join();
        return first && !second && t.gate.closed == !connection_first &&
               t.workers == int(connection_first) && t.unauth == int(connection_first);
    }

    static bool login_race(bool db_success, bool stopping_during_db) {
        IdleReservationTest t;
        if (!t.connect()) return false;
        --t.unauth;   // released during pairing, but this thread is still live
        std::promise<void> started, finish;
        auto barrier = finish.get_future();
        bool registered = false;
        int calls = 0;
        std::thread worker([&] {
            bool allowed;
            {
                std::lock_guard<std::mutex> lock(t.mu);
                allowed = t.gate.reserve_auth_locked(t.admission(), 1);
            }
            if (allowed) ++calls;
            started.set_value();
            barrier.wait();   // fake bump_session, no registry lock
            if (!allowed) return;
            std::lock_guard<std::mutex> lock(t.mu);
            if (t.gate.finish_auth_locked(t.admission()) && db_success) {
                t.sessions[1] = std::make_shared<Session>();
                registered = true;
            }
        });
        started.get_future().wait();
        const bool held = !t.reserve(100) && t.reserved == 1 && !t.gate.reserve_auth_locked(t.admission(), 1);
        t.stopping = stopping_during_db;
        finish.set_value();
        worker.join();
        if (!held || calls != 1 || t.reserved || registered != (db_success && !stopping_during_db)) return false;
        if (registered) {
            t.sessions.at(1)->closed = true;
            if (t.reserve(101)) return false;
            t.sessions.clear();
        }
        if (t.reserve(102)) return false;   // end_session is done; final cleanup is not
        --t.workers;
        return t.reserve(103) == !stopping_during_db;
    }

    static bool lifetime_guards() {
        IdleReservationTest t;
        t.pairing_and_approval_clear = false;
        if (t.reserve(100)) return false;
        t.pairing_and_approval_clear = true;
        t.reserved = 1;
        if (t.reserve(100)) return false;
        t.reserved = 0;
        t.sessions[1] = std::make_shared<Session>();
        if (t.reserve(100)) return false;
        t.sessions[1]->closed = true;
        if (t.reserve(100)) return false;
        t.sessions.clear();
        t.handshakes[nullptr] = true;
        if (t.reserve(100)) return false;
        t.handshakes.clear();
        t.unauth = 1;
        if (t.reserve(100)) return false;
        t.unauth = 0;
        t.workers = -1;
        if (t.reserve(100) || t.connect()) return false;
        t.workers = 0;
        if (!t.reserve(100) || t.connect()) return false;
        t.workers = 1;
        if (t.gate.reserve_auth_locked(t.admission(), 1) || t.reserved) return false;
        t.reserved = 1;   // invariant breach: never register after close
        return !t.gate.finish_auth_locked(t.admission()) && !t.reserved &&
               !t.gate.finish_auth_locked(t.admission()) && !t.reserved;
    }

    static bool ticket_limit() {
        IdleReservationTest t;
        for (int i = 0; i < 63; ++i) t.tickets[std::to_string(i)].expires_ms = 200;
        std::unique_lock<std::mutex> guard(t.mu);
        if (Server::IdleReservation::unlock_if_ticket_limit(guard, t.tickets) || !guard.owns_lock()) return false;
        t.tickets["last"].expires_ms = 200;
        if (!Server::IdleReservation::unlock_if_ticket_limit(guard, t.tickets) || guard.owns_lock()) return false;
        // The registry is available while the refusal is pending. No ticket is consumed.
        if (t.reserve(100) || t.tickets.size() != 64) return false;
        guard.lock();
        t.tickets["extra"].expires_ms = 200;
        return Server::IdleReservation::unlock_if_ticket_limit(guard, t.tickets) &&
               !guard.owns_lock() && t.tickets.size() == 65;
    }

    using Result = detail::IdleReservation;
    std::mutex turn, pair;
    std::string code;
    ClaimWindow claim;
    ApprovalBook book{ApprovalBook::Env{}};

    Result probe(const std::function<bool()>& check) {
        return Server::IdleReservation::with_pairing_guard(turn, pair, code, claim, book,
            [&](bool clear) {
                std::lock_guard<std::mutex> lock(mu);
                auto state = admission();
                state.pairing_and_approval_clear = clear;
                return gate.try_close_locked(state, 100, streams, tickets, pending, playing, check);
            });
    }

    static bool windows_and_delivery() {
        IdleReservationTest t;
        auto yes = [] { return true; };
        t.code = "pending";
        if (t.probe(yes) != Result::BusyStillServing || t.code != "pending") return false;
        t.code.clear();
        t.claim.open(0, "old", false);
        if (t.probe(yes) != Result::BusyStillServing || t.claim.code() != "old") return false;
        t.claim.close();
        t.book.reqs_["id"].state = ApprovalBook::Request::Approving;
        if (t.probe(yes) != Result::BusyStillServing || t.book.reqs_.size() != 1) return false;
        t.book.reqs_.clear();
        t.book.outcomes_[12].kind = ApprovalOutcome::Approved;
        if (t.probe(yes) != Result::BusyStillServing ||
            t.book.take_outcome(12).kind != ApprovalOutcome::Approved) return false;
        if (t.probe(yes) != Result::BusyStillServing || t.book.delivered_approved_.size() != 1) return false;
        t.book.gone(12);
        t.book.recent_gone_.push_back(12);
        if (t.probe(yes) != Result::Reserved || !t.gate.closed || !t.book.sealed_) return false;
        json data;
        return t.book.request(13, "test", "", {}, {}, "", "", data) == "busy" &&
               t.book.sources_.empty() && !t.connect() && !t.issue() && t.probe(yes) == Result::Unknown;
    }

    static bool compensation(bool denied_delivery) {
        IdleReservationTest t;
        std::promise<void> entered, release;
        auto wait = release.get_future();
        t.book.e_.drop_device = [&](const std::string&) { entered.set_value(); wait.wait(); };
        t.book.outcomes_[1].kind = ApprovalOutcome::Approved;
        if (denied_delivery) t.book.take_outcome(1);
        std::thread worker([&] {
            if (denied_delivery) t.book.undelivered(1);
            else t.book.gone(1);
        });
        entered.get_future().wait();
        auto yes = [] { return true; };
        const auto during = t.probe(yes);
        release.set_value();
        worker.join();
        return during == Result::BusyStillServing && t.probe(yes) == Result::Reserved;
    }

    static bool lock_conflict(bool pairing) {
        IdleReservationTest t;
        std::promise<void> entered, release;
        auto wait = release.get_future();
        std::thread worker([&] {
            std::lock_guard<std::mutex> guard(pairing ? t.turn : t.book.mu_);
            entered.set_value();
            wait.wait();
        });
        entered.get_future().wait();
        int calls = 0;
        const auto during = t.probe([&] { ++calls; return true; });
        release.set_value();
        worker.join();
        return during == Result::Unknown && calls == 0 && !t.gate.closed && !t.book.sealed_;
    }

    static bool supervisor(bool revoke) {
        IdleReservationTest t;
        detail::SupervisorStop stop;
        detail::SupervisorChecks checks{1, true, true, true, true, true, true, true, true, true, true};
        int peers = 0, replies = 0, stops = 0;
        bool order = true;
        auto run = [&] {
            stop.handle(R"({"cmd":"app.stop-if-idle"})", [&] { ++peers; return true; },
                [&] { return checks; },
                [&](auto recheck) {
                    return t.probe([&] {
                        if (revoke) checks.consent_and_generation_current = false;
                        return recheck();
                    });
                }, [&](std::string_view) {
                    ++replies;
                    // Reply happens after unlocking: another thread can observe the sealed gate.
                    std::thread observer([&] {
                        std::unique_lock<std::mutex> turn(t.turn, std::try_to_lock);
                        std::unique_lock<std::mutex> book(t.book.mu_, std::try_to_lock);
                        std::unique_lock<std::mutex> registry(t.mu, std::try_to_lock);
                        order = turn && book && registry && t.book.sealed_ && t.gate.closed;
                    });
                    observer.join();
                    return true;
                }, [&] { ++stops; order = order && replies == 1; });
        };
        run();
        run();
        return revoke ? (!replies && !stops && !t.gate.closed && !t.book.sealed_ && t.connect())
                      : (peers == 2 && replies == 1 && stops == 1 && order && t.gate.closed && t.book.sealed_);
    }

    static int run() {
        if (!ordered(true)) return 1;
        if (!ordered(false)) return 2;
        IdleReservationTest t;
        t.streams[1].transcode = true;
        if (t.reserve(100)) return 3;
        t.streams.clear();
        t.pending = true;
        if (t.reserve(100)) return 4;
        t.pending = false;
        t.tickets["diag"].kind = "diag";
        t.tickets["diag"].expires_ms = 100;
        if (t.reserve(100) || t.tickets.size() != 1) return 5;
        t.playing["dev"] = make_playing_track("", "", "", 10, 1, 50);
        playing_stream_ended(t.playing, "dev", 1);
        if (t.reserve(5059)) return 6;
        if (!t.reserve(5060) || t.reserve(5061) || t.issue()) return 7;
        IdleReservationTest unknown;
        unknown.tickets["bad"] = Ticket{};
        if (unknown.reserve(101)) return 8;
        unknown.tickets.clear();
        unknown.playing["dev"] = PlayingTrack{};
        if (unknown.reserve(101)) return 9;
        if (!final_response(false, false)) return 10;
        if (!final_response(true, false)) return 11;
        if (!final_response(false, true) || !final_response(true, true)) return 12;
        if (!connection_race(true) || !connection_race(false)) return 13;
        if (!login_race(true, false) || !login_race(false, false)) return 14;
        if (!login_race(true, true) || !login_race(false, true)) return 15;
        if (!lifetime_guards()) return 16;
        IdleReservationTest limit;
        for (int i = 0; i < 4; ++i) if (!limit.connect()) return 17;
        if (limit.connect() || limit.workers != 4 || limit.unauth != 4 || limit.reserve(100)) return 18;
        if (!ticket_limit()) return 19;
        if (!windows_and_delivery()) return 20;
        if (!compensation(false) || !compensation(true)) return 21;
        if (!lock_conflict(false) || !lock_conflict(true)) return 22;
        if (!supervisor(true) || !supervisor(false)) return 23;
        return 0;
    }
};
} // namespace fidenne

int main() { return fidenne::IdleReservationTest::run(); }
