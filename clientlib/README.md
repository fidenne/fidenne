# Shared client library (`fidenne_core_client`)

The part of the Fidenne apps that talks to a Core: written once here, used by
the Mac app (through Network.framework) and the Windows app (through the
OpenSSL transport). It speaks `fidenne-core.1` / `fidenne-stream.1` exactly as
`docs/` and `src/` define them.

## What it does and does not do

| Inside the library | Left to the app |
|---|---|
| WebSocket handshake and framing (client side, masked) | TCP + TLS 1.3 (Network.framework, or `adapters/openssl`) |
| core_id pin check from the server key | getting the server key and the TLS exporter out of the TLS stack |
| hello check, pairing proof + server_proof check, auth message | keeping the device key and token in the OS secure store, signing |
| request ids, replies, artwork binary frames | rate pacing (stay under 20 requests/s) |
| stream session: ticket, start, data, end | pushing PCM to the playback engine |
| decoder: FLAC, WAV, AIFF, MP3, Ogg Opus (optional) → float32 PCM | resampling, queueing, UI |

It is "sans-I/O": the app feeds received bytes in and takes bytes to send out.
Nothing in it opens a socket, so the same code runs under any TLS stack.
It has no crypto library dependency of its own (SHA-1 only for the WebSocket
accept check, SHA-256 and HMAC for pairing); signatures are a callback.

## Using it

1. TCP connect to `host:19420`, TLS 1.3 only, no session resumption, no CA check.
2. `s = fcc_control_new(host, pinned_core_id)` (pass NULL only to pair).
3. After the handshake: `fcc_session_tls_ready(s, server_p256_point65, exporter32)`
   where the exporter is label `EXPORTER-fidenne-core-1`, no context, 32 bytes.
   A different key than the pin gives `FCC_ERR_PIN` and nothing is sent.
4. Loop: send `fcc_session_take_output`, feed received bytes with
   `fcc_session_feed`, handle `fcc_session_next_event`.
5. On `FCC_EV_READY`: `fcc_control_pair` (first time) or `fcc_control_auth`,
   then `fcc_control_request(s, "library.browse", "{...}", &id)`.
6. To play: `stream.request_ticket` → open a second connection with
   `fcc_stream_new(host, core_id, ticket)` → feed `FCC_EV_STREAM_DATA` bytes
   into `fcc_decoder_write` and read PCM with `fcc_decoder_read_f32`.
   `fcc_decoder_write` never blocks; it takes what fits (back-pressure).
   `library.track_meta` and `stream.request_ticket` need `client_platform`
   (`macos`, `windows`, `ios`, `linux`); Core decides tiers per platform.

`tools/fcc_tool.cpp` is a complete worked example on top of the OpenSSL transport.

### Server pushes, approval pairing and the stream end (additive, `fidenne-core.1`)

These follow contract v1.1 (`docs/PROTOCOL.md` §5–8); the `vectors` group of
`fcc-session-tests` (ctest `fcc-contract-vectors`) runs the Core's golden
vectors in `tests/contract/*.json` against this library.

- **Feature gating** (§8.4): the library reads `hello.features`. `events.*`,
  `admin.*` and `device.forget` return `FCC_ERR_UNSUPPORTED` when the Core does
  not name `events.1` / `admin.1`, and `fcc_control_pair_request` when it does
  not name `pair.approve.1` (a v1 Core: pair with a code).
