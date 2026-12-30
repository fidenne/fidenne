// SPDX-License-Identifier: Apache-2.0
// Isolated synthetic fixture only. No daemon, profile discovery, services or network.
#include "core/authdb.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;
using namespace fidenne;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "C2 failure at line %d\n", __LINE__); return 1; } } while (0)

static std::string bytes(const std::string& path) {
    std::ifstream f(fs::u8path(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

static bool edit(const std::string& path, const char* sql) {
    Db db;
    return db.open(path, false) && db.exec(sql);
}

int main() {
    const auto dir = fs::temp_directory_path() /
        ("fidenne-c2-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directory(dir));
    const auto auth = (dir / "auth.db").u8string();
    const auto library = (dir / "library.db").u8string();
    const auto config = (dir / "config").u8string();
    std::ofstream(dir / "config", std::ios::binary) << "synthetic";
    std::string expected(64, '0');
    auto auth_rejected = [&] {
        auto before = bytes(auth);
        AuthDb db;
        EVP_PKEY* key = nullptr;
        Bytes secret;
        bool ok = db.open_existing(auth, expected, &key, secret);
        if (key) { pkey_free(key); return false; }
        return !ok && secret.empty() && db.schema_version() == 0 && bytes(auth) == before;
    };
    auto library_rejected = [&] {
        auto before = bytes(library);
        Db db;
        return !open_existing_library_db(db, library) && !db.raw() && bytes(library) == before;
    };
    REQUIRE(auth_rejected() && library_rejected());
    REQUIRE(!fs::exists(dir / "auth.db") && !fs::exists(dir / "library.db"));
    {
        AuthDb db;
        REQUIRE(db.open(auth));
        db.set_pairing_state(7, 123456);
    }
    REQUIRE(auth_rejected()); // current schema, no identity
    Bytes original;
    {
        AuthDb db;
        EVP_PKEY* key = nullptr;
        REQUIRE(db.open(auth) && db.load_identity(&key, expected, original));
        pkey_free(key);
        db.set_pairing_state(7, 123456);
        Db lib;
        LibraryOpenReport report;
        REQUIRE(open_library_db(lib, library, dir.u8string(), report));
    }
    REQUIRE(edit(auth, "INSERT INTO paired_devices(device_id,device_pub,device_pub_fp,token_hash,created_at,role) "
                       "VALUES('stored',x'01','fp','synthetic',1,'owner')"));
    const auto id = expected;
    expected[0] = expected[0] == '0' ? '1' : '0';
    REQUIRE(auth_rejected());
    expected = id;
    {
        Db writer;
        REQUIRE(writer.open(auth, false) && writer.begin());
        REQUIRE(auth_rejected());
        writer.rollback();
        REQUIRE(writer.open(library, false) && writer.begin());
        REQUIRE(library_rejected());
        writer.rollback();
    }
    {
        AuthDb db;
        EVP_PKEY* key = nullptr;
        Bytes secret;
        REQUIRE(db.open_existing(auth, expected, &key, secret));
        REQUIRE(key && secret == original);
        pkey_free(key);
        int failures = 0;
        int64_t until = 0;
        db.get_pairing_state(failures, until);
        REQUIRE(failures == 7 && until == 123456);
        const auto device = db.device("stored");
        const auto list = db.devices();
        REQUIRE(!db.has_active_owner() && device && device->role == Role::Admin);
        REQUIRE(list.size() == 1 && list.front().role == Role::Admin);
        Db lib;
        REQUIRE(open_existing_library_db(lib, library));
        REQUIRE(lib.begin() && lib.exec("INSERT INTO playlists VALUES('p','test',1,1)") && lib.commit());
    }
    {
        Db raw;
        REQUIRE(raw.open(auth, false));
        auto role = raw.prep("SELECT role FROM paired_devices WHERE device_id='stored'");
        REQUIRE(role.step() && role.text(0) == "owner");
    }
    std::ofstream(dir / "library.db.restore", std::ios::binary) << "pending";
    REQUIRE(library_rejected() && bytes(library + ".restore") == "pending");
    REQUIRE(fs::remove(dir / "library.db.restore"));
    REQUIRE(edit(library, "UPDATE schema_meta SET v='3' WHERE k='schema_version'") && library_rejected());
    REQUIRE(edit(library, "UPDATE schema_meta SET v='2' WHERE k='schema_version'"));
    REQUIRE(edit(library, "UPDATE schema_meta SET v='1' WHERE k='fp_version' ") && library_rejected());
    REQUIRE(edit(library, "UPDATE schema_meta SET v='2'; DROP TRIGGER tracks_ai") && library_rejected());
    REQUIRE(edit(auth, "UPDATE schema_meta SET v='1' WHERE k='schema_version'") && auth_rejected());
    REQUIRE(edit(auth, "UPDATE schema_meta SET v='2'; DELETE FROM pairing_state") && auth_rejected());
    REQUIRE(edit(auth, "INSERT INTO pairing_state(id) VALUES(1); UPDATE server_identity SET core_secret=x'00'") && auth_rejected());
    std::ofstream(dir / "auth.db", std::ios::binary) << "broken";
    std::ofstream(dir / "library.db", std::ios::binary) << "broken";
    REQUIRE(auth_rejected() && library_rejected());
    REQUIRE(bytes(config) == "synthetic");
    fs::remove_all(dir);
    return 0;
}
