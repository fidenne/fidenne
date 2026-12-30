# FIDENNE Core 0.2.0

FIDENNE Core 0.2.0 독립 서버는 **NAS(Docker)와 Ubuntu Linux 24.04 LTS**를 지원합니다. Windows용 Fidenne 0.2.0 출시 후보에서는 **라이브러리 → Core → 이 PC의 음악 보내기**에서 PC의 음악을 다른 기기로 보낼 수 있습니다. Mac용 Fidenne 0.8.8에서는 Core 서버에 연결해 음악을 들을 수 있습니다.

FIDENNE Core는 음악 폴더를 읽기 전용으로 색인하고, 등록한 기기에 원본 또는 Opus로 음악을 전송합니다. [NAS 설치 안내](packaging/nas/README.md)와 [통신 규격](docs/PROTOCOL.md)을 참고하세요.

배포 묶음을 풀었다면 설치 안내는 `templates/nas/README.md`, 일반 Compose 예시는 `templates/compose.yaml`에 있습니다. 아래 문서 링크와 빌드 명령은 소스 트리 기준입니다.

## NAS와 Docker에서 음악 폴더를 연결하기 전에

**컨테이너에는 공유하려는 음악 폴더만 연결하세요.** 읽기 전용(`:ro`)은 쓰기를 막지만 이름이나 내용의 열람까지 막지는 않습니다. NAS 템플릿의 기본 연결을 그대로 쓰면 볼륨이나 공유 영역 전체에서 접근 가능한 폴더명과 파일명을 살펴볼 수 있습니다. 개인 문서와 백업이 섞인 상위 경로를 연결하지 마세요.

1. 처음 실행하면 기기를 등록하기 전에도 Core가 연결된 `/nas` 아래에서 폴더명과 파일 확장자 등을 살펴 음악 폴더 후보를 찾습니다.
2. 아직 폴더 설정이 없고 자동 등록 기준을 충족하는 읽기 가능한 후보가 하나면 그 폴더를 자동으로 추가합니다. 여럿이거나 하나도 없으면 관리자가 직접 선택합니다. [폴더 확인 및 추가](packaging/nas/README.md#folders)를 참고하세요.
3. 등록한 폴더에서 음원과 표지를 읽습니다. 음원 파일과 원본 표지를 수정하지 않습니다. 곡 정보와 색인은 `/config/library.db`에, 표지 썸네일은 `/config/art_cache`에 저장합니다. 설정, 기기 등록 정보와 키도 있는 `/config`는 음악 폴더와 분리한 전용 쓰기 가능 폴더로 두세요.

## 라이선스와 공개 범위

- Core 서버 전체와 서버 전용 소스·헤더(`src/cli/`, `src/daemon/`, `src/library/`, `src/worker/`, `src/core/`)에는 [GPL-3.0-only](LICENSE)가 적용됩니다. [GPL 원문 사본](LICENSES/GPL-3.0-only.txt)도 제공합니다.
- 공유 코드(`src/common/`, `src/net/`, `src/platform/`), 앱 연결용 `clientlib/`와 브리지, 참조 클라이언트와 SDK는 [Apache-2.0](LICENSES/Apache-2.0.txt)을 유지합니다. 이전에 Apache-2.0으로 제공된 사본의 허가는 유지됩니다. 비공개 FIDENNE 앱 본체는 이 공개 범위에 포함되지 않습니다.
- 파일별 적용 범위는 [LICENSING.md](LICENSING.md), 저작권 및 외부 구성요소 고지는 [NOTICE](NOTICE)와 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)에 있습니다.

## 무엇을 하나

- **색인**: FLAC, WAV, AIFF, MP3, ALAC·AAC(m4a), DSF·DFF 태그와 형식을 자체 파서로 읽어 SQLite(FTS5)에 저장합니다. 파일 파싱은 별도 프로세스(`fidenne-scan-worker`)가 하므로, 망가진 파일이 워커를 죽이거나 멈춰도 그 파일만 `corrupt`로 표시되고 서버는 계속 돕니다.
- **음악 폴더는 절대 쓰지 않습니다.** 일반 재생 요청은 곡 ID를 사용합니다. 관리자는 폴더 목록에서 경로를 확인할 수 있습니다.
- NAS 마운트가 빠지면 그 루트를 `offline`으로 두고 곡 정보는 지우지 않습니다. 돌아오면 증분 스캔만 합니다.
- **전송**: `original`(바이트 그대로, 시크 지원) 또는 `opus-256`·`opus-128`(메모리 안에서 변환, 디스크에 오디오를 쓰지 않음).
- **기기 연결**은 같은 LAN에서 시작합니다. 등록한 기기별로 접근을 해제할 수 있습니다. 앱마다 Core 등록, 폴더 관리, 재생 및 지원 형식이 다를 수 있습니다.

## Ubuntu Linux 24.04 LTS에 직접 설치

