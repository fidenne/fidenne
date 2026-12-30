/* SPDX-License-Identifier: Apache-2.0 */
/*
 * fidenne_core_client.h — the one client library every Fidenne app uses to
 * receive music from a FIDENNE Core (protocols fidenne-core.1 and
 * fidenne-stream.1).
 *
 * The library does no I/O of its own ("sans-I/O"). The caller owns the TCP
 * connection and the TLS 1.3 handshake (Network.framework on Apple, OpenSSL
 * elsewhere) and moves bytes:
 *
 *   1. open TCP + TLS 1.3 to host:port; accept any certificate, but hand the
 *      server's P-256 public key (or its SPKI DER) and the 32-byte TLS
 *      exporter (label "EXPORTER-fidenne-core-1", no context) to
 *      fcc_session_tls_ready*. A key that does not match the pinned core_id
 *      is refused here (FCC_ERR_PIN): close the connection.
 *   2. loop: write everything fcc_session_take_output gives; feed every byte
 *      read from TLS to fcc_session_feed; drain fcc_session_next_event.
 *
 * WebSocket framing, the hello, pairing proofs, the auth signature message,
 * request ids and the stream messages all live here, so every platform
 * speaks exactly the same protocol.
 *
 * Threading: a session or a decoder is not shared between threads, except
 * that fcc_decoder_write/end_input (network side) and fcc_decoder_read_f32
 * (player side) may run on two different threads at once.
 *
 * Strings are NUL-terminated UTF-8. Event pointers stay valid until the next
 * fcc_session_next_event or fcc_session_free on that session.
 *
 * The ABI is append-only: new functions and enum values are added at the end
 * and FCC_ABI_VERSION goes up.
 *   ABI 1  the first release (pair, auth, requests, streams, decoder).
 *   ABI 2  contract v1.1: FCC_EV_EVENT (events.1 pushes, §6), FCC_EV_PAIR_PENDING
 *          and fcc_control_pair_request / fcc_pair_commit / fcc_pair_sas
 *          (pair.approve.1 commit-reveal SAS, §7.3), fcc_abi_version,
 *          fcc_session_events_ignored; "role" added to FCC_EV_PAIRED /
 *          FCC_EV_AUTHED JSON when the Core sends it; events.*, admin.* and
 *          device.forget return FCC_ERR_UNSUPPORTED from fcc_control_request
 *          when hello.features lacks events.1 / admin.1.
 *          Nothing of ABI 1 changed signature, but some ABI 1 calls are
 *          stricter: stream.end "complete" needs "bytes" equal to the bytes
 *          received (else FCC_EV_FAILED bad_stream_end); FAILED
 *          duplicate_stream_start and missing_stream_start; server JSON nested
 *          32 levels or deeper is FAILED bad_json; fcc_control_request returns
 *          FCC_ERR_ARG for pair.request and pair.reveal, and FCC_ERR_STATE
 *          while an approval is open.
 *          A vendored copy replaces this header and the sources together: a
 *          mixed build links (C symbols) and then breaks the stack, because
 *          fcc_control_pair_request and fcc_pair_sas changed signature between
 *          the provisional version and this one.
 *   ABI 3  pairing UI words, additive only: fcc_control_pair_ex (optional device name and platform on a code pairing, sent only to a
 *          Core whose hello names admin.1), fcc_session_has_feature, fcc_reply_retry_after_sec (pairing_locked wait). Nothing of
 *          ABI 2 changed.
 */
#ifndef FIDENNE_CORE_CLIENT_H
#define FIDENNE_CORE_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FCC_ABI_VERSION 3u
#define FCC_DEFAULT_PORT 19420
#define FCC_EXPORTER_LABEL "EXPORTER-fidenne-core-1"
#define FCC_EXPORTER_BYTES 32

typedef enum fcc_status {
    FCC_OK = 0,
    FCC_AGAIN = 1,          /* nothing yet: feed more bytes / wait */
    FCC_ERR_ARG = 2,        /* bad argument */
    FCC_ERR_STATE = 3,      /* not allowed in the current state */
    FCC_ERR_PROTOCOL = 4,   /* the peer broke the protocol; close */
    FCC_ERR_PIN = 5,        /* server key does not match the pinned core_id */
    FCC_ERR_CLOSED = 6,     /* session or stream is over */
    FCC_ERR_UNSUPPORTED = 7,/* e.g. a codec this build cannot decode */
    FCC_ERR_DECODE = 8      /* the audio data could not be decoded */
} fcc_status;

