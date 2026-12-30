// SPDX-License-Identifier: GPL-3.0-only
// The admin RPC's FolderRoots on C-02's RootsService (card core-wire; C-03 review "Wiring seams").
//
//   admin.folders.list        <- RootsService::list()       state words checked, last_scan_ms 0 -> null
//   admin.folders.candidates  <- start_detection() + discovery()   only "suggested" candidates
//   admin.folders.add         <- RootsService::add(realpath, confine)   write failure -> busy
//   admin.folders.remove      <- RootsService::remove()     write failure -> busy
//   admin.rescan              <- Scanner::request_scan()    (the scanner walks every root in one pass)
//   rescan_interval_min       <- Scanner::set_rescan_interval_min()   applied live
//
// Bases (coordinator decision on the C-03 review): network words stay under the host's bases on
// every host type. Headless: the detection bases (/nas in the container, else /srv /mnt ... and the
// users' Music folders). Desktop-app host: the user's standard music folders plus every folder the
// user already added (a root added locally, outside those folders, becomes browsable). The local
// admin socket adds with confine=false.
// Such a root counts only while its path is canonical (realpath(path) == path: no link on it) and goes
// to AdminRpc through root_bases(), which uses it as is: a root later replaced by a link is no base, and
// nothing resolves it again (core-wire review M1). "/" is never a base (review L3).
#pragma once
#include "admin_rpc.hpp"

#include <string>
#include <vector>

namespace fidenne {

class RootsService;
class Scanner;

class RootsAdapter : public FolderRoots {
public:
    RootsAdapter(RootsService& roots, Scanner& scanner, std::string host_type);
    std::vector<FolderRoot> list() override;
    bool roots_locked() override;
    std::vector<std::string> detection_bases() override;
    std::vector<std::string> root_bases() override;
    std::vector<std::string> walked_bases() override;
    CandidateList candidates(bool refresh) override;
    std::string add(const std::string& realpath, bool confine, std::string& root_id, bool& scan_started) override;
    std::string remove(const std::string& root_id, int64_t& removed_tracks) override;
    std::string rescan(const std::string& root_id, bool full, bool& started) override;
    bool scanning() override;
    bool set_rescan_interval_min(int minutes) override;

    // The contract word for a C-02 root state (online | offline | unreadable | scanning); anything
    // else (a state a later scanner might add) reads as offline.
    static std::string contract_state(const std::string& c02_state);

private:
    RootsService& roots_;
    Scanner& scanner_;
    std::string host_type_;
};

} // namespace fidenne
