/* SPDX-License-Identifier: Apache-2.0 */
/*
 * fidenne_core_runtime.h — a small blocking, thread-safe C API over the
 * shared client library and its OpenSSL transport, built as one shared
 * library (fidenne_core_bridge: a DLL on Windows). It is for apps that have
 * no TLS stack of their own with a TLS exporter (the Windows Flutter app
 * calls it by FFI). The Mac app keeps using fidenne_core_client directly
 * with Network.framework.
 *
 * Everything protocol-related stays in fidenne_core_client; this layer only
 * owns sockets, threads and timeouts:
 *
 *   - fcr_pair:       one pairing, start to end, on the calling thread.
 *   - fcr_client_*:   one signed-in /control connection with its own pump
 *                     thread. fcr_client_request may be called from any
 *                     thread; requests are paced under the Core's limit of
 *                     20 requests per second.
 *   - fcr_play_*:     one original (or Opus) stream, received and decoded on
 *                     its own threads. fcr_play_read hands out float32 PCM
 *                     with the exact frame count a player declared: frames
 *                     before the place asked for are dropped, a stream that
 *                     starts after it is padded with silence in front, and a
 *                     decoder that ends a little short (at most half a second)
 *                     is padded at the end. A stream that breaks off earlier
 *                     reports FCR_ERR_DECODE, so the player ends the session
 *                     as a damaged file rather than playing silence.
 *
 * Audio is never written to disk. Strings are NUL-terminated UTF-8; every
 * char* or uint8_t* this API hands out is freed with fcr_free.
 *
 * The ABI is append-only: new functions are added at the end and
 * FCR_ABI_VERSION goes up.
 */
#ifndef FIDENNE_CORE_RUNTIME_H
#define FIDENNE_CORE_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(FCR_BUILDING_DLL)
#    define FCR_API __declspec(dllexport)
#  elif defined(FCR_STATIC)
#    define FCR_API
#  else
#    define FCR_API __declspec(dllimport)
#  endif
#else
#  define FCR_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FCR_ABI_VERSION 3u

typedef enum fcr_status {
    FCR_OK = 0,
    FCR_AGAIN = 1,       /* nothing yet: call again shortly */
    FCR_CLOSED = 2,      /* every declared frame was handed out: end the stream */
    FCR_ERR = 3,         /* failed; see the error text */
    FCR_ERR_DECODE = 4   /* the stream broke off or could not be decoded: end the session as damaged */
} fcr_status;

FCR_API uint32_t fcr_abi_version(void);

/* Starts what the process needs once (Winsock, OpenSSL). Safe to call more
 * than once and from any thread. 0 = ok. */
FCR_API int fcr_init(void);

/* Frees a string or buffer this API handed out. NULL is fine. */
FCR_API void fcr_free(void* p);

/* A new device key (P-256) as PKCS#8 PEM, for the app's secure store.
 * 0 = ok. */
FCR_API int fcr_key_generate(char** out_pem);

/* Pairs with the code shown by `fidenne-core pair` (the Core's 120-second
 * window). expected_core_id may be NULL/"" (a code typed by hand) or the
 * core_id from a scanned pairing URI. *out_json is always set:
 *   {"paired":true,"core_id":"<64 hex>","device_id":"...","token":"...",
 *    "role":"<owner|admin|listener, empty from a v1 Core>","meta_sent":false}
 *   {"paired":false,"code":"<reason>","retry_after_sec":0}   e.g. unauthenticated (a wrong code), pairing_closed,
 *      pairing_locked, not_lan, core_id_mismatch, connect, tls_handshake,
 *      timeout, bad_code_format. retry_after_sec (ABI 3) is the wait a pairing_locked refusal
 *      tells (1-900), else 0; the contract says to assume 60 s for a locked Core that gives none.
 * Returns 0 when paired. */
FCR_API int fcr_pair(const char* host, int port, const char* code, const char* key_pem, const char* expected_core_id, int timeout_ms,
                     char** out_json);

typedef struct fcr_client fcr_client;

