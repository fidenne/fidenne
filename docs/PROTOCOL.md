# FIDENNE Core 프로토콜 v1 (`fidenne-core.1` / `fidenne-stream.1`)

참조 구현: `src/core/listener.cpp`, `src/core/pairing.cpp`, `src/core/session.cpp`, `src/core/control.cpp`, 클라이언트 `client/client.cpp`.

§1–4는 v1.0(구현됨)이다. §5–8은 **계약 v1.1** — 같은 프로토콜 ID `fidenne-core.1` 안의 덧붙임(역할·관리 명령·이벤트·승인 페어링·발견·상태 페이지·거절 코드)이다. v1.1 항목은 서버가 `features`로 알릴 때만 쓴다(§8.4). 골든 벡터는 `tests/contract/*.json`, 운영자 안내는 [ADMIN.md](ADMIN.md).

## 1. 전송

- 하나의 TCP 포트(기본 19420, `FIDENNE_PORT`)에서 TLS 1.3만 받는다. 0-RTT·세션 티켓·세션 캐시 없음. 그룹 X25519, P-256.
- 서버 인증서는 P-256 자체 서명. **`core_id` = 서버 공개키 SubjectPublicKeyInfo(DER)의 SHA-256 16진수(64자)**. 클라이언트는 이 값으로 키를 고정(pin)하고 CA 검증은 하지 않는다.
- TLS exporter: 라벨 `EXPORTER-fidenne-core-1`, 컨텍스트 없음, 32바이트. 페어링 증명과 인증 서명에 묶어 중간자 중계를 막는다.
- TLS 위 WebSocket(RFC 6455).
  - `GET /control`, 하위 프로토콜 `fidenne-core.1` → 제어 평면
  - `GET /stream`, 하위 프로토콜 `fidenne-stream.1` → 미디어 평면
- 리스너는 사설 LAN(10/8, 172.16/12, 192.168/16, fc00::/7)과 Tailscale(100.64/10, fd7a:115c:a1e0::/48) 주소에만 하나씩 바인드한다. 와일드카드 주소는 쓰지 않는다. 주소 목록은 `FIDENNE_IFACE_POLL_SEC`(기본 5초)마다 다시 읽는다.

## 2. 제어 평면

연결되면 서버가 먼저 보낸다:

```json
{"type":"hello","protocol":"fidenne-core.1","core_id":"<hex64>","nonce":"<b64url 32B>","pairing_open":false}
```

요청과 응답:

```json
{"id":1,"cmd":"library.search","args":{"q":"..."}}
{"id":1,"result":"ok","data":{...}}
{"id":1,"result":"accepted","data":{...}}
{"id":1,"result":"refused","code":"not_found"}
```

- 요청 하나에 응답은 하나다. 유일한 예외는 v1.1 `pair.reveal`(중간 응답 + 최종 응답, §7.3)이고, 서버가 먼저 보내는 메시지는 구독한 이벤트뿐이다(§6).
- 최상위 키는 `id`(정수 또는 64바이트 이하 문자열), `cmd`, `args`만 허용. 모르는 키·모르는 인자·타입 불일치는 `bad_request`. 모르는 명령은 `unknown_command`.
- 메시지 최대 64 KiB, JSON 깊이 16 이하, 바이너리 프레임은 받지 않는다.
- 속도 제한: 세션당 초당 20요청, 티켓 발급 초당 2회. 넘으면 `rate_limited`.
- 인증 전 유휴 30초, 인증 후 유휴 10분이면 끊는다.

### 2.1 페어링 (`pair`)

조건: 관리자가 `fidenne-core pair`로 120초 창을 연 상태, 상대 주소가 사설 LAN(Tailscale·기타는 `not_lan`).

- 클라이언트는 P-256 키쌍을 만든다. `device_pub` = 공개키 SPKI DER(base64url).
- 코드 정규화: `-`·공백 제거, 대문자화, I/L→1, O→0. 결과 12글자(Crockford base32)가 HMAC 키다.
- `proof = HMAC-SHA256(code, "fidenne-pair-c1" ‖ exporter ‖ device_pub_der)`

```json
{"id":1,"cmd":"pair","args":{"device_pub":"...","proof":"..."}}
{"id":1,"result":"ok","data":{"device_id":"<26>","token":"<b64url 32B>","core_id":"<hex64>","server_proof":"..."}}
```

- 클라이언트 확인: `server_proof == HMAC-SHA256(code, "fidenne-pair-s1" ‖ exporter ‖ core_id ‖ device_id)`, 그리고 `core_id`가 TLS에서 본 키 지문과 같아야 한다.
- 잘못된 증명 3회면 60초 잠금(`pairing_locked`)과 함께 창이 닫힌다. 성공하면 창이 닫힌다(창 하나에 기기 하나). 창을 새로 연 뒤에 바로 전 창의 코드가 오면 추측이 아니라 늦은 코드이므로 세지 않고 `pairing_closed`로 거절한다.
- 서버는 토큰의 SHA-256만 `auth.db`에 저장한다.

### 2.2 인증 (`auth`)

`sig = ECDSA-P256-SHA256(device_key, "fidenne-auth-v1" ‖ nonce ‖ exporter)` (DER, base64url)

```json
{"id":2,"cmd":"auth","args":{"device_id":"...","token":"...","sig":"..."}}
{"id":2,"result":"ok","data":{"session_gen":12,"core_id":"..."}}
```

연결당 한 번만 시도할 수 있고, 실패하면 거절 코드를 보낸 뒤 끊는다(`unauthenticated`, `revoked`, `busy_session`). 인증할 때마다 기기의 `session_gen`이 올라가고, 예전 세대의 티켓은 무효가 된다.

### 2.3 명령

| 명령 | 인자 | 응답 |
|---|---|---|
| `core.info` | — | 버전, 프로토콜, 기능 목록 |
| `core.health` | — | 루트 상태(`roots_online`·`roots_offline`·`roots_unreadable`; `roots_offline`은 v1 뜻 그대로 온라인이 아닌 루트 전부(읽을 권한이 없는 루트 포함), v1.1에 더해진 `roots_unreadable`은 그중 읽을 권한이 없는 루트 수), 곡 수, 스캔 중 여부, 활성 스트림·트랜스코딩, 디스크 경고 |
| `library.browse` | `section`(home·recent·artists·albums·album_tracks·artist_albums), `id`, `cursor`, `limit`(1–100) | `items`, `next_cursor` |
| `library.search` | `q`(1–128바이트), `limit`(1–50) | `artists`, `albums`, `tracks` |
| `library.track_meta` | `track_id`, `client_platform`(필수) | 메타데이터, 형식, 플랫폼별 `tiers`. 파일이 사라진 곡은 제목·가수가 그대로이고 `status`가 `missing`이다(§2.5) |
| `library.artwork` | `artwork_hash`, `size`(thumb_256·full_1024) | JSON 응답 뒤 바이너리 프레임 1개(최대 2 MiB) |
| `stream.request_ticket` | `track_id`, `tier`(original·opus-256·opus-128), `start_ms`, `client_platform`(필수: windows·macos·linux·ios·ipados·android), `replaces_ticket` | `accepted` + `stream_ticket`, `ticket_id`, `effective_tier`, `codec_info`, `expires_in_sec`(30), `stream_path` |
| `stream.cancel` | `ticket_id` | 대기 티켓 삭제 또는 진행 중 스트림 중단. 같은 기기가 받은 티켓만 취소하며, 다른 기기의 것이면 `not_found` |
| `playlist.list` / `playlist.create` / `playlist.mutate` | 커서, 이름(1–64자), `op`(add·remove·move) | 서버 쪽 재생목록. `track_ids`에는 `missing`·`offline`인 곡도 그대로 있다(§2.5). 저장하거나 읽지 못하면(디스크 가득, 읽기 오류, 손상된 라이브러리) `busy`이고 **아무것도 바뀌지 않았다**. 클라이언트는 저장되지 않았다고 보여 주고 잠시 뒤 다시 시도한다. 계속 `busy`이면 경고(§5.4 `library_damaged`, `disk_low`)를 본다. `ok`는 디스크에 저장된 뒤에만 온다 |
| `download.request_ticket`, `library.changes_since` | — | v1에서는 `unsupported` |

`client_platform`이 없거나 위 여섯 값이 아니면 `bad_request`다.

응답에는 파일 경로·폴더 이름·루트 경로가 들어가지 않는다. 모든 ID는 `HMAC(core_secret, …)`에서 만든 26글자 소문자 Crockford base32다. `core_secret`은 `auth.db`에 있어서 `library.db`를 다시 만들어도 ID가 같다.

### 2.4 음질 단계 판정

| 원본 | 결과 |
|---|---|
| 손상 파일, 루트 오프라인 | `corrupt`, `offline` |
| DSD(DSF·DFF) | `dsd` |
| 44.1 kHz 미만 | `sample_rate_too_low` |
| 3채널 이상 | `channels` |
| 부동소수점 PCM | `needs_conversion` |
| 파일 크기나 수정 시각이 색인과 다름(재스캔 전에 바뀐 파일) | `changed`, 서버가 재스캔을 시작함 |
| ALAC·AAC를 macos·ios·ipados가 아닌 곳에서 요청 | `unsupported` |
| ALAC·AAC에 `start_ms > 0` | `unsupported` |
| MP3·AAC·ALAC에 Opus 요청 | `accepted`, `effective_tier: original`(손실 원본을 다시 압축하지 않음) |
| `start_ms`가 길이 이상 | `bad_request` |

Opus 변환 대상은 FLAC·WAV·AIFF다. 48 kHz로 리샘플링, CBR, 복잡도 8, Ogg 컨테이너. 디스크에 쓰지 않는다.

### 2.5 곡 ID와 사라진 파일 (v1.1에서 더함)