Docker 없이 설치하려면 아래 명령으로 빌드한 뒤 [systemd 설치 안내](packaging/systemd/README.md)를 따르세요. 서비스를 시작하기 전에 `/etc/fidenne-core/fidenne-core.env`에서 `FIDENNE_MUSIC_ROOTS=/srv/music`처럼 원하는 음악 폴더를 직접 지정하세요. 전용 사용자 `fidenne`에는 해당 음악 폴더의 읽기와 디렉터리 접근 권한만 부여합니다. systemd 설치의 설정과 DB는 `/var/lib/fidenne-core`에 저장됩니다.

```bash
sudo apt install build-essential cmake pkg-config libssl-dev libsqlite3-dev zlib1g-dev \
  libflac-dev libopus-dev libogg-dev libopusenc-dev libopusfile-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

결과물:

| 파일 | 설명 |
|---|---|
| `fidenne-cored` | 서버 데몬 |
| `fidenne-scan-worker` | 파일 파싱 워커(데몬이 띄움, 같은 폴더에 둠) |
| `fidenne-core` | 관리 CLI |
| `fidenne-core-client` | 참조 클라이언트(시험용, `libopusfile`이 있을 때만) |

## Docker로 실행

### 이미지 빌드 (linux/amd64, linux/arm64)

```bash
docker/build-image.sh --tag fidenne-core:0.2.0                   # 아래 실행 예제·compose와 같은 태그, 이 컴퓨터와 같은 아키텍처
docker/build-image.sh --platform linux/arm64                     # ARM NAS용 (x86에서는 QEMU 필요)
docker/build-image.sh --platform linux/arm64 --base ubuntu-base  # Docker Hub 없이 빌드
```

- 태그는 `fidenne-core:<버전>-<아키텍처>`입니다(예: `fidenne-core:0.2.0-arm64`). `--tag`로 바꿀 수 있습니다.
- x86 컴퓨터에서 arm64를 빌드하려면 QEMU binfmt가 있어야 합니다. Debian·Ubuntu는 `apt install qemu-user-static`이면 됩니다. 에뮬레이션이라 amd64보다 몇 배 느립니다(4코어 x86에서 처음 빌드 약 10분).
- `--base ubuntu-base`는 Docker Hub의 `ubuntu:24.04` 대신 Canonical이 제공하는 같은 릴리스의 Ubuntu Base 압축 파일을 받아 씁니다. `SHA256SUMS`의 Ubuntu 아카이브 서명(`ubuntu-keyring`)과 체크섬을 확인한 뒤 로컬 이미지로 가져옵니다. Docker Hub 익명 요청 제한(429)에 걸릴 때 쓰세요.
- Dockerfile은 BuildKit 내장 문법만 써서 `docker/dockerfile` 프런트엔드 이미지를 따로 받지 않습니다.
- 예전처럼 `docker build -f docker/Dockerfile -t fidenne-core:0.2.0 .`도 그대로 됩니다.

### 실행과 최초 등록

저장소 루트에서 `docker/compose.yaml`의 `/path/to/music`을 실제 개인 음악 폴더로 바꾸세요. 음악 폴더와 설정 전용 폴더를 미리 만듭니다. 예를 들어 개인 음악 폴더가 `/srv/alex/Music`이면 다음 두 줄만 마운트합니다.

```yaml
    volumes:
      - ./config:/config
      - /srv/alex/Music:/nas/music:ro