typedef enum fcc_event_type {
    FCC_EV_NONE = 0,
    FCC_EV_READY = 1,        /* control: hello received. json = hello message */
    FCC_EV_PAIRED = 2,       /* json = {"device_id","token","core_id"[,"role"]}; store all three */
    FCC_EV_AUTHED = 3,       /* json = auth reply data {"session_gen","core_id"[,"role"]} */
    FCC_EV_REPLY = 4,        /* request_id + json = whole reply {"id","result",...};
                                data = binary frame that followed (artwork), if any */
    FCC_EV_STREAM_START = 5, /* json = stream.start message */
    FCC_EV_STREAM_DATA = 6,  /* data = one chunk of the file */
    FCC_EV_STREAM_END = 7,   /* json = stream.end message */
    FCC_EV_FAILED = 8,       /* json = {"code": "..."}; the session is over */
    FCC_EV_CLOSED = 9,       /* the peer closed the WebSocket; the session is over */
    FCC_EV_EVENT = 10,       /* control: a server push (events.1, PROTOCOL §6), the whole frame
                                {"type":"event","topic","seq","lost","data"}. Delivered only
                                for topics the Core confirmed in its events.subscribe reply;
                                other pushes are dropped, so an app that never subscribes
                                never sees one. A subscribed push whose frame is broken (seq
                                missing or not above the last one, lost missing or negative,
                                data not an object or without its topic's keys) ends the
                                session (bad_event). Enum values are open (§6): a push with a
                                phase / change / reason / peer_class this build does not know
                                is dropped and counted (fcc_session_events_ignored). Only
                                keys and enum values are checked, not value types: the app
                                type-checks data. lost > 0: the Core dropped that many; fetch
                                the list again. */
    FCC_EV_PAIR_PENDING = 11 /* control: pair.reveal was accepted and the request is in front
                                of the admins. json = {"request_id","sas","expires_in_sec"};
                                show sas (6 digits, "ddd ddd") to the user, then wait for
                                FCC_EV_PAIRED or FCC_EV_REPLY */
} fcc_event_type;

typedef struct fcc_event {
    uint32_t type;           /* fcc_event_type */
    int64_t request_id;      /* FCC_EV_REPLY only, else 0 */
    const char* json;        /* NUL-terminated, may be NULL */
    size_t json_len;
    const uint8_t* data;     /* may be NULL */
    size_t data_len;
} fcc_event;

typedef struct fcc_session fcc_session;

/* ---- sessions -------------------------------------------------------- */

/* A /control session. expected_core_id is the pinned 64-hex core_id, or
 * NULL/"" only when pairing (server_proof then binds the observed key). */
fcc_session* fcc_control_new(const char* host, const char* expected_core_id);

/* A /stream session that presents ticket (from stream.request_ticket). */
fcc_session* fcc_stream_new(const char* host, const char* core_id, const char* ticket);

void fcc_session_free(fcc_session* s);

/* TLS is up. peer_point65 is the server's uncompressed P-256 public key
 * (04||X||Y, as SecKeyCopyExternalRepresentation gives it). */
uint32_t fcc_session_tls_ready(fcc_session* s, const uint8_t peer_point65[65], const uint8_t exporter[32]);
/* Same, with the certificate's SubjectPublicKeyInfo DER (OpenSSL). */
uint32_t fcc_session_tls_ready_spki(fcc_session* s, const uint8_t* spki_der, size_t spki_len, const uint8_t exporter[32]);

/* Bytes read from TLS. FCC_OK, or an error after which the session is over. */
uint32_t fcc_session_feed(fcc_session* s, const uint8_t* bytes, size_t len);

size_t fcc_session_output_size(const fcc_session* s);
/* Copies up to cap pending output bytes into buf and removes them. */
size_t fcc_session_take_output(fcc_session* s, uint8_t* buf, size_t cap);

/* 1 when the session is over and the transport may be closed once the
 * pending output is written. */
int fcc_session_is_done(const fcc_session* s);

/* Next event, or FCC_EV_NONE (returns 0 then, 1 when *out holds an event). */
int fcc_session_next_event(fcc_session* s, fcc_event* out);

/* The observed core_id (64 hex) once TLS is ready, else "". */
const char* fcc_session_core_id(const fcc_session* s);

/* Starts a clean WebSocket close. */
uint32_t fcc_session_close(fcc_session* s);

/* ---- control commands (after FCC_EV_READY) ---------------------------- */

/* Pairs with the code shown by `fidenne-core pair`. device_pub_point65 is the
 * device's own P-256 public key (04||X||Y). Answer: FCC_EV_PAIRED or
 * FCC_EV_REPLY with result "refused" (code: unauthenticated = wrong code, pairing_closed, ...). */