/* Connects, checks the pinned core_id, signs in. NULL on failure, with
 * *out_err (may be NULL) set to a reason such as connect, core_id_mismatch,
 * unauthenticated, revoked, timeout. */
FCR_API fcr_client* fcr_client_open(const char* host, int port, const char* core_id, const char* device_id, const char* token,
                                    const char* key_pem, int timeout_ms, char** out_err);

/* Sends {"cmd","args"} and waits for the reply. Returns 0 with *out_json the
 * whole reply ({"id","result","data"|"code"...}) and, when a binary frame
 * followed (library.artwork), *out_data and *out_len. Otherwise FCR_ERR with
 * *out_json = {"error":"<reason>"} (timeout, closed, bad_args; ABI 2 also:
 * unsupported when the Core does not name the feature, or the failure code
 * such as bad_event when the session ended on a protocol break). out_data and
 * out_len may be NULL. */
FCR_API int fcr_client_request(fcr_client* c, const char* cmd, const char* args_json, int timeout_ms, char** out_json, uint8_t** out_data,
                               size_t* out_len);

/* 1 while the connection is up. */
FCR_API int fcr_client_alive(fcr_client* c);

/* Closes and frees. Waits for the pump thread. */
FCR_API void fcr_client_free(fcr_client* c);

typedef struct fcr_play fcr_play;

typedef struct fcr_play_info {
    uint32_t rate_hz;
    uint32_t channels;
    uint32_t bits;            /* of the source; 0 for a lossy stream */
    uint32_t reserved;
    uint64_t total_frames;    /* of the whole track: declare this to the player */
    uint64_t start_frame;     /* the first frame fcr_play_read hands out */
    int64_t actual_start_ms;  /* where the Core's stream began (a frame boundary near the place asked) */
    uint64_t actual_start_frame; /* the same in the stream's frames: before start_frame, those frames are dropped;
                                    after it, silence fills the gap */
} fcr_play_info;

/* Opens a /stream connection for a ticket from stream.request_ticket and
 * waits until the stream's format is known. start_frame is the place asked
 * for (0 = the start), counted at start_rate_hz (the player's own rate for
 * the track; 0 = the stream's rate). An Opus tier plays at 48 kHz, so the
 * place is converted to the stream's rate; info->start_frame is in the
 * stream's rate. duration_ms_hint is the track's length from the list, used
 * when the file states no frame count.
 * NULL on failure with *out_err set: unsupported_codec, connect, timeout,
 * damaged, stream_failed, core_id_mismatch, past_end. */
FCR_API fcr_play* fcr_play_open(const char* host, int port, const char* core_id, const char* ticket, const char* codec, uint64_t start_frame,
                                uint32_t start_rate_hz, int64_t duration_ms_hint, int timeout_ms, fcr_play_info* info, char** out_err);

/* Up to max_frames frames (channels * max_frames floats) into out.
 * FCR_OK with *got > 0; FCR_AGAIN; FCR_CLOSED (all declared frames handed
 * out); FCR_ERR_DECODE (broke off: end the session early). Never blocks. */
FCR_API int fcr_play_read(fcr_play* p, float* out, uint32_t max_frames, uint32_t* got);

/* Stops the stream and frees. */
FCR_API void fcr_play_free(fcr_play* p);

/* ---- added in ABI 2 ------------------------------------------------------ */

/* The next server push (events.1) on a client that sent events.subscribe
 * through fcr_client_request: {"type":"event","topic":"scan",...}. Waits up
 * to timeout_ms (0 = no wait). FCR_OK with *out_json; FCR_AGAIN when none
 * came; FCR_CLOSED when the connection is down and nothing is queued (with
 * {"type":"closed","code":"bad_event"} or another code in *out_json when the
 * session ended on a protocol failure, NULL on a normal close). At most
 * 256 pushes are kept; when older ones were dropped, the next call gives
 * {"type":"event","topic":"lost","data":{"count":n}} first. Any thread. */
FCR_API int fcr_client_next_event(fcr_client* c, int timeout_ms, char** out_json);

