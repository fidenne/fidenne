// SPDX-License-Identifier: Apache-2.0
// Reference client for the fidenne-core.1 / fidenne-stream.1 protocols.
// Used by the end-to-end tests and as a model for app integration.
#pragma once
#include "json.hpp"
#include "net/tls.hpp"
#include "net/ws.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace fidenne::client {

using json = nlohmann::json;

struct State {
    std::string core_id, host, device_id, token, device_key_pem;
    int port = 0;
    bool load(const std::string& path);
    bool save(const std::string& path) const;
};

// Normalises a pairing code typed by a person: drops '-' and spaces,
// uppercases, maps I/L to 1 and O to 0. Returns empty if not 12 symbols.
std::string normalize_pair_code(const std::string& in);

class Control {
public:
    ~Control();
    // Connects and pins the server key. expected_core_id may be empty only
    // for pairing, where server_proof binds the observed key instead.
    bool connect(const std::string& host, int port, const std::string& expected_core_id, std::string& err);
    const json& hello() const { return hello_; }
    std::string observed_core_id() const { return observed_core_id_; }

    bool pair(const std::string& code, State& st, std::string& err);
    bool auth(const State& st, std::string& err);

    // PROTOCOL.md §7.3 approval + SAS, implemented independently of clientlib.
    // pair_request sends pair.request and pair.reveal (intermediate accepted),
    // computes and returns the 6-digit SAS in sas_out. On refusal/failure it
    // sets code and returns false. pair_wait waits for the final pair.reveal
    // reply, verifies server_proof, fills st and keeps the server's role.
    bool pair_request(const std::string& name, const std::string& platform, State& st,
                      std::string& sas_out, std::string& code);
    bool pair_wait(State& st, std::string& code);
    std::string last_role() const { return last_role_; }

    // Reads one control text message within timeout_ms.
    //  - event:             returns {type:"event", topic, seq, lost, data}
    //  - unexpected reply:  returns {error:"unexpected_reply", reply:{...}}
    //  - transport trouble: returns {error:"transport_error"|"closed"|...}
    //  - timeout:           returns std::nullopt
    // Callers that expect only events must treat an "error" object as failure.
    std::optional<json> next_event(int timeout_ms);

    // Sends a request and waits for its reply. If binary_out is given and the
    // reply is ok with data.bytes, the following binary frame is stored there.
    json call(const std::string& cmd, const json& args, std::string* binary_out = nullptr);
    json raw(const std::string& text);    // sends arbitrary text, returns next reply
    void close();

private:
    TlsClient tls_;
    std::unique_ptr<TlsConn> conn_;
    std::unique_ptr<WsConn> ws_;
    json hello_;
    std::string observed_core_id_;
    int64_t next_id_ = 1;
    std::string last_role_;
    std::string pair_pem_;
    Bytes pair_sas_key_;
    int64_t reveal_id_ = 0;
    bool pair_pending_ = false;
};

struct StreamResult {
    json start, end;
    int64_t received = 0;
    double ended_at_ms = 0;   // monotonic time when the stream ended
    double first_byte_at_ms = 0;  // monotonic time of the first binary chunk, 0 if none
};

// Opens /stream, presents the ticket and passes every binary chunk to sink.
bool fetch_stream(const std::string& host, int port, const std::string& core_id, const std::string& ticket,
                  const std::function<bool(const uint8_t*, size_t)>& sink, StreamResult& out, std::string& err,
                  int per_chunk_delay_ms = 0);

// Decodes an Ogg Opus buffer fully. Returns false if it is not valid.
bool opus_decode_info(const std::string& data, double& seconds, int& channels, int64_t& samples48k);

double mono_ms_now();

} // namespace fidenne::client