- **Pushes** (`events.1`, §6): after the app sends `events.subscribe` with
  `fcc_control_request` and the Core confirms it, each
  `{"type":"event","topic","seq","lost","data"}` of a confirmed topic arrives as
  `FCC_EV_EVENT` (request id 0). Other pushes are dropped, so an app that never
  subscribes never sees one. A confirmed push whose frame is broken (`seq`
  rising from 1, `lost` ≥ 0, `data` an object with its topic's keys) ends the
  session with `bad_event`. Enum values in events are open: a push with a
  `phase`, `change`, `reason` or `peer_class` this build does not know is
  dropped and counted (`fcc_session_events_ignored`), never fatal. Value types
  inside `data` are not checked; the app type-checks them. `lost > 0` means the
  Core dropped pushes: fetch the list again.
- **Approval pairing** (`pair.approve.1`, §7.3, commit-reveal SAS):
  `fcc_control_pair_request` takes a fresh 32-byte `device_nonce` from the
  platform's CSPRNG, the device name and platform, and the same signer as
  `fcc_control_auth`. It sends `pair.request` with only the commit, sends
  `pair.reveal` (nonce + signature) as soon as the Core accepts, and gives
  `FCC_EV_PAIR_PENDING` with the six-digit SAS (computed here from the exporter,
  both nonces and the device key; the Core never sends it to the device) once the
  request is in front of the admins, then `FCC_EV_PAIRED` (with `role`) or a
  refusal reply. The formulas are in `fidenne_core_client.h`.
- **Pairing screens (ABI 3, additive)**: the words the Windows pairing UI needs before and during a code pairing.
  - `fcc_session_has_feature(s, "admin.1")`: whether the hello named a feature (the app reads the rest of the hello from
    `FCC_EV_READY`: `pairing_open`, `claimed`, `features`).
  - `fcc_control_pair_ex(s, code, pub, name, platform)`: `fcc_control_pair` plus the device name and platform a v1.1 Core
    records (§7.2). They are validated like `pair.request` (name format, platform enum; NULL or `""` leaves one out) and put on
    the wire **only when the hello names `admin.1`**: a v1 Core refuses unknown arguments, so the app may pass them every
    time. `FCC_EV_PAIRED` carries `role` when the Core sends it.
  - `fcc_reply_retry_after_sec(reply_json)`: the wait of a `pairing_locked` refusal (`data.retry_after_sec`, integer 1-900),
    given the whole `FCC_EV_REPLY` json; 0 when absent (a v1 Core never sends it: assume 60, §7.1) or out of range.
- **ABI**: `FCC_ABI_VERSION` is 3 (`fcc_abi_version()`); the list of what ABI 2 and 3
  added is at the top of `fidenne_core_client.h`. No ABI 1 function changed
  signature, but some ABI 1 calls are stricter: `stream.end` with
  `reason: complete` needs `bytes` equal to the bytes received (else
  `bad_stream_end`); `duplicate_stream_start` / `missing_stream_start`; server
  JSON nested 32 levels or deeper is `bad_json`; `fcc_control_request` refuses
  `pair.request` / `pair.reveal` (`FCC_ERR_ARG`) and anything while an approval
  is open (`FCC_ERR_STATE`).
- **Vendored copies** (the Windows and Apple apps): replace the header and the
  sources together, always from one upstream commit. The functions are C
  symbols, so a mixed copy links and then breaks the stack:
  `fcc_control_pair_request` and `fcc_pair_sas` changed signature between the
  provisional approval pairing and the contract v1.1 one.
- **Stream end**: `stream.end` with `reason: complete` counts only after
  `stream.start` and when `bytes` equals the binary bytes received; anything
  else ends the session with `bad_stream_end`. Other reasons (a ticket refusal,
  `cancelled`) still arrive as `FCC_EV_STREAM_END` for the caller to read.
- **Hostile server JSON**: every message is parsed with a 32-level depth limit
  and every field is type-checked before use (the library is built
  `JSON_NOEXCEPTION`, where a type error aborts). Strings from the app that are
  not UTF-8 are sent with U+FFFD instead of aborting.

## The blocking runtime for apps without a TLS exporter (`runtime/`, Windows)

`fidenne_core_bridge` is one shared library (`fidenne_core_bridge.dll` on
Windows) that exports only the `fcr_*` functions of
`runtime/fidenne_core_runtime.h`. It owns the sockets, threads and timeouts
on top of this library and the OpenSSL transport, so an app with no TLS stack
of its own (the Windows Flutter app, by FFI) never touches the protocol:

| Call | What it does |
|---|---|
| `fcr_key_generate` | new device key (P-256, PKCS#8 PEM) for the OS secure store |
| `fcr_pair` | one pairing, start to end; JSON answer with `core_id`, `device_id`, `token` or a refusal code |
| `fcr_client_open` / `fcr_client_request` | one signed-in control connection with its own pump thread; requests from any thread, paced under 20/s |
| `fcr_play_open` / `fcr_play_read` | one stream received and decoded on its own threads; float32 PCM with the exact frame count the player declared |
| `fcr_client_next_event` (ABI 2) | the next server push on a client that subscribed; at most 256 queued, a `lost` event reports drops |
| `fcr_pair_request_open` / `_wait` / `_free` (ABI 2) | approval pairing (commit-reveal, contract v1.1 §7.3; name and platform required): open returns the SAS once the request is pending, wait returns the pairing (with `role`) or the refusal |
| `fcr_hello_probe` (ABI 3) | before pairing: TLS + hello + close, no pair and no auth; JSON `{"ok":true,"core_id","protocol","pairing_open","claimed":bool\|null,"features":[...]}` (`claimed` null and `features` `[]` from a v1 Core); a pinned `core_id` that differs gives `core_id_mismatch`; `timeout_ms` (default 5 s, at most 60 s) bounds the wait for a silent peer; a peer that drips bytes can hold the call longer (an overall deadline is a later card), so do not call it on a UI thread |
| `fcr_pair_ex` (ABI 3) | `fcr_pair` plus device `name` and `platform` (sent only to a Core whose hello names `admin.1`; invalid values fail with `bad_args` before connecting; the library does not NFC-normalise, so the caller passes `name` in NFC). Success JSON adds `role` and `meta_sent`; every failure JSON carries `retry_after_sec` (the `pairing_locked` wait, else 0) — `fcr_pair` returns the same JSON |

`fcr_play_read` keeps the count exact the same way the Mac's feeder does:
frames before the place asked for are dropped, a stream that starts after it
(a FLAC seek starts at the next frame boundary) is padded with silence in
front, using the Core's `actual_start_frame`; a decoder that ends at most half
a second short is padded at the end, and a stream that breaks off earlier
returns `FCR_ERR_DECODE` so the player ends the session as damaged.

Building it alone (what the Windows app does):

```
cmake -S clientlib -B build-win -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake \
      -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build-win --config Release --target fidenne_core_bridge
```

Cross-compiled from Linux with mingw-w64 (how the cloud checks it; OpenSSL,
opus, ogg and opusfile built static into one sysroot first):

```
PKG_CONFIG_LIBDIR=<sysroot>/lib/pkgconfig cmake -S clientlib -B build-mingw -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=<mingw-toolchain.cmake> \
      -DOPENSSL_ROOT_DIR=<sysroot> -DOPENSSL_USE_STATIC_LIBS=ON \
      "-DCMAKE_SHARED_LINKER_FLAGS=-static -static-libgcc -static-libstdc++"
cmake --build build-mingw --target fidenne_core_bridge
```

The result imports only Windows system DLLs (ADVAPI32, CRYPT32, KERNEL32,
msvcrt, USER32, WS2_32) and exports exactly the 18 `fcr_*` functions.

OpenSSL 3 (Apache-2.0) is linked statically; Opus decoding uses libopusfile,
libopus and libogg (all BSD-3-Clause) when found. `tests/fcr_e2e.sh` runs the
bridge through `fcr-tool` against a real `fidenne-cored`.

## v1 limits (decided in the app integration plan)

- Originals decoded: FLAC, WAV, AIFF, MP3. Opus tiers with `FCC_WITH_OPUS`.
- ALAC/AAC originals are not decoded here (Core also sends them untouched when
  asked for Opus). The Mac app can add Apple's own decoder later.
- Float WAV is refused by Core itself (`needs_conversion`).

## Tests

- `fcc-unit-tests` (ctest `fcc-unit`): protocol and decoder checks against
  OpenSSL and libFLAC as independent references, with a hand-played server.
- `fcc-session-tests` (ctest `fcc-session`): the sessions against hostile and
  contract server JSON (depth limit, field types, stream end, pushes, approval
  pairing), no OpenSSL or Core needed; `fcc-session-tests <group|case>` runs a part.
- `fcr-unit-tests` (ctest `fcr-unit`): the runtime's exact-count rule and its
  argument checks, without a Core.
- `fcr-fake-core-tests` (ctest `fcr-fake-core`, POSIX): the pairing UI words through the real OpenSSL transport against an
  in-process fake Core (TLS 1.3 + WebSocket on 127.0.0.1): v1 and v1.1 hellos, the pin, hostile hellos, timeouts, nothing sent
  but a close, no leaks; name / platform only with `admin.1`, the role, `retry_after_sec` 60 then 120.
- `tests/fcr_e2e.sh <build-dir>` (root): the bridge against a real Core:
  pinning, pacing from several threads, the whole-list walk, and PCM that is
  sample for sample the file, also after seeks; Opus tiers; a quick stop.
- `tests/fcr_admin_e2e.sh <build-dir>` (root): managing a real Core through the bridge: what the hello says before sign-in,
  name and platform on pairing, an owner and a second admin, reading and changing, wrong codes, one device per window,
  a full Core. `FIDENNE_E2E_TOOL` runs it with an `fcr-tool` built from another version of this library.
- `tests/fcc_e2e.sh <build-dir>` (root): runs `fidenne-cored` on generated
  files, pairs with `fidenne-core pair`, and checks that the streamed original
  decoded here is sample-for-sample the same as the file decoded locally,
  also after a seek; plus Opus tiers, artwork, search and the album walk.

Licenses: everything bundled is MIT-0/public domain (dr_libs) or MIT
(nlohmann/json); libopusfile is BSD-3-Clause. See `THIRD_PARTY_NOTICES.md`.