typedef struct fcr_pair_req fcr_pair_req;

/* Pairing by an admin's approval (pair.request / pair.reveal, contract v1.1
 * §7.3, commit-reveal SAS) instead of a code. Connects, commits to a fresh
 * random nonce, reveals it, and returns once the Core says the request is
 * pending, with
 *   {"pending":true,"core_id":"<64 hex>","request_id":"...","sas":"123456",
 *    "expires_in_sec":120}
 * in *out_json: show the SAS ("123 456") so the user can compare it with the
 * admin's screen. NULL on failure with {"paired":false,"code":"<reason>"}
 * (bad_args, connect, unsupported (no pair.approve.1: pair with a code),
 * not_lan, not_claimed, busy, rate_limited, unauthenticated, timeout, ...).
 * name (contract `name` format, NFC) and platform (windows, macos, linux, ios,
 * ipados, android) are required. See fidenne_core_client.h for the SAS. */
FCR_API fcr_pair_req* fcr_pair_request_open(const char* host, int port, const char* key_pem, const char* expected_core_id, const char* name,
                                            const char* platform, int timeout_ms, char** out_json);

/* Waits up to timeout_ms for the admin's answer. FCR_OK with *out_json as
 * fcr_pair's success JSON plus "role"; FCR_AGAIN when nothing came yet (call again, or
 * free to cancel); FCR_ERR with {"paired":false,"code":...} (denied,
 * expired, closed, server_proof_invalid). One thread at a time. */
FCR_API int fcr_pair_request_wait(fcr_pair_req* r, int timeout_ms, char** out_json);

/* Closes the connection (an unanswered request is withdrawn) and frees. */
FCR_API void fcr_pair_request_free(fcr_pair_req* r);

/* ---- added in ABI 3 (the Windows pairing screens) ------------------------ */

/* Before pairing: opens TLS, reads the Core's hello and closes, sending no pair and no auth. Returns 0 with *out_json
 *   {"ok":true,"core_id":"<64 hex>","protocol":"fidenne-core.1","pairing_open":true,"claimed":false,
 *    "features":["admin.1","pair.approve.1",...]}
 * pairing_open: a code window is open. claimed: an owner exists; null when the Core does not say (a v1 Core: unknown).
 * features: [] when the hello has none (a v1 Core: pair with a code, send no name or platform, no admin commands).
 * expected_core_id may be NULL/"" or the pinned 64-hex core_id; a Core with another key gives core_id_mismatch before
 * anything is read. timeout_ms bounds the wait for a silent peer during connect, TLS and the hello (0 = 5000, at most
 * 60000); it is not an overall deadline, a peer that sends a few bytes at a time can hold the call longer (a whole-call
 * deadline is a later card). Blocking: callers must not call it on a UI thread. Failure returns 1 with
 *   {"ok":false,"code":"<reason>"}   bad_args, connect, tls_handshake, core_id_mismatch, timeout, closed, bad_hello, ...
 * Safe on any thread (but not a UI thread); each call owns its connection and frees it before it returns. */
FCR_API int fcr_hello_probe(const char* host, int port, const char* expected_core_id, int timeout_ms, char** out_json);

/* fcr_pair with the device name and platform a v1.1 Core records (the admin sees them in admin.devices.list). name is the
 * contract `name` format (UTF-8, 1-64 code points, no control or format characters; the library does not NFC-normalise, the
 * caller must pass it in NFC), platform one of windows, macos,
 * linux, ios, ipados, android; NULL or "" leaves one out, an invalid one fails with code bad_args before anything is sent.
 * The library puts them on the wire only when this Core's hello names admin.1 (a v1 Core refuses unknown arguments), so the
 * app may pass them every time; the success JSON says whether it did ("meta_sent"). Same JSON as fcr_pair. */
FCR_API int fcr_pair_ex(const char* host, int port, const char* code, const char* key_pem, const char* expected_core_id, const char* name,
                        const char* platform, int timeout_ms, char** out_json);

#ifdef __cplusplus
}
#endif
#endif