```

`./config`는 Compose 파일을 기준으로 합니다. 기본 실행 사용자는 `10420:10420`이며 진입점이 설정 폴더의 소유권을 바꿀 수 있습니다.

```sh
docker compose -f docker/compose.yaml up -d
docker exec fidenne-core fidenne-core status
docker exec fidenne-core fidenne-core folders list
```

같은 LAN에서 Core 등록을 지원하는 앱의 **주소 직접 입력**을 선택합니다. 서버의 LAN 주소와 포트(기본 `19420`)를 입력하고 컨테이너 로그에 표시된 최초 등록 코드로 연결하세요. 첫 등록 기기는 소유자(`owner`)가 됩니다. 로그와 코드는 공유하지 마세요. [NAS 등록 절차](packaging/nas/README.md#register)에 자세한 설명이 있습니다.

## 관리 명령

```sh
fidenne-core status
fidenne-core folders list
fidenne-core devices list
fidenne-core rescan
```

컨테이너에서는 위 명령 앞에 `docker exec fidenne-core`를 붙입니다. `fidenne-core pair`는 별도 관리자 기기를 추가할 때 120초 동안 등록을 허용합니다. 소유자 이외 기기의 접근을 해제하려면 `fidenne-core devices revoke <device_id>`를 사용하세요.

## 설정 (환경 변수)

| 변수 | 기본값 | 설명 |
|---|---|---|
| `FIDENNE_SERVE_ENABLED` | 서버 모드 `true` | `false`로 설정하면 네트워크 리스너를 열지 않습니다 |
| `FIDENNE_MUSIC_ROOTS` | 미지정 | 지정하면 해당 경로만 쓰고 폴더 관리와 자동 탐색을 끕니다. Linux에서 여러 경로는 `:`로 구분합니다 |
| `FIDENNE_CONFIG_DIR` | `/config` | DB, 키, 로그, 아트 캐시 |
| `FIDENNE_PORT` | `19420` | 제어·미디어 공용 TCP 포트 |
| `FIDENNE_BIND_MODE` | `lan_and_tailscale` | 또는 `lan_only` |
| `FIDENNE_IFACE_POLL_SEC` | `5` | 네트워크 주소 재확인 주기(1–60) |
| `FIDENNE_MAX_STREAMS` / `FIDENNE_MAX_TRANSCODES` | `4` / `2` | 동시 스트림·변환 상한 |
| `FIDENNE_MAX_CONTROL_SESSIONS` | `8` | 동시 제어 세션 |
| `FIDENNE_ART_CACHE_MB` | `512` | 썸네일 캐시 상한 |
| `FIDENNE_RESCAN_INTERVAL_MIN` | `360` | 전체 재스캔 주기(0이면 끔) |
| `FIDENNE_ROOT_PROBE_SEC` | `30` | 루트 연결 상태 확인 주기(5–3600) |
| `PUID` / `PGID` | 둘 다 미지정 시 `10420:10420` | Docker에서 실행할 사용자와 그룹 |

## 시험

```bash
cmake -S . -B build -DFIDENNE_TEST_HOOKS=ON -DFIDENNE_BUILD_TESTS=ON && cmake --build build -j
./build/fidenne-unit-tests
sudo tests/e2e/run_e2e.sh build                 # ffmpeg 필요, lo에 시험 주소를 붙입니다
sudo tests/e2e/docker_e2e.sh build /tmp/fidenne-e2e/music fidenne-core:0.2.0         # iproute2(ip, ss) 필요
sudo tests/e2e/docker_e2e.sh build /tmp/fidenne-e2e/music fidenne-core:0.2.0-arm64   # arm64 이미지 (x86에서는 QEMU로 실행)
```

`docker_e2e.sh`의 참조 클라이언트는 호스트에서 돌고, 컨테이너만 이미지의 아키텍처로 돕니다. 음악 폴더는 `tests/e2e/make_fixtures.sh <폴더>`로 만듭니다.

`FIDENNE_TEST_HOOKS`는 장애 주입 시험용입니다(워커 크래시·멈춤, 멈춘 루트 탐지, 읽기 중 멈춘 스트림). 배포 빌드에서는 끄세요(기본 꺼짐). 이 옵션 없이 빌드하면 e2e는 장애 주입 항목을 건너뜁니다.

### 퍼징

WebSocket 핸드셰이크·프레임 해석, 태그 파서(FLAC·MP3·MP4·WAV·AIFF·DSF·DFF), 텍스트 처리(JSON 깊이·base64url·커서·검색어·UTF-8 정규화), LAN 상태 페이지 요청, mDNS 패킷에 libFuzzer 대상 6개가 있습니다. clang이 필요합니다.

```bash
CC=clang CXX=clang++ cmake -S . -B build-fuzz -DFIDENNE_FUZZ=ON && cmake --build build-fuzz -j
./build-fuzz/fidenne-fuzz-probe -max_total_time=300 tests/fuzz/corpus/probe
```

대상 이름은 `ws_handshake`, `ws_frames`, `probe`, `text`, `http_status`(LAN 상태 페이지 요청 파서), `mdns`(mDNS 패킷 해석·응답)입니다. 퍼저가 없는 빌드에서도 `ctest`가 씨앗 말뭉치(`tests/fuzz/corpus/`)를 한 번씩 다시 돌립니다. libFuzzer는 시험 도구라 배포물에 들어가지 않습니다.

## 검증 범위와 알려진 제한

- 이번 첫 실행 시험은 WSL의 Linux amd64 격리 환경에서만 진행했습니다. 합성 자료를 사용한 3개 사례에서 8개 확인 항목이 모두 통과했습니다.
- Ubuntu 24.04 amd64 빌드와 systemd 서비스 정의를 확인한 이력은 있습니다. 이번 시험에서는 Ubuntu에 직접 설치해 systemd로 구동하는 전체 과정과 실물 NAS의 접근 권한, ARM 기기 성능 및 장기 운전을 검증하지 않았습니다.
- 앱 버전에 따라 자동 검색과 QR 등록을 지원하지 않을 수 있습니다. 먼저 주소를 직접 입력하세요. 실제 앱별 설치·재생 결과는 서버 시험 결과와 구분해야 합니다.
- ALAC·AAC는 `start_ms > 0` 시크를 지원하지 않습니다(처음부터 받아 앱에서 시크).
- 시크한 `original` 스트림은 헤더의 데이터 길이 필드가 원본 그대로입니다. 일반 디코더(ffmpeg 등)는 끝에서 "패킷 길이" 경고를 낼 수 있고, FIDENNE 엔진은 받은 바이트 수로 끝을 판단해야 합니다.
- SQLite는 배포판 시스템 라이브러리(3.45, FTS5 포함)를 씁니다.