uint32_t fcc_control_pair(fcc_session* s, const char* code, const uint8_t device_pub_point65[65]);

/* fcc_control_pair with the device name and platform that a v1.1 Core records (PROTOCOL §7.2; the admin sees them in the device list).
 * name: the contract `name` format (UTF-8, 1-64 code points, no control or format characters; NFC is the app's job). platform:
 * windows, macos, linux, ios, ipados or android. NULL or "" leaves one out; a bad value is FCC_ERR_ARG. They are put on the wire
 * only when hello.features names "admin.1" (a v1 Core refuses unknown arguments with bad_request), so the caller may pass them
 * every time. The role of the new device arrives in FCC_EV_PAIRED when the Core sends one. */
uint32_t fcc_control_pair_ex(fcc_session* s, const char* code, const uint8_t device_pub_point65[65], const char* name, const char* platform);

/* 1 when the Core's hello named feature (e.g. "admin.1", "pair.approve.1"), else 0 (also before FCC_EV_READY). */
int fcc_session_has_feature(const fcc_session* s, const char* feature);

/* The wait a refused pair gives: data.retry_after_sec of a reply {"result":"refused","code":"pairing_locked","data":{"retry_after_sec":N}}
 * (the whole FCC_EV_REPLY json), an integer 1-900 (PROTOCOL §7.1). 0 when the reply is another refusal, carries no such key (a v1 Core
 * never does; the contract says to assume 60) or the value is out of range. */
int64_t fcc_reply_retry_after_sec(const char* reply_json);

/* Signs msg with the device key: ECDSA P-256 over SHA-256, DER signature
 * written to der (capacity *der_len on entry, length on return). 0 = ok. */
typedef int (*fcc_sign_fn)(void* ctx, const uint8_t* msg, size_t msg_len, uint8_t* der, size_t* der_len);

/* Authenticates a paired device. sign is called once, synchronously.
 * Answer: FCC_EV_AUTHED, or FCC_EV_REPLY with result "refused". */
uint32_t fcc_control_auth(fcc_session* s, const char* device_id, const char* token, fcc_sign_fn sign, void* ctx);

/* Sends {"id","cmd","args"}; args_json must be a JSON object ("{}" allowed).
 * The answer is FCC_EV_REPLY with the same request id. */
uint32_t fcc_control_request(fcc_session* s, const char* cmd, const char* args_json, int64_t* request_id);

/* ---- helpers ----------------------------------------------------------- */

/* core_id = SHA-256 hex of the SPKI DER of a P-256 key. out: 65 bytes. */
uint32_t fcc_core_id_from_p256(const uint8_t point65[65], char out_hex[65]);
/* SPKI DER (91 bytes) of a P-256 key. */
uint32_t fcc_spki_from_p256(const uint8_t point65[65], uint8_t out_der[91]);
/* Normalises a typed pairing code to its 12 symbols; out: 13 bytes. */
uint32_t fcc_normalize_pair_code(const char* in, char out[13]);

/* ---- pairing by admin approval (pair.request / pair.reveal, ABI 2) --------
 *
 * Contract v1.1 (docs/PROTOCOL.md §7.3, tests/contract/pairing_vectors.json),
 * a commit-reveal SAS:
 *
 *   commit       = SHA-256("fidenne-sas-c1" || device_nonce)
 *   pair.request {device_pub, commit, name, platform}
 *                -> accepted {request_id, core_nonce, expires_in_sec}
 *   pair.reveal  {request_id, device_nonce, sig}, sig = ECDSA-P256-SHA256 over
 *                "fidenne-pair-r1" || exporter || core_id (64 hex ASCII) ||
 *                device_nonce
 *                -> accepted {state:"pending"}, then with the same id
 *                   ok {device_id, token, core_id, server_proof, role}
 *                   or refused (denied, expired, ...)
 *   sas_key      = HMAC-SHA256(key exporter, "fidenne-sas-v1" || core_id ||
 *                  device SPKI DER (91) || device_nonce || core_nonce)
 *   sas          = big-endian uint64 of sas_key[0..8] mod 1000000, six
 *                  digits with leading zeros (shown as "ddd ddd")
 *   server_proof = HMAC-SHA256(key sas_key, "fidenne-pair-s2" || exporter ||
 *                  core_id || device_id)
 *
 * The device binds device_nonce before it sees core_nonce, so neither end of
 * a machine in the middle can search for matching SASes. The Core never sends
 * the SAS to the requesting device: this library computes it and the user
 * compares it with the admin's screen. */