- `track_id`는 녹음을 따라간다. 파일을 옮기거나 이름을 바꾸거나 태그를 고쳐도 ID는 그대로다. 같은 녹음인지는 소리 데이터의 지문(형식, 길이, 세 곳의 표본)으로 판단하고, 태그만 같아서는 같은 곡으로 보지 않는다.
- 같은 파일이 여러 개면 ID는 **예전 자리가 빈** 쪽을 따라간다. 이미 있던 사본이나 새로 만든 사본은 자기 ID를 갖는다. 빈 자리가 여럿이면 재생목록에 있거나 방금 자리를 떠난 곡이 먼저고, 그다음은 태그와 파일 이름이 같은 곡이다. 같은 자리에서 두 파일의 지문이 서로 다르면 제목이 같고 가수가 다르지 않을 때만 같은 곡으로 본다.
- 스캔에서 파일이 없어진 곡과 폴더를 뺀 곡은 지워지지 않고 `status: "missing"`이 된다. 목록·검색·곡 수에는 나오지 않지만 `library.track_meta`는 제목·가수와 함께 답하고(`tiers`의 값은 모두 `not_found`), 티켓 요청은 v1과 같이 `not_found`다. 파일이 돌아오면(다른 자리여도) 같은 ID로 다시 `online`이다. `missing`을 모르는 클라이언트는 재생할 수 없는 곡으로 보면 된다.
- 루트가 없거나 비어 있으면(디스크가 빠짐) 그 곡은 `offline`이다. 사라진 것으로 보지 않으므로 ID가 사본으로 넘어가지 않는다. 그 루트의 곡일 수 있는 새 파일이 다른 루트에 있으면 처음 두 번의 스캔(약 5분) 동안은 목록에 넣지 않고 기다린다. 그 자리에 있던 다른 곡은 그동안 `missing`이다(ID와 플레이리스트 항목은 남고, 그 곡의 파일이 다시 보이면 돌아온다). 그사이 루트가 돌아오면 옮긴 곡은 ID를 지킨다. 더 오래 돌아오지 않으면 새 파일은 새 ID를 받고, 나중에 루트가 돌아왔을 때 옮긴 곡의 옛 ID는 `missing`으로 남는다.
- 파일을 읽지 못한 것(디스크 오류, 읽기 프로그램이 멈춤)은 손상이 아니다. 아는 곡은 그대로 두고 다음 스캔에서 다시 읽는다. 읽기 프로그램을 세 번의 스캔에서 연달아 멈추게 한 파일과 내용이 음악이 아닌 파일만 `corrupt`이고, 파일이 바뀌면 다시 읽는다. 옮긴 곡의 예전 자리에 손상되었거나 세 번 넘게 읽지 못한 다른 파일이 있으면 ID는 옮긴 파일을 따라간다.
- 무음(압축된 무음 포함)이나 단순한 반복음으로 지문을 얻지 못했거나, 업데이트 뒤 옛 지문을 다시 읽어야 할 때는 같은 경로라도 파일 크기·수정 시각·오디오 구간·재생 시간·코덱·제목·가수·앨범이 모두 일치해야 기존 ID를 유지한다.
- 재생목록의 항목은 스캔이나 폴더 빼기로 없어지지 않는다. 사용자가 `playlist.mutate`의 `remove`로만 뺀다. `missing`인 곡도 옮기고 뺄 수 있다.

## 3. 미디어 평면

1. `/stream`에 연결하고 5초 안에 텍스트 프레임 `{"ticket":"<stream_ticket>"}`를 보낸다.
2. 서버가 확인한다: 한 번만 쓸 수 있고, 30초 안이어야 하며, 발급한 세션이 살아 있고 `session_gen`이 같아야 한다.
3. 시작 메시지:

```json
{"type":"stream.start","ticket_id":"...","effective_tier":"original","codec_info":{...},
 "header_bytes":8416,"start_byte":83305,"end_byte":156820,"total_bytes":156820,"actual_start_ms":6060,
 "actual_start_frame":267264,"seek_exact":true}
```

   `actual_start_frame`(v1.1에서 더한 키, 정수)은 보내는 소리의 첫 샘플 프레임 번호로, 그 곡의 샘플레이트로 센다. `original`에서 정확히 알 때만 있다: `start_ms = 0`이면 `0`, FLAC·WAV·AIFF 시크면 그 프레임. MP3 시크(추정)와 Opus에는 없다. `actual_start_ms`는 이 값을 밀리초로 **내림**한 것이라 최대 1 ms 어긋난다. 샘플 단위로 맞추는 클라이언트는 이 키가 있으면 이 키를, 없으면 `actual_start_ms`를 쓴다. 모르는 클라이언트는 무시한다.

4. 64 KiB 바이너리 프레임으로 데이터.
5. 끝 메시지 `{"type":"stream.end","bytes":N,"reason":"complete"}` 뒤 닫기.

끝 사유: `complete`, `cancelled`, `io_error`, `decode_error`, `peer_closed`, `ticket_invalid`, `ticket_expired`, `revoked`, `offline`, `not_found`, `changed`, `busy_stream`, `busy_transcode`. `changed`는 티켓을 받은 뒤 파일이 바뀌었거나, 읽는 도중 형식(채널·샘플레이트)이 색인과 달라진 경우이며 서버가 재스캔을 시작한다. 기기를 해제하면 서버는 그 기기의 제어·미디어 소켓을 바로 끊는다(이때는 끝 메시지 없이 연결이 닫힌다).

### 3.1 `original` 시크

- `start_ms = 0`: 파일 전체를 그대로 보낸다(SHA-256이 원본과 같다).
- ALAC·AAC는 v1에서 원격 시크를 지원하지 않는다. Apple 수신기는 `start_ms = 0`으로 새 티켓을 받아 원본을 처음부터 수신하고, 로컬 MP4 디코더에서 원하는 위치로 이동한다.
- `start_ms > 0`: `[0, header_bytes)`를 먼저 보내고, 이어서 `[start_byte, end_byte)`를 보낸다.
  - WAV·AIFF: 샘플 단위로 정확하다(`block_align` 정렬).
  - FLAC: libFLAC로 찾은 위치에서 다음 프레임 경계부터 보낸다. `actual_start_ms`는 그 프레임의 시작 시각이다.
  - MP3: Xing TOC가 있으면 그것으로, 없으면 CBR 비례로 추정한 뒤 프레임 동기 바이트로 맞춘다. `seek_exact: false`.
- 헤더 안의 데이터 길이 필드는 원본 그대로다. 수신 디코더는 받은 바이트 수로 끝을 판단해야 한다.

### 3.2 스트림 종료와 마지막 프레임

`FCC_EV_STREAM_END`는 끝 메시지를 받았다는 뜻이다. 세션은 원래 JSON을 전달한다. 정상 완료에는 `stream.start`가 한 번 있어야 하고, 그 뒤에 받은 바이너리 메시지 길이의 합이 `stream.end.bytes`와 같아야 한다. 시크 때 다시 보낸 헤더도 합산한다. 시작 전 데이터, 중복 시작, 사유 누락·빈 문자열·잘못된 형식, 완료 바이트 수 불일치는 `FCC_EV_FAILED`다. 티켓 거절 등 실패 사유는 시작 전에도 올 수 있다.

| 수신 결과 | 재생을 여는 중에 확인한 실패 (`out_err`) | 재생 중 `fcr_play_read` |
|---|---|---|
| `reason == "complete"`이고 위 조건 충족 | — | 디코더 정상 종료까지 확인한 뒤 마지막 프레임을 반환하고 다음 호출부터 `FCR_CLOSED` |
| `reason == "cancelled"` | `stream_cancelled` | `FCR_ERR` |
| 그 밖의 사유(알 수 없는 값 포함) 또는 세션 오류 | `stream_failed` | `FCR_ERR_DECODE` |
| 끝 메시지 전 WebSocket 닫기 또는 전송 단절 | `stream_disconnected` | `FCR_ERR_DECODE` |

- 호출자는 선언된 프레임 수에 도달하면 바로 멈출 수 있다. 따라서 런타임은 마지막 한 프레임을 보류하고 그 앞까지는 `FCR_OK`로 전달한다. 완료 확인을 기다리는 동안 줄 프레임이 없으면 `FCR_AGAIN`이다. 남는 PCM은 버리면서 디코더 종료를 확인한다. 끝 메시지 뒤의 연결 종료는 이미 받은 사유를 바꾸지 않는다.
- 정상 완료와 디코더의 정상 EOF가 모두 확인되고, 시크로 앞부분을 버린 뒤 실제 PCM이 한 프레임 이상 나왔을 때만 끝의 부족분을 무음으로 채운다. 한도는 재생 샘플레이트의 절반(내림)이다. 이를 넘거나 디코더가 실패하면 `FCR_ERR_DECODE`다. 시크 경계가 요청보다 늦을 때의 앞쪽 무음은 별도의 위치 보정이다.
- 취소·오류·단절을 확인하면 남은 데이터와 보류 프레임을 버리고 무음을 덧붙이지 않는다. 이미 돌려준 프레임은 유효하다. `FCR_OK`일 때만 `got > 0`이고 나머지는 `got == 0`이다.

<details>
<summary>Linux에서 종료 회귀 시험 실행</summary>

런타임 헤더와 브리지 빌드 대상이 있는 소스 트리의 루트에서 실행한다. Python 3.8 이상과 OpenSSL 3을 사용한다. 실제 서버와 재생 장치 대신 로컬 TLS/WebSocket 서버가 합성 WAV를 보내고 첫 읽기 뒤에 끝 메시지를 보낸다. 출력 열은 사유, 부족 프레임, 바이트 수 오차, 끝 메시지 전 반환량, 대기 상태, 최종 상태, 총 반환량이다.

```sh
cmake -S clientlib -B build -DFCC_WITH_OPUS=OFF -DFCC_BUILD_BRIDGE=ON
cmake --build build --target fidenne_core_bridge
sed -n '/^```python stream-end-test$/,/^```$/{ /^```/d; p; }' docs/PROTOCOL.md | python3 -
```

```python stream-end-test
import base64, ctypes as c, hashlib, io, json, socket, ssl, subprocess, tempfile, time, wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

lib = c.CDLL("build/fidenne_core_bridge.so")
P, S, I, U = c.c_void_p, c.c_char_p, c.c_int, c.c_uint
lib.fcr_play_open.argtypes = [S, I, S, S, S, c.c_uint64, U, c.c_int64, I, P, c.POINTER(S)]
lib.fcr_play_open.restype = P
lib.fcr_play_read.argtypes = [P, P, U, c.POINTER(U)]
lib.fcr_play_free.argtypes = lib.fcr_free.argtypes = [P]
lib.fcr_play_free.restype = lib.fcr_free.restype = None

tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
with tempfile.TemporaryDirectory() as tmp:
    key, cert = Path(tmp)/"key", Path(tmp)/"crt"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-nodes", "-subj", "/CN=local", "-keyout", key, "-out", cert], check=True)
    tls.load_cert_chain(cert, key)
    spki = subprocess.check_output(["openssl", "pkey", "-in", key, "-pubout", "-outform", "DER"])
    pin = hashlib.sha256(spki).hexdigest().encode()

def frame(data):
    if isinstance(data, dict):
        data = json.dumps(data).encode()
        return bytes([129, len(data)]) + data
    if len(data) < 126:
        return bytes([130, len(data)]) + data
    return b"\x82\x7e" + len(data).to_bytes(2, "big") + data

def check(reason, short=0, delta=0, open_error=None, empty=False):
    audio = io.BytesIO()
    with wave.open(audio, "wb") as w:
        w.setparams((1, 2, 8000, 0, "NONE", ""))
        w.writeframes(b"\x00\x40" * (1024 + short))
    wav = audio.getvalue()[:44 if empty else 44 + 2048]
    with socket.create_server(("127.0.0.1", 0)) as listener, ThreadPoolExecutor(1) as pool:
        listener.settimeout(4)
        err = S()
        future = pool.submit(lib.fcr_play_open, b"127.0.0.1", listener.getsockname()[1], pin,
                             b"ticket", b"wav", 0, 0, 0, 3000, None, c.byref(err))
        with tls.wrap_socket(listener.accept()[0], server_side=True) as peer:
            peer.settimeout(4)
            head = b""
            while b"\r\n\r\n" not in head:
                part = peer.recv(4096)
                assert part
                head += part
            nonce = head.split(b"Sec-WebSocket-Key: ")[1].split(b"\r\n")[0]
            accept = base64.b64encode(hashlib.sha1(nonce + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
            peer.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         b"Sec-WebSocket-Protocol: fidenne-stream.1\r\nSec-WebSocket-Accept: " + accept + b"\r\n\r\n")
            assert peer.recv(4096)
            end = {"type":"stream.end", "bytes":len(wav)+delta}
            if reason is not ...:
                end["reason"] = reason
            def finish():
                if reason is None:
                    peer.close()
                else:
                    peer.sendall(frame(end))
            if open_error:
                end["bytes"] = 0
                finish()
                p = future.result()
                print("open", reason, err.value)
                ok = not p and err.value == open_error
                lib.fcr_free(err)
                lib.fcr_play_free(p)
                return ok
            peer.sendall(frame({"type":"stream.start"}) + frame(wav))
            if empty:
                finish()
            p = future.result()
            assert p, err.value
            try:
                pcm, got, samples = (c.c_float * 1024)(), U(), []
                def read():
                    limit = time.monotonic() + 3
                    while time.monotonic() < limit:
                        rc = lib.fcr_play_read(p, pcm, 1024, c.byref(got))
                        assert (rc == 0) == (got.value > 0)
                        samples.extend(pcm[:got.value])
                        if rc != 1:
                            return rc
                    raise TimeoutError
                if empty:
                    return read() == 4 and not samples
                assert read() == 0
                before = len(samples)
                wait = lib.fcr_play_read(p, pcm, 1024, c.byref(got))
                finish()
                while (rc := read()) == 0:
                    pass
                success = reason == "complete" and not delta and short <= 4000
                expected = 2 if success else 3 if reason == "cancelled" else 4
                prefix = 1024 if short else 1023
                want = [0.5] * (1024 if success else prefix) + [0.0] * (short if success else 0)
                print(reason, short, delta, before, wait, rc, len(samples))
                return (before, wait, rc, samples) == (prefix, 1, expected, want)
            finally:
                lib.fcr_play_free(p)

results = [check(r) for r in ("complete", "io_error", "cancelled", None, "unknown", 42, "", ...)]
results += [check("complete", delta=-1), check("decode_error", 1), check("complete", 4000), check("complete", 4001)]
results += [check("complete", open_error=b"stream_failed"), check("ticket_invalid", open_error=b"stream_failed"),
            check("cancelled", open_error=b"stream_cancelled"), check(None, open_error=b"stream_disconnected")]
results.append(check("complete", empty=True))
assert all(results), results
print(len(results), "passed")
```

</details>

## 4. 관리 소켓 (로컬 CLI 전용)

`$FIDENNE_CONFIG_DIR/run/admin.sock`(디렉터리 0700, 소켓 0600). 한 줄 JSON 요청, 한 줄 응답. 명령: `status`, `pair.open`, `pair.status`, `devices.list`, `devices.revoke`, `rescan`, `diag.export`. 네트워크에서는 접근할 수 없다.

---

# 계약 v1.1 (§5–8)

v1.1은 **구현 전 계약**이다. 각 항목은 해당 기능 카드(관리 명령, 이벤트, 클레임·승인 페어링, 발견, 상태 페이지)가 구현하고, 구현한 서버만 그 기능 이름을 `features`에 넣는다. 표의 모든 명령은 `tests/contract/words.json`에 인자 규격·최소 역할·거절 코드가 있고, `tests/contract/messages.json`에 성공 예와 거절 예가 있다. 문서와 벡터가 다르면 둘 다 고치기 전에는 어느 쪽도 맞다고 보지 않는다.

예시 주소는 문서용 범위(RFC 5737 `192.0.2.0/24`·`198.51.100.0/24`, RFC 3849 `2001:db8::/32`)다. 실제 서버는 §1의 사설 LAN·Tailscale 주소만 바인드한다.

## 5. 역할과 관리 명령

### 5.1 역할

| 역할 | 누가 | 할 수 있는 것 |
|---|---|---|
| `owner` | 클레임한 기기(§7.1). 클레임 뒤에는 언제나 정확히 하나 | `admin`의 모든 것 + 소유권 넘기기 |
| `admin` | owner나 admin이 관리자로 들인 기기, v1에서 페어링한 기기(아래 이전 규칙) | `admin.*`, 모든 이벤트 주제 |
| `listener` | 승인·추가 페어링의 기본 역할 | v1 명령(탐색·검색·스트림·재생목록), 이벤트 `scan`·`health` |

- 역할은 `auth.db`(스키마 v2)의 기기 행에 저장한다. 인증 응답과 `core.info`에 `role`이 붙는다(§8.4).
- **"클레임됨"의 정의는 하나다: 해제되지 않은 `owner` 기기가 있다.** 클레임 창(§7.1), `not_claimed`(§7.3), `hello.claimed`, TXT `st`(§8.1), 상태 페이지 `state:"unclaimed"`(§8.2)는 모두 이 정의를 쓴다. 클레임 뒤 owner를 없애는 길은 없다: 네트워크도 CLI도 owner를 해제·강등하지 못하고 넘기기만 한다(§5.1 owner 보호, ADMIN.md §8).
- **이전 규칙(스키마 v1 → v2):** 이전 전에 `auth.db` 백업을 먼저 만든다. 해제되지 않은 기기 중 **가장 최근에 연결한 기기(`last_seen_at`이 가장 큼, 같으면 먼저 페어링한 기기) 하나가 `owner`**, 나머지는 `admin`이 된다(v1에서는 셸 접근이 있는 사람만 페어링 창을 열 수 있었다). 오래 안 쓴 기기가 owner가 되지 않게 하려는 것이다. 앱은 owner가 30일 넘게 연결하지 않았으면 그 사실과 복구 방법(ADMIN.md §3)을 관리자에게 보여 준다. 기기가 없으면 owner 없이 이전하고 클레임 창 규칙(§7.1)을 따른다. 해제된 기기는 `listener`로 남기고 계속 해제 상태다.
- **owner 보호:**
  - owner는 다른 기기가 해제·강등할 수 없다(`forbidden`).
  - owner는 자기 자신을 해제·강등할 수 없다(`forbidden`). 넘기려면 다른 기기에 `admin.devices.set_role {role:"owner"}`를 보낸다. 그 기기가 owner가 되고 보낸 기기는 같은 트랜잭션에서 `admin`이 된다.
  - 모든 관리 기기를 잃었을 때의 복구는 호스트 접근(§7.1 `config/claim` 파일 또는 관리 소켓 `fidenne-core claim`)뿐이다. 네트워크로는 owner를 새로 만들 수 없다.
- admin은 다른 admin·listener의 이름·역할을 바꾸고 해제할 수 있다. `admin`이나 `listener`로만 정할 수 있고 `owner`는 owner만 줄 수 있다.
- **로그아웃:** 어느 역할이든 `device.forget`(인자 없음, 최소 역할 `listener`, 자기 기기만)으로 자기 기기를 해제한다. owner는 `forbidden`(먼저 넘긴다). 응답 `ok {}`을 보낸 뒤 서버가 그 기기의 연결을 모두 닫는다. 응답이 닫힘에 묻혀 도착하지 않을 수 있다. 클라이언트는 연결이 응답 없이 끊기면 한 번만 다시 연결해 `auth`를 보내고, `revoked`가 오면 해제가 이루어진 것이므로 성공으로 보고 토큰을 지운다(다른 결과면 해제되지 않은 것이다). admin이 `admin.devices.revoke`로 자기 기기를 지정해도 같다.

### 5.2 처리 순서

세션 명령의 판정 순서는 v1과 같고 역할 검사가 끝에 붙는다. 같은 요청에 여러 이유가 겹치면 먼저 걸린 것 하나만 보낸다.

1. 인증 전 연결: `pair`·`auth`·`pair.request`·`pair.reveal`이 아닌 명령은 인자와 상관없이 `unauthenticated`. 인증된 세션에서 이 네 인증 전 명령을 보내면 인자와 상관없이 `unknown_command`(세션의 명령 표에 없다).
2. `rate_limited`(세션당 초당 20요청) → `unknown_command` → `bad_request`(인자 규격) → 티켓 속도 제한 → `revoked`.
3. **`forbidden`**: 호출 기기의 역할이 명령의 최소 역할보다 낮다(`admin.*`를 `listener`가 보냄 등).
4. 명령별 판정(아래 표의 거절 코드).

인자 규격은 v1의 규칙을 넓힌 것이다. 모르는 인자·필수 인자 없음·타입 불일치·범위 밖·형식 위반은 모두 `bad_request`다. 타입: `str`(UTF-8, 기본 512바이트 이하), `int`(정수, 소수 불가), `bool`, `str_list`(문자열 배열), `object`. 형식: `id26`(26글자 소문자 Crockford base32), `hex64`, `b64url`, `p256spki`(base64url로 91바이트: 압축하지 않은 P-256 공개키의 SPKI DER, 앞 27바이트 `3059301306072a8648ce3d020106082a8648ce3d03010703420004` 고정), `name`(올바른 UTF-8, NFC, 1–64코드포인트, 유니코드 일반 범주 Cc·Cf·Zl·Zp 문자 없음 — C0·C1 제어 문자, U+200B–200F, 방향 재정의 U+202A–202E·U+2066–2069, U+FEFF 등. 유니코드 버전은 고정하지 않으므로 이 범주 검사는 **서버 쪽이 정본**이다. 클라이언트는 가능한 만큼만 미리 검사하고 서버의 `bad_request`를 따른다), `core_name`(`name` 규칙 + UTF-8 63바이트 이하, DNS-SD 인스턴스 이름 한도). "둘 중 정확히 하나" 같은 조합 규칙도 인자 규격에 들고 어기면 `bad_request`다.

### 5.3 관리 명령 (`admin.1`, 최소 역할 `admin`)

모든 `admin.*`는 공통 거절 `bad_request`·`rate_limited`·`revoked`·`forbidden` 외에 아래 코드를 쓴다. 응답의 경로·폴더 이름 규칙: **전체 경로는 절대 보내지 않는다.** 관리자에게만 경로의 마지막 구성 요소(`label`)를 보낸다. 시각은 유닉스 밀리초(`*_ms`), 없으면 `null`.

| 명령 | 인자 | 응답 `data` | 명령별 거절 |
|---|---|---|---|
| `admin.status` | — | `core_id`, `name`, `version`, `protocol`, `build`, `arch`, `os`, `host_type`(`headless`·`app`), `uptime_sec`, `serving`, `bind_mode`, `addresses`(`[{address, class}]`, `class`는 `lan`·`tailscale`), `discovery`, `status_page`, `schema`(`{library, auth}`), `last_backup_ms`, `reporting?` | — |
| `admin.health` | — | `roots_online`, `roots_offline`(읽을 수 없는 루트는 빼고 셈), `roots_unreadable`, `tracks`, `scanning`, `active_streams`, `active_transcodes`, `max_streams`, `max_transcodes`, `rss_bytes`, `cpu_percent`(자기 프로세스, 최근 60초 평균), `config_disk_free_mb`, `warnings`(§5.4) | — |
| `admin.folders.list` | — | `folders`: `[{root_id, label, state, tracks, last_scan_ms, auto_added, locked, reason?}]`(`reason`은 `state`가 `offline`·`unreadable`일 때만 `unreachable`·`io_error`·`empty`·`moved`·`unreadable` 중 하나이며 모르는 값은 무시한다. `state`는 `online`·`offline`·`unreadable`·`scanning`, `locked`는 환경 변수로 정해진 루트), `max_folders`(32) | — |
| `admin.folders.candidates` | `refresh?`(bool) | `candidates`: `[{cand_id, label, est_tracks, readable}]`, `detecting`(bool), `detected_ms` | `rate_limited`(`refresh:true`가 30초 안에 다시 옴), `locked` |
| `admin.folders.browse` | `dir_id?`(id26, 없으면 맨 위) | `dir_id`, `label`, `parent_id`(맨 위면 `null`), `dirs`: `[{dir_id, label, audio_files, has_subdirs, readable, root_id, inside_root, contains_root, addable}]`, `truncated`, `audio_files`(이 폴더 바로 아래), `addable`(이 폴더), `crumbs`(`[{dir_id, label}]`, 맨 위부터 이 폴더까지) | `not_found`(모르는 `dir_id`), `unreadable`, `outside_base`, `locked` |
| `admin.folders.add` | `cand_id` 또는 `dir_id` 중 정확히 하나 | `root_id`, `scan_started` | `not_found`, `exists`, `overlaps`, `unreadable`, `outside_base`, `limit`, `locked`, `busy`, `unsupported` |
| `admin.folders.remove` | `root_id` | `removed_tracks` | `not_found`, `locked`, `busy` |
| `admin.rescan` | `root_id?`, `full?`(bool) | `started`(이미 스캔 중이면 `false`) | `not_found`, `offline` |
| `admin.devices.list` | — | `devices`: `[{device_id, name, platform, role, created_ms, last_seen_ms, online, this_device, peer_class}]`(v1 기기는 `name`·`platform`이 `null`; `peer_class`는 연결 중인 기기만 `lan`·`tailscale`·`other`(§7.4), 아니면 `null`). 순서: owner, admin들, listener들, 각각 `created_ms` 오름차순 | — |
| `admin.devices.rename` | `device_id`, `name` | `{}` | `not_found`, `busy` |
| `admin.devices.set_role` | `device_id`, `role`(`owner`·`admin`·`listener`) | `role`, `previous_owner`(소유권을 넘긴 경우 보낸 기기의 ID, 아니면 `null`) | `not_found`, `forbidden`(owner 보호, admin이 `owner`를 줌), `busy` |
| `admin.devices.revoke` | `device_id` | `sockets_closed` | `not_found`(없거나 이미 해제), `forbidden`(owner 보호), `busy` |
| `admin.pairing.open` | `ttl_sec?`(30–300, 기본 120), `role?`(`admin`·`listener`, 기본 `listener`) | `code`(`XXXX-XXXX-XXXX`), `qr_payload`(§7.2), `expires_in_sec` | `pairing_locked` |
| `admin.pairing.close` | — | `was_open` | — |
| `admin.pairing.requests` | — | `requests`: `[{request_id, name, platform, sas, peer_class, expires_in_sec}]`(공개된(reveal) 요청만, `peer_class`는 §7.4) | — |
| `admin.pairing.approve` | `request_id`, `role?`(`admin`·`listener`, 기본 `listener`) | `device_id` | `not_found`(없거나 만료·철회), `busy`(`auth.db`에 쓰지 못함) |
| `admin.pairing.deny` | `request_id` | `{}` | `not_found` |
| `admin.settings.get` | `keys?`(str_list) | `values`: `{키: {value, default, locked, restart_required, env?}}`(`env`는 잠긴 키에만: 그 값을 정한 환경 변수 이름) | — (모르는 키는 `bad_request`) |
| `admin.settings.set` | `values`(object) | `applied`(키 목록), `restart_required`(키 목록) | `locked`, `self_lockout`, `busy` |
| `admin.diag.export` | — | `accepted` + `stream_ticket`, `ticket_id`, `expires_in_sec`(30), `stream_path`, `kind`(`diag`) | `busy`(다른 내보내기 진행 중), `busy_stream` |
| `admin.backup.status` | — | `library`·`auth`·`settings` 각각 `{last_ms, count}`, `keep`(7) | — |

같은 기능(`admin.1`)의 세션 명령 중 최소 역할이 `listener`인 것:

| 명령 | 인자 | 응답 `data` | 명령별 거절 |
|---|---|---|---|
| `device.forget` | — | `{}`(보낸 뒤 이 기기의 연결을 모두 닫음) | `forbidden`(호출 기기가 owner), `busy`(`auth.db`에 쓰지 못함; 연결은 그래도 닫는다) |

보충 규칙:

- **폴더 ID.** `root_id`·`dir_id`·`cand_id`는 `HMAC(core_secret, 종류 ‖ realpath)`로 만든 26글자 ID라서 재시작해도 같다. 루트를 지웠다 다시 더하면 곡 ID도 그대로 돌아온다(§2.3).
- **`admin.folders.browse`** 는 감지 기준 폴더(컨테이너 `/nas`, 호스트 패키지는 ADMIN.md의 목록) 아래만 보인다. 매 요청에서 realpath로 다시 확인하고, 심볼릭 링크로 밖을 가리키면 `outside_base`다. 기준 폴더 밖을 가리키는 링크는 목록에 나오지 않는다. **파일 이름은 보내지 않는다.** `audio_files`는 그 폴더 바로 아래의 오디오 확장자 파일 수(최대 10,000에서 자름, 하위 폴더는 세지 않음), 한 번에 하위 폴더 500개까지(넘으면 `truncated:true`). 폴더 이름은 로그에 남기지 않는다.
  - **맨 위:** 기준 폴더가 하나면 그 폴더가 맨 위다. 둘 이상이면 이름 없는(`label:""`) **가상의 맨 위**가 기준 폴더들을 `dirs`로 보이고, 각 기준 폴더의 `parent_id`는 이 맨 위의 `dir_id`다. `parent_id:null`은 맨 위에서만 나온다. `crumbs`는 맨 위부터 이 폴더까지의 `{dir_id, label}`이고 각 `dir_id`로 바로 다시 열 수 있다.
  - **고를 수 있는지:** `dirs`의 `root_id`는 그 폴더가 이미 음악 폴더면 그 `root_id`, 아니면 `null`. `inside_root`는 음악 폴더 아래에 있음, `contains_root`는 그 아래에 음악 폴더가 있음(둘 다 더하면 `overlaps`). `addable`은 읽을 수 있고, 음악 폴더가 아니고, 겹치지 않고, 걷는 기준 폴더 자체가 아니고, 경로가 저장할 수 있는 이름일 때만 `true`다. 응답의 `addable`은 지금 연 폴더에 대한 같은 판정이다(가상의 맨 위는 `false`). 앱은 이 값으로 행을 미리 흐리게 하고, 최종 판정은 `admin.folders.add`의 거절이다.
- **`admin.folders.add`**: 같은 realpath가 이미 루트면 `exists`, 기존 루트의 조상이나 자손이면 `overlaps`, 읽기 권한이 없으면 `unreadable`, 루트가 32개면 `limit`, `FIDENNE_MUSIC_ROOTS`로 루트가 정해져 있으면 `locked`(폴더 관리 전체가 잠김). 걷는 기준 폴더 **자체**(`/nas`, `/srv`, `/Volumes` 등)는 음악 폴더가 될 수 없고 `outside_base`다 — 그 아래 폴더를 고른다. 자기가 후보인 기준 폴더(`~/Music`, `/music`)는 더할 수 있다. 폴더나 그 위 폴더의 이름이 UTF-8이 아니거나 제어 문자가 있으면 `unsupported`다(설정 파일에 적을 수 없다). `browse`에는 `addable:false`로 보이고 자동 감지는 후보로 내지 않는다. 음악 폴더 **안**에 있는 그런 이름은 상관없다.
- **기준 폴더는 호스트마다 정해지고 네트워크 명령은 언제나 그 아래로 묶인다.** 헤드리스는 ADMIN.md의 감지 기준 폴더, 데스크톱 앱 호스트는 사용자의 음악 폴더와 사용자가 이 컴퓨터에서 직접(CLI·로컬 관리 통로) 더한 폴더다. 직접 더한 폴더는 그 경로에 심볼릭 링크가 없을 때만 기준 폴더이고, 나중에 링크로 바뀌면 그때부터 기준 폴더가 아니다(링크가 가리키는 곳이 기준 폴더가 되지 않는다). 어느 호스트에서도 `/`와 Core 설정 폴더(그 아래 포함)는 기준 폴더가 아니고, 기준 폴더 아래에 있는 설정 폴더는 목록에 나오지 않으며 더할 수 없다(`outside_base`). 로컬 관리 소켓은 묶이지 않는다(ADMIN.md §8).
- **`admin.folders.remove`** 는 그 루트의 스캔을 멈추고 그 곡들을 색인에서 뺀다. 음악 파일은 건드리지 않는다.
- **쓰기 실패:** 설정 파일(`settings.json`)이나 `auth.db`에, `admin.folders.remove`는 라이브러리 DB에도, 쓰지 못하면(디스크 가득 등) `admin.folders.add`·`.remove`, `admin.settings.set`, `admin.devices.rename`·`.set_role`·`.revoke`, `device.forget`은 `busy`이고 아무것도 바뀌지 않는다. 다만 `admin.devices.revoke`와 `device.forget`은 거절해도 대상 기기의 연결을 닫는다(거절이 조용히 지나가지 않게). 클라이언트는 잠시 뒤 다시 시도한다.
- **`admin.devices.list`** 의 순서는 owner, admin들, listener들이고 같은 역할 안에서는 `created_ms` 오름차순(같으면 먼저 페어링한 기기)이다. `peer_class`는 그 기기가 지금 붙어 있는 연결의 등급(§7.4, 여러 연결이면 `lan`을 먼저)이라 `lan_only`로 바꾸면 몇 대가 끊기는지 보일 수 있다.
- **admin은 자기 역할을 `listener`로 낮출 수 있다**(`admin.devices.set_role`의 대상이 자기 기기). 다음 요청부터 그 역할이 적용된다.
- **`admin.settings`** 의 키와 범위(`min`·`max`)는 `words.json`의 `settings`가 정본이다: `name`(core_name 형식: DNS-SD 인스턴스 이름이 되므로 63바이트 이하), `bind_mode`(`lan_and_tailscale`·`lan_only`), `discovery`(bool), `status_page`(bool), `max_streams`(1–16), `max_transcodes`(1–8), `rescan_interval_min`(0 = 끔, 또는 5–10080), `art_cache_mb`(16–4096). 환경 변수로 정해진 키는 `locked:true`와 그 변수 이름 `env`로 보이고, 그런 키가 하나라도 들어 있으면 `set` 전체가 `locked`(하나도 적용하지 않음). 여러 키를 한 번에 보낸 `set`은 전부 적용되거나 하나도 적용되지 않는다(파일 쓰기 한 번). 모든 키는 재시작 없이 적용된다(`rescan_interval_min`은 다음 주기 스캔을 지금부터 다시 잰다; `0`이면 주기 스캔을 하지 않는다). 호출한 연결을 끊게 될 변경(Tailscale 주소로 붙은 기기가 `bind_mode:"lan_only"`를 보냄)은 `self_lockout`. 쓰기는 임시 파일 + 이름 바꾸기, 권한 0600.
- **`admin.diag.export`** 는 64 KiB 제어 메시지 한도를 피하려고 미디어 평면 티켓을 준다. `/stream`에서 그 티켓을 쓰면 `stream.start`에 `kind:"diag"`, `content_type:"application/gzip"`, `total_bytes`가 오고 바이너리 프레임 뒤 `stream.end`로 끝난다. 묶음은 PII가 없는 v1 진단 묶음과 같고, 클레임 코드·페어링 코드·기기 이름·Core 이름은 넣지 않는다. 곡 스트림의 `stream.start`에는 `kind`가 없다(없으면 `track`).
- **`admin.status.addresses`** 는 지금 열려 있는 리스너 주소(사설 LAN·Tailscale, 공인 주소는 없음)다. 인터페이스는 `FIDENNE_IFACE_POLL_SEC`(기본 5초)마다 다시 읽으므로 Core가 시작한 뒤 Tailscale이 켜져도 재시작 없이 주소가 붙는다.
- **`admin.pairing.open`** 은 어느 연결 등급(§7.4)의 admin이든 부를 수 있다(코드로 들어오는 새 기기는 `lan`이어야 한다). 열려 있는 추가 창을 다시 열면 새 코드로 바꾼다(추가 창은 언제나 하나). 클레임 창(§7.1)과는 동시에 열릴 수 있다(복구용 `claim` 파일·`fidenne-core claim`으로 연 클레임 창은 admin이 있어도 열린다). 두 창은 코드도 잠금 상태도 따로이고, 겹칠 때의 규칙은 §7.2.

#### `admin.status.reporting` (선택)

인증된 owner·admin의 `admin.status`에만 포함한다. 이전 서버, 시작 준비 전, 단독 실행 잠금이나 비공개 상태 파일을 확보할 수 없는 경우에는 이 객체가 없다. 기존 필수 응답 키는 그대로다. 상태 페이지, 이벤트, 진단 묶음에는 추가하지 않는다.

| 키 | 의미 |
|---|---|
| `run` | 실행할 때마다 새로 만든 소문자 16진수 32자. 같은 실행 중에는 변하지 않는다. 관리 앱의 로컬 중복 제거에만 쓰며 외부로 보내지 않는다. |
| `previous` | `unknown`은 첫 실행 등 이전 기록 없음, `clean`은 정상 종료, `forced`는 정리 중 연결 스레드가 남아 Core가 직접 강제 종료, `unclean`은 이전 실행 표시가 남아 비정상 종료로 추정함. 정전, 프로세스 강제 종료, 종료 기록 실패도 가능하므로 충돌로 단정하지 않는다. |
| `scan_error` | 현재 또는 직전 스캔에서 파싱하지 못한 파일이 있는지 나타내는 불리언. 새 스캔에서 초기화된다. |
| `worker_restart` | 이번 실행에서 스캔 워커의 재시작 카운터가 증가했는지 나타내는 불리언. |
| `disk_low` | 현재 설정 디스크 공간 부족 경고가 켜졌는지 나타내는 불리언. |

Core는 설정 폴더의 비공개 `core.run`에 실행 중·정상 종료·강제 종료 중 한 상태만 한 바이트로 기록한다. 외부 서버에 접속하지 않는다. 소유자 앱이 Core별로 통계와 오류 보고 동의를 각각 확인한다. 동의가 없으면 전송하지 않는다. 앱은 상태 응답 원문, 이름, 주소, 식별자, 로그, `run`을 외부에 전송하지 않는다.

### 5.4 상태 경고

`admin.health.warnings`와 이벤트 `health`의 `warnings`는 아래 이름만 쓴다(덧붙이기만 함, 모르는 이름은 일반 경고로 보인다).

| 이름 | 뜻 |
|---|---|
| `disk_low` | 설정 폴더 디스크 여유가 기준 아래 |
| `root_offline` | 루트 폴더가 사라짐(마운트 빠짐) |
| `root_unreadable` | 루트나 후보 폴더를 읽을 권한이 없음 |
| `tailscale_unbound` | Tailscale 주소가 없어 밖에서 붙을 수 없음 |
| `no_listener` | 바인드할 사설 주소가 하나도 없음 |
| `clock_skew` | 시스템 시계가 파일 시각보다 크게 뒤짐 |
| `library_db_too_new` | 더 새 버전이 만든 DB라 읽지 못함(백업에서 복원 필요) |
| `backup_stale` | `library.db`의 마지막 백업이 48시간보다 오래됨 |
| `library_put_aside` | 손상된 라이브러리 DB를 옆으로 치웠다. 최근 재생목록이 빠졌을 수 있다. 치운 파일을 지우면 사라진다(ADMIN.md §9) |
| `library_damaged` | 실행 중에 라이브러리 DB가 손상된 것이 확인됐다. 재생목록 변경은 `busy`이고 새 곡이 나타나지 않을 수 있다(ADMIN.md §9) |
| `library_was_missing` | 시작할 때 라이브러리 DB가 없어 빈 것으로 시작했다. 그 전의 백업은 남아 있고 재생목록이 들어 있을 수 있다(ADMIN.md §9) |
| `bridge_network` | 컨테이너가 host 네트워크가 아니라 Core가 자동으로 보이지 않고 밖에서 붙을 수 없음 |
| `config_not_persistent` | 설정 폴더가 볼륨이 아니라 컨테이너를 다시 만들면 기기와 목록이 사라짐 |
| `music_mount_writable` | 음악 폴더가 쓰기 가능으로 연결됨. Core는 쓰지 않지만 읽기 전용을 권함 |

## 6. 이벤트 (`events.1`)

서버가 먼저 보내는 메시지는 **구독한 세션에만** 간다. 구독하지 않은 v1 클라이언트는 v1.1 서버에서도 요청하지 않은 메시지를 하나도 받지 않는다(받으면 `id` 없는 응답으로 보여 오류가 된다).

| 명령 | 인자 | 응답 | 거절 |
|---|---|---|---|
| `events.subscribe` | `topics`(str_list, 1–4개, `scan`·`health`·`devices`·`pairing`) | `topics`(지금 구독 중인 전체) | `forbidden`(`listener`가 `devices`·`pairing`을 요청), `bad_request` |
| `events.unsubscribe` | `topics?`(없으면 전부) | `topics`(남은 구독) | `bad_request` |

최소 역할은 `listener`. 같은 주제를 다시 구독해도 오류가 아니다.

이벤트 프레임에는 `id`가 없다:

```json
{"type":"event","topic":"scan","seq":17,"lost":0,"data":{"root_id":"...","phase":"parse","files_seen":1200,"files_done":800,"errors":0,"percent":66}}
```

- `seq`: 세션마다 1부터 하나씩. `lost`: 직전 이벤트 이후 큐가 넘쳐 버린 수. `lost > 0`이면 클라이언트는 해당 목록을 다시 가져온다.
- 주제마다 **초당 2개 이하.** `scan`·`health`는 상태형이라 보내지 못한 것은 최신 것으로 덮는다(합쳐도 `lost`에 세지 않음). `devices`·`pairing`은 사건형이라 순서대로 보내고, 세션마다 32개 큐가 넘치면 가장 오래된 것부터 버리고 `lost`에 센다.
- 느린 클라이언트 때문에 서버 메모리가 늘지 않는다: 세션당 큐는 위 크기로 고정.
- 이벤트는 활동으로 치지 않는다. 구독만 하는 연결도 10분 동안 요청이 없으면 끊기므로 클라이언트는 5분마다 `core.info`를 보낸다.
- 이벤트의 열거 값(`phase`·`change`·`reason`·`peer_class`)은 열려 있다: 클라이언트는 모르는 값이 든 이벤트를 버리고(세어 두고) 세션을 끊지 않으며, 프레임 구조가 깨진 것(`seq`·`lost`·`data` 형태)만 오류로 본다(벡터: `events.json`의 `unknown_value_frames`).

| 주제 | `data` |
|---|---|
| `scan` | `root_id`(전체 스캔이면 `null`), `phase`(`detect`·`walk`·`parse`·`index`·`done`·`failed`·`cancelled`), `files_seen`, `files_done`, `errors`, `percent`(모르면 `null`) |
| `health` | `warnings`, `scanning`, `roots_online`, `roots_offline`, `active_streams` |
| `devices` | `change`(`paired`·`renamed`·`role_changed`·`revoked`·`online`·`offline`), `device_id` |
| `pairing` | `change`(`requested`·`approved`·`denied`·`expired`·`withdrawn`·`dropped`·`window_opened`·`window_closed`), `requested`이면 `request_id`, `name`, `platform`, `sas`, `peer_class`, `expires_in_sec`; `dropped`(공개되지 않고 버려진 요청, §7.3)이면 `request_id`, `reason`(`reveal_timeout`·`bad_reveal`·`connection_closed`); 그 밖의 요청 사건은 `request_id` |

## 7. 페어링 v1.1 (`claim.1`, `pair.approve.1`)

v1의 `pair`(§2.1, 코드 + 교환 증명)는 그대로다. v1.1은 코드를 **어디서 얻는가**(클레임 창, 관리 앱의 추가 창)와 코드 없는 **승인 + SAS**를 더한다.

### 7.1 클레임 창 (`claim.1`)

- **열림 조건:** 시작할 때 클레임되지 않았거나(해제되지 않은 owner가 없음, §5.1), 시작할 때 설정 폴더에 `claim` 파일이 있거나, 관리 소켓의 `claim.open`(`fidenne-core claim`)을 받았다. 연 때부터 **30분** 동안 열리고, 기한이 지나도 클레임되지 않았으면 다음 시작 때 다시 열린다.
- **코드:** 창을 열 때마다 새 12글자 코드(60비트, v1과 같은 Crockford 형식). 서버는 열 때와 창이 열린 동안 **5분마다** 표준 출력(컨테이너 로그·journal)에 코드와 텍스트 QR(§7.2 형식)을 찍는다. 코드는 진단 묶음·상태 페이지·DNS-SD·이벤트에 절대 나가지 않는다.
- **증명:** v1 `pair`와 똑같다(같은 라벨 `fidenne-pair-c1`/`fidenne-pair-s1`, 같은 정규화). 그래서 v1 클라이언트도 클레임 코드를 넣으면 클레임할 수 있다. 연결 등급이 `lan`일 때만(§7.4, 아니면 `not_lan`).
- **결과:** 성공한 기기는 `owner`가 되고 창이 닫힌다. 이미 owner가 있었으면(복구로 연 창) 같은 트랜잭션에서 이전 owner는 `admin`이 된다 — owner는 언제나 하나. `claim` 파일로 연 창이면 성공 뒤 파일을 지운다(지우지 못하면 로그에 경고를 남기고 다음 시작 때 다시 열린다).
- **`pairing_locked`의 `data`:** `pair`가 클레임 창·추가 창 어느 쪽에서든 `pairing_locked`로 거절할 때 선택 키 `data:{retry_after_sec:N}`을 붙일 수 있다. N은 호출한 출발지 키의 잠금이 끝날 때까지 남은 시간(정수 초, 올림, 1–900)이다. 다른 출발지·코드에 대해서는 아무것도 알려 주지 않는다. 다른 거절 코드와 `admin.pairing.open`의 `pairing_locked`에는 `data`가 없다. v1 서버는 `data`를 보내지 않으므로 클라이언트는 없으면 60초로 본다. 키는 선택이라 `data`가 없는 `pairing_locked`도 유효하다.
- **잠금(출발지별):** 잘못된 증명은 **출발지 키**(IPv4 주소 전체 `/32`, IPv6 앞 64비트 `/64`)마다 센다. 한 출발지가 3번 틀리면 그 출발지만 잠긴다(`pairing_locked`). 잠금 시간은 그 출발지가 잠길 때마다 60·120·240·480초, 그 뒤 900초(15분)로 고정. 다른 출발지는 영향을 받지 않는다. 클레임 창은 잠금으로 닫히지 않는다. 창 하나에서 모든 출발지의 실패가 **10,000번**에 이르면 창을 닫는다(다음 시작, `claim` 파일, 또는 `fidenne-core claim`으로 다시 연다). 한 출발지는 30분 창 안에서 많아야 18번쯤 틀릴 수 있어 한도에 닿으려면 500개가 넘는 출발지가 필요하다(/24 하나로는 모자란다). 60비트 코드라 10,000번 시도로 맞힐 확률은 약 2⁻⁴⁷이다. 성공하면 모든 계수를 지운다.
- `hello`: 클레임 창이 열려 있으면 `pairing_open:true`. `claimed`는 창과 상관없이 §5.1 정의를 따른다(복구 창이 열려 있어도 owner가 있으면 `true`). 클레임 창이 열려 있는 동안에만 `claim_expires_in_sec`(창이 닫힐 때까지 남은 정수 초, 올림, 1–1800)을 붙인다. 앱은 클레임 화면의 남은 시간 표시에 쓰고, 없으면 남은 시간을 모르는 것으로 본다(v1.1 이전 서버, 창이 닫힘, 추가 창만 열림).

**앱이 켠 Core(`host_type`이 `app`)** — 주인은 그 컴퓨터의 앱이다. 클레임 창이 없고 `hello.claimed`는 항상 `true`이며, 어떤 기기도 `owner`가 되지 않는다. 기기는 코드나 승인으로 들어오고 역할은 `listener` 또는 `admin`이다.

### 7.2 관리 앱에서 기기 추가 (`admin.pairing.open`)

- admin이 창을 열면 서버가 12글자 코드를 만들고 `ttl_sec` 동안 연다. 새 기기는 v1 `pair`로 들어온다. 새 기기의 역할은 창의 `role`(기본 `listener`). CLI(`fidenne-core pair`)로 연 창은 `admin`(셸 접근 = 관리자). 클레임되지 않은 Core에서 코드로 들어온 기기는 어느 창이든 `owner`가 된다(클레임과 같음).
- 창 하나에 기기 하나, 잘못된 증명 3회면 60초 잠금과 함께 창이 닫힘(v1과 같음; 관리자가 다시 열면 된다). 연결 등급이 `lan`일 때만(§7.4).
- **클레임 창과 겹칠 때:** 두 창은 코드·잠금 상태·남은 시간이 따로다. 서버는 `pair`의 증명을 열린 창마다 그 창의 코드로 확인하고, 맞은 창의 규칙을 따른다(클레임 코드 → `owner`, 추가 창 코드 → 그 창의 `role`). 어느 창과도 맞지 않으면 실패를 클레임 창(출발지별)과 추가 창(창별) 계수 모두에 센다. `hello.pairing_open`은 둘 중 하나라도 열려 있으면 `true`.
- **QR 내용**은 CLI와 같은 URI: `fidenne-core://pair?v=1&id=<core_id 64자>&c=<정규화한 코드 12자>&a=<주소:포트>[,<주소:포트>…]`(IPv6는 `[..]`). 앱은 `id`를 TLS에서 본 키 지문과 비교한다.
- v1.1 서버에서 `pair`는 선택 인자 `name`(name 형식)·`platform`(`windows`·`macos`·`linux`·`ios`·`ipados`·`android`)을 받는다. 클라이언트는 `hello.features`에 `admin.1`이 있을 때만 보낸다(v1 서버는 모르는 인자를 `bad_request`로 거절한다). `pair` 응답 `data`에 `role`이 붙는다.

### 7.3 승인 + SAS (`pair.approve.1`)

코드 없이, 이미 페어링된 관리 기기의 사람이 승인한다. **연결 등급 `tailscale`에서도 된다**(§7.4) — 사람이 확인하는 6자리 SAS가 "같은 LAN"을 대신한다. 코드·클레임은 계속 `lan`에서만이다.

흐름(인증 전 연결 하나에서):

1. 클라이언트: 32바이트 난수 `device_nonce`를 만들고 `commit = SHA-256("fidenne-sas-c1" ‖ device_nonce)`.
2. `{"cmd":"pair.request","args":{"device_pub":"<p256spki>","name":"...","platform":"...","commit":"<b64url 32B>"}}` → `accepted {request_id, core_nonce, expires_in_sec}`. 서버는 `commit`을 받은 **뒤에** 32바이트 `core_nonce`를 만든다. `device_pub`은 압축하지 않은 P-256 SPKI 91바이트여야 한다(`p256spki`, 아래 SAS 연결이 모호하지 않게).
3. **10초 안에** `{"cmd":"pair.reveal","args":{"request_id":"...","device_nonce":"<b64url 32B>","sig":"<DER b64url>"}}`
   - 서버 확인: `SHA-256("fidenne-sas-c1" ‖ device_nonce) == commit`, `sig = ECDSA-P256-SHA256(device_key, "fidenne-pair-r1" ‖ exporter ‖ core_id(ASCII 64자) ‖ device_nonce)`. 둘 중 하나라도 틀리면 `unauthenticated`이고 **요청을 버린다**(같은 연결에서 다시 공개할 수 없음).
   - 맞으면 같은 `id`로 **중간 응답** `accepted {"state":"pending"}`을 보내고, 그때 처음으로 관리 기기에 이벤트 `pairing/requested`와 `admin.pairing.requests` 항목이 생긴다.
4. 양쪽이 각자 계산한다:
   - `sas_key = HMAC-SHA256(key = exporter, "fidenne-sas-v1" ‖ core_id(ASCII 64자) ‖ device_pub_der(91바이트) ‖ device_nonce ‖ core_nonce)`
   - `sas = (sas_key[0..8]을 빅엔디언 uint64로 읽은 값) mod 1,000,000`, 6자리로 0을 채움. 화면에는 `123 456`.
   - 서버 쪽 값은 관리 기기에 보낸다. **요청 기기는 자기가 계산한 값만 보여 준다**(서버는 요청 기기에 SAS를 보내지 않는다).
5. 관리자가 두 화면의 숫자가 같은지 보고 `admin.pairing.approve` 또는 `.deny`.
6. 같은 `pair.reveal` `id`로 **최종 응답** 하나:
   - 승인: `ok {device_id, token, core_id, server_proof, role}`, `server_proof = HMAC-SHA256(key = sas_key, "fidenne-pair-s2" ‖ exporter ‖ core_id ‖ device_id)`. 클라이언트는 `server_proof`와 `core_id == TLS에서 본 지문`을 확인한 뒤 v1과 똑같이 저장하고 `auth`로 들어온다.
   - 거부: `refused{denied}`. 만료(요청 후 120초): `refused{expired}`.

**응답 두 개 규칙.** `pair.reveal`은 프로토콜 전체에서 **하나의 `id`에 응답을 두 번** 보내는 유일한 명령이다(중간 `accepted` 하나, 최종 `ok`/`refused` 하나). 다른 명령은 언제나 응답 하나다(§2). 공개가 거절되면(`unauthenticated`·`not_found`·`bad_request`) 그 거절이 유일한 응답이다. 중간 응답 뒤 최종 응답 전까지 그 연결에 온 다른 명령(`pair`·`auth`·`pair.request`·두 번째 `pair.reveal`)은 모두 `busy`. v1 클라이언트는 이 명령을 보내지 않으므로 영향이 없고, 클라이언트 라이브러리는 같은 `id`의 두 번째 응답을 받아들여야 한다.

규칙:

- **왜 commit/reveal인가:** SAS를 exporter와 두 키로만 만들면 중간자가 자기 `device_pub`(또는 TLS 키 몫)를 오프라인에서 바꿔 가며 양쪽 SAS가 같아지는 값을 찾을 수 있다(6자리라 약 10⁶번). 요청 기기가 `device_nonce`를 먼저 묶어 두고 서버가 그 뒤에 `core_nonce`를 정하므로, 어느 쪽 연결의 중간자도 상대 값을 보기 전에 자기 값을 정해야 한다. 다만 중간자는 Core에 공개하지 않은 요청을 대기 한도(3개)만큼 미리 만들어 두고, 기기가 공개한 뒤 SAS가 맞는 것 하나만 공개하고 나머지를 버릴 수 있다. 그래서 **페어링 한 번에 성공 확률은 3·10⁻⁶ 이하**다. 버려진(공개되지 않은) 요청은 이벤트 `pairing/dropped`로 관리 기기에 알려 이상 징후를 보이게 한다.
- `server_proof`는 **세션 묶음 확인**이지 인증이 아니다. 인증은 사람이 SAS를 비교하는 것이다.
- **한도(출발지 키는 §7.1과 같이 IPv4 `/32`, IPv6 `/64`):**
  - 서버 전체에 열린 요청 3개. **공개 전 요청도 센다.** 넘으면 `busy`.
  - 공개 기한 10초. 넘기면 요청을 버리고 `pairing/dropped{reason:"reveal_timeout"}`.
  - 출발지 키 하나에 열린 요청 1개, 연결 하나에 요청 1개(두 번째는 `busy`).
  - 출발지 키 하나당 10분에 6번(넘으면 `rate_limited`). 관리자가 거부(`deny`)한 출발지 키는 10분 동안 `rate_limited`.
  - 요청은 `pair.request` 후 120초에 만료.
  - 승인 경로가 막혀도(누군가 한도를 채우고 있음) 같은 LAN의 관리자는 추가 창(§7.2)의 코드로 기기를 들일 수 있다. 이것이 대비책이다.
- 대기 중인 연결은 인증 전 연결 한도(4개)에서 빠져 위 요청 한도로 센다. 대기 중에는 인증 전 유휴 30초 제한을 멈춘다. 요청 기기가 연결을 닫으면 요청은 철회된다(공개 뒤면 `pairing/withdrawn`, 공개 전이면 `pairing/dropped{reason:"connection_closed"}`).
- 연결 등급이 `lan`도 `tailscale`도 아니면 `not_lan`. 클레임되지 않았으면(§5.1) `not_claimed` — 이때는 클레임 코드로 들어온다.
- 이름(`name`)은 사용자 글자라 로그에 남기지 않는다(기기 ID 앞부분만). 관리 기기 화면과 이벤트에만 보인다. `name` 형식이 방향 재정의·보이지 않는 문자를 막아 승인 화면에서 이름을 꾸며 속이지 못하게 한다.
- v1 서버는 인증 전 모르는 명령에 `unauthenticated`로 답한다. 클라이언트는 `hello.features`에 `pair.approve.1`이 있을 때만 `pair.request`를 보낸다.

| 명령(인증 전) | 인자 | 응답 | 거절 |
|---|---|---|---|
| `pair` (v1, 선택 인자 더함) | `device_pub`, `proof`, `name?`, `platform?` | §2.1 + `role` | `not_lan`, `pairing_closed`, `pairing_locked`, `unauthenticated`, `busy`, `bad_request` |
| `auth` (v1) | §2.2 | §2.2 + `role` | §2.2, 승인 대기 중이면 `busy` |
| `pair.request` | `device_pub`(p256spki), `commit`, `name`, `platform` | `accepted {request_id, core_nonce, expires_in_sec}` | `not_lan`, `not_claimed`, `busy`, `rate_limited`, `bad_request` |
| `pair.reveal` | `request_id`, `device_nonce`, `sig` | `accepted {state:"pending"}` 뒤 `ok {device_id, token, core_id, server_proof, role}` | `unauthenticated`, `not_found`, `busy`, `denied`, `expired`, `bad_request` |

### 7.4 연결 등급 (`peer_class`)

페어링 규칙과 `admin.pairing.requests`의 `peer_class`는 상대 주소만이 아니라 **연결이 도착한 리스너**로 정한다. 100.64.0.0/10은 Tailscale도 쓰지만 통신사 CGNAT도 쓰기 때문이다.
100.64.0.0/10은 Tailscale 인터페이스에 붙은 주소일 때만 Tailscale로 본다(통신사 CGNAT과 겹치기 때문).

| 등급 | 조건(둘 다 맞아야 함) |
|---|---|
| `lan` | 연결을 받은 리스너 주소가 사설 LAN 범위(10/8, 172.16/12, 192.168/16, fc00::/7 중 fd7a:115c:a1e0::/48 제외) **이고** 상대 주소도 사설 LAN 범위 |
| `tailscale` | 리스너가 **Tailscale 인터페이스**(이름 `tailscale*`, 또는 어댑터가 Tailscale인 `utun`·Wintun)의 주소이고 그 주소가 100.64/10 또는 fd7a:115c:a1e0::/48 **이고** 상대 주소도 같은 Tailscale 범위 |
| `other` | 그 밖의 모든 경우(예: LAN 리스너로 들어온 100.64/10 상대, Tailscale이 아닌 인터페이스의 100.64/10 주소) |

- 코드 `pair`·클레임은 `lan`만, 승인은 `lan`·`tailscale`, `other`는 페어링 전부 `not_lan`.
- 100.64/10 주소는 Tailscale 인터페이스에 있을 때만 리스너로 바인드한다(Tailscale이 아닌 인터페이스의 100.64/10은 바인드하지 않음, 보안 카드 C-16).
- 벡터: `pairing_vectors.json`의 `peer_class`.

## 8. 발견 · 상태 페이지 · 거절 코드 · 호환

### 8.1 DNS-SD (`discovery.1`)

- 서비스 `_fidenne-core._tcp`, 포트는 리스너 포트(기본 19420). 바인드한 인터페이스에서만 알리고, 멈출 때 거둔다. 설정 `discovery:false`면 알리지 않는다.
- 인스턴스 이름은 설정 `name`(기본 `FIDENNE Core`, 헤드리스 설치 템플릿은 `FIDENNE Core (NAS)` 같은 일반 이름). 호스트 이름·사용자 이름을 기본값에 넣지 않는다. DNS-SD 인스턴스 이름 한도가 63바이트라 설정 `name`은 `core_name` 형식(§5.2: `name` 규칙 + UTF-8 63바이트 이하)으로 받는다. 자르는 일은 없다.
- TXT는 정확히 네 키, 순서 `v`, `id`, `st`, `ht`:

| 키 | 값 |
|---|---|
| `v` | `1` (TXT 형식 판) |
| `id` | `core_id` 앞 16글자(소문자 16진수) |
| `st` | `unclaimed`(클레임되지 않음, §5.1) · `ready` |
| `ht` | `headless` · `app` (`core.info.host_type`과 같음) |

- 서버는 이 네 키 말고는 아무것도 넣지 않는다. 클라이언트는 `v`가 `1`이 아니면 무시하고, 모르는 키는 무시하며(앞으로 덧붙일 수 있음), 네 키 중 하나라도 없거나 형식이 틀리면 그 광고를 버린다.
- `id`는 고르는 데만 쓴다. 신뢰는 TLS에서 본 전체 `core_id`로 한다: 저장된 Core와 앞 16글자가 같아도 연결 뒤 전체 지문이 다르면 붙지 않고 "다른 Core"로 보인다.

### 8.2 LAN 상태 페이지 (`status_page.1`)

- **같은 포트.** 새 연결의 첫 바이트가 `0x16`이면 v1 TLS. 아니면 상태 페이지가 켜져 있을 때만 작은 HTTP/1.x 처리기로 넘기고, 꺼져 있으면 아무 응답 없이 닫는다.
- 요청 머리(요청 줄 + 헤더 + 빈 줄)는 4 KiB 이하, 5초 안. 메서드 `GET`·`HEAD`, 경로 `/`(HTML)·`/status.json`(JSON). 쿼리 문자열은 무시한다.

| 경우 | 응답 |
|---|---|
| 정상 | `200` |
| 4 KiB 넘음·5초 안에 끝나지 않음·형식 오류·버전이 `HTTP/1.0`·`HTTP/1.1`이 아님 | `400` |
| 다른 메서드 | `405`(`Allow: GET, HEAD`) |
| 다른 경로 | `404` |
| 주소 하나당 초당 5요청 넘음 | `429` |
| 주소 하나당 동시 연결 2개 넘음, 인증 전 연결 한도(4개, v1) 가득 | 응답 없이 닫음 |

- 모든 응답: `Connection: close`, `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, `Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'`. 요청 본문은 읽지 않는다.
- **연결 한도:** 첫 바이트를 기다리는 연결과 HTTP 연결은 v1의 인증 전 연결 한도(동시 4개)를 TLS 연결과 함께 쓴다. 출발 주소 하나당 동시 2개 한도는 **상태 페이지(HTTP) 연결에만** 적용한다. TLS 인증·미디어 사전 티켓 연결에는 주소별 한도 없이 풀(4개)만 있다(현재 코드 `listener.cpp`의 전체 4개 한도와 같다). 주소별 한도를 모든 인증 전 연결로 넓힐지는 앱이 동시에 여는 연결 수(제어·스트림·아트)를 잰 뒤 C-16에서 정한다. 느린 요청 머리로 포트를 붙잡지 못하게 하려는 것이다. `Host` 헤더는 확인하지 않는다(내용이 민감하지 않으므로 DNS 리바인딩 방어는 하지 않음).
- `/status.json`의 키(정본 `tests/contract/status_page.json`):

```json
{"service":"fidenne-core","name":"FIDENNE Core (NAS)","version":"0.2.0","state":"scanning","scan_percent":43,
 "tracks":10234,"folders_online":2,"folders_offline":0,"uptime_sec":5400,"problems":[]}
```

  - `state`: `unclaimed`(셋업 중) · `ready` · `scanning` · `problem`. `problems`는 §5.4 경고 이름.
  - **절대 넣지 않는다:** 경로, 폴더 이름, 기기 이름, 곡 제목, IP 주소, `core_id`, 코드.
- HTML(`/`)은 같은 내용과 "FIDENNE 앱을 열고 Core 추가", 클레임 전이면 "페어링 코드는 NAS의 컨테이너 로그에 있습니다"를 보여 준다. 스크립트 없음.
- 관리 화면이 아니다. 켜고 끄는 것은 설정 `status_page`(헤드리스 기본 켬, 데스크톱 기본 끔).

### 8.3 거절 코드 목록

거절 코드는 **덧붙이기만 한다.** 이름을 바꾸거나 뜻을 바꾸지 않는다. 클라이언트는 모르는 코드를 일반 실패로 보여 준다. 정본은 `tests/contract/refusal_codes.json`.

| 코드 | 판 | 뜻 |
|---|---|---|
| `bad_request` | 1.0 | 형식·인자 규격 위반 |
| `unknown_command` | 1.0 | 모르는 명령 |
| `rate_limited` | 1.0 | 속도 제한 |
| `unauthenticated` | 1.0 | 인증 필요·증명 틀림 |
| `revoked` | 1.0 | 해제된 기기 |
| `busy_session` | 1.0 | 제어 세션 한도 |
| `not_lan` | 1.0 | 허용되지 않는 출발 주소 |
| `pairing_closed` | 1.0 | 페어링 창 없음 |
| `pairing_locked` | 1.0 | 잘못된 증명으로 잠김 |
| `busy` | 1.0 | 일시적으로 처리 불가(대기열 가득 등) |
| `not_found` | 1.0 | 대상 없음 |
| `offline` | 1.0 | 루트 오프라인 |
| `changed` | 1.0 | 파일이 색인과 다름 |
| `too_large` | 1.0 | 크기·개수 한도 |
| `unsupported` | 1.0 | 지원하지 않는 요청 |
| `busy_stream` | 1.0 | 스트림 한도 |
| `busy_transcode` | 1.0 | 변환 한도 |
| `corrupt`, `dsd`, `sample_rate_too_low`, `channels`, `needs_conversion` | 1.0 | 음질 단계 판정(§2.4) |
| `forbidden` | 1.1 | 역할 부족·owner 보호(owner의 `device.forget` 포함) |
| `exists` | 1.1 | 이미 있는 루트 |
| `overlaps` | 1.1 | 기존 루트와 겹침(조상·자손) |
| `unreadable` | 1.1 | 읽을 권한 없음 |
| `outside_base` | 1.1 | 감지 기준 폴더 밖 |
| `limit` | 1.1 | 루트 32개 한도 |
| `locked` | 1.1 | 환경 변수로 잠긴 설정·폴더 |
| `self_lockout` | 1.1 | 이 연결을 끊게 될 설정 변경 |
| `not_claimed` | 1.1 | owner가 없어 승인 페어링 불가(클레임 먼저) |
| `denied` | 1.1 | 관리자가 거부 |
| `expired` | 1.1 | 승인 요청 만료 |

### 8.4 호환과 기능 알림

- **프로토콜 ID는 `fidenne-core.1` 그대로다.** 클라이언트 라이브러리는 `hello.protocol`을 정확히 비교하므로 바꾸면 기존 앱이 모두 끊긴다. v1.1의 모든 것은 덧붙임이다.
- 기능 이름: `admin.1`(역할·§5.3·`device.forget`·`pair`의 `name`/`platform`), `events.1`(§6), `claim.1`(§7.1, `hello.claimed`), `pair.approve.1`(§7.3), `discovery.1`(§8.1), `status_page.1`(§8.2). 구현한 기능만 넣는다(설정으로 꺼 둔 기능도 구현했으면 넣고, 켜짐 여부는 `admin.status`에 있음).
- v1.1 서버가 덧붙이는 키(v1 클라이언트는 모르는 키를 무시한다):
  - `hello`: `features`(문자열 배열), `claimed`(bool), `claim_expires_in_sec`(클레임 창이 열려 있을 때만, §7.1)
  - `auth` 응답: `role`
  - `core.info`: `features`, `role`, `name`
  - `pair` 응답: `role`
  - `stream.start`: `kind`(진단 티켓만), `content_type`(진단 티켓만), `actual_start_frame`(§3, 정확히 아는 `original`만)
- v1.1 서버가 덧붙이는 값: `library.track_meta`의 `status`에 `missing`(§2.5). v1 서버는 같은 경우 `not_found`로 거절한다.
- v1 클라이언트가 v1.1 서버에서 겪는 변화는 없다: 새 명령을 보내지 않고, 구독하지 않으므로 이벤트를 받지 않고, 기존 명령의 응답 키는 그대로다. v1에서 페어링한 기기는 `admin`/`owner`가 되므로 권한도 잃지 않는다.
- v1.1 클라이언트가 v1 서버를 만나면 `hello.features`가 없다 → v1 기능만 쓴다(`pair`에 `name`을 넣지 않음, `pair.request`·`admin.*`·`events.*`를 보내지 않음).

### 8.5 골든 벡터

`tests/contract/`의 JSON은 언어와 상관없는 계약이다. C++ 검사(`contract` ctest, `tests/contract_tests.cpp`)가 서로 맞는지 확인하고, 앱 쪽 Dart·Swift 검사가 같은 파일을 읽는다.

| 파일 | 내용 |
|---|---|
| `words.json` | 모든 명령: 평면(인증 전·세션), 최소 역할, 기능 이름, 인자 규격, 응답 필수 키, 명령별 거절 코드; 설정 키 규격 |
| `messages.json` | 명령마다 성공 예와 거절 예(호출 역할, 인자, 기대 결과). 거절 코드마다 예가 하나 이상 |
| `refusal_codes.json` | §8.3 목록 |
| `pairing_vectors.json` | 코드 정규화, v1 `pair` 증명, §7.3 commit·SAS·`server_proof` 계산 값, 출발지 키·잠금 시간(§7.1), 승인 한도(§7.3), 연결 등급(§7.4), `name`·`core_name`·`p256spki` 형식 예 |
| `events.json` | 이벤트 프레임 예와 주제별 필수 키 |
| `discovery.json` | TXT 예(서버가 내보내도 되는가·클라이언트가 받아들이는가), `id` 앞부분 비교 |
| `status_page.json` | 첫 바이트·요청 줄 → 응답 코드, `status.json` 허용·금지 키 |
| `compat.json` | v1/v1.1 `hello`·`auth`·`core.info` 예와 v1 클라이언트가 그것을 받아들이는지 |