/* Asks an admin of the Core for approval instead of typing a code. Only when
 * hello.features names "pair.approve.1" (else FCC_ERR_UNSUPPORTED: use a code).
 * device_nonce: 32 bytes fresh from the platform's CSPRNG (SecRandomCopyBytes,
 * RAND_bytes), never reused: an all-zero nonce or one this session already
 * committed to returns FCC_ERR_ARG. name: the contract's `name` format (UTF-8, 1-64
 * code points, no control or format characters; the app passes it in NFC).
 * platform: windows, macos, linux, ios, ipados or android. sign is called
 * once, synchronously, with the reveal message (same fcc_sign_fn as auth).
 * The library sends pair.reveal itself as soon as the Core accepts the
 * request. Answers in order: FCC_EV_PAIR_PENDING (the request is in front of
 * the admins; show the SAS), then FCC_EV_PAIRED, or FCC_EV_REPLY with result
 * "refused" (not_lan, not_claimed, busy, rate_limited, unauthenticated,
 * not_found, denied, expired, ...; request_id is the id of the refused
 * message) after which the device may ask again. While a pairing is open
 * every other command returns FCC_ERR_STATE (the Core would answer busy). */
uint32_t fcc_control_pair_request(fcc_session* s, const uint8_t device_pub_point65[65], const uint8_t device_nonce[32], const char* name,
                                  const char* platform, fcc_sign_fn sign, void* ctx);

/* commit of a device_nonce. For tests and the Core side. */
uint32_t fcc_pair_commit(const uint8_t device_nonce[32], uint8_t out[32]);

/* The SAS of one approval: out gets "012345" + NUL (7 bytes); sas_key_out
 * (may be NULL) the 32-byte sas_key. device_spki_der is the 91-byte P-256
 * SPKI. Apps read the SAS from FCC_EV_PAIR_PENDING; this is for tests and
 * the Core side (the admin's screen). */
uint32_t fcc_pair_sas(const uint8_t exporter[32], const char* core_id_hex, const uint8_t device_spki_der[91], const uint8_t device_nonce[32],
                      const uint8_t core_nonce[32], uint8_t sas_key_out[32], char out[7]);

/* Pushes of a subscribed topic dropped because an enum value in them (scan
 * phase, devices / pairing change, dropped reason, peer_class) is one this
 * build does not know: event enum values are open (PROTOCOL §6), so such a
 * push is ignored and counted, never fatal. For diagnostics. */
uint64_t fcc_session_events_ignored(const fcc_session* s);

/* FCC_ABI_VERSION of the built library (ABI 2 and later). */
uint32_t fcc_abi_version(void);

/* ---- decoder ----------------------------------------------------------- */

typedef struct fcc_decoder fcc_decoder;

typedef struct fcc_pcm_format {
    uint32_t rate_hz;
    uint32_t channels;
    uint32_t bits;           /* bits of the source (16, 24, 32); 0 if lossy */
    uint64_t total_frames;   /* of the whole file; 0 if unknown */
} fcc_pcm_format;

/* 1 if this build decodes codec ("flac", "wav", "aiff", "mp3", "opus"). */
int fcc_decoder_supports(const char* codec);

/* A decoder for one stream of codec. It decodes on its own thread from the
 * bytes written to it (the stream exactly as received: for an original seek,
 * the header bytes followed by the data from start_byte) into float32
 * interleaved PCM. max_input_bytes bounds the compressed buffer (0 = 4 MiB). */
fcc_decoder* fcc_decoder_new(const char* codec, size_t max_input_bytes);

/* Takes as many bytes as fit; *taken says how many. Never blocks. */
uint32_t fcc_decoder_write(fcc_decoder* d, const uint8_t* bytes, size_t len, size_t* taken);
/* No more input will come (stream.end). */
void fcc_decoder_end_input(fcc_decoder* d);
/* The format once the header is decoded: FCC_OK, FCC_AGAIN, or an error. */
uint32_t fcc_decoder_format(fcc_decoder* d, fcc_pcm_format* out);
/* Up to max_frames frames into out (channels * max_frames floats).
 * FCC_OK with *got > 0; FCC_AGAIN when nothing is ready yet; FCC_ERR_CLOSED
 * when everything was read; FCC_ERR_DECODE / FCC_ERR_UNSUPPORTED on failure. */
uint32_t fcc_decoder_read_f32(fcc_decoder* d, float* out, uint32_t max_frames, uint32_t* got);
/* Frames decoded and handed out so far. */
uint64_t fcc_decoder_frames_read(const fcc_decoder* d);
void fcc_decoder_free(fcc_decoder* d);

#ifdef __cplusplus
}
#endif
#endif
