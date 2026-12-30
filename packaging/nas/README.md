# NAS에 FIDENNE Core 0.2.0 설치하기

FIDENNE Core 0.2.0 독립 서버는 **NAS(Docker)와 Ubuntu Linux 24.04 LTS**를 지원합니다. Windows용 Fidenne 0.2.0 출시 후보에서는 **라이브러리 → Core → 이 PC의 음악 보내기**에서 PC의 음악을 다른 기기로 보낼 수 있습니다. Mac용 Fidenne 0.8.8에서는 Core 서버에 연결해 음악을 들을 수 있습니다.

이 문서는 Synology, QNAP, Unraid에서 Docker로 실행하는 방법을 안내합니다. 이번 첫 실행 시험은 WSL Linux amd64에서만 진행했고 합성 자료 3개 사례의 8개 확인 항목을 통과했습니다. **실물 NAS 설치와 Ubuntu 직접 설치 후 systemd 구동은 이 시험에서 검증하지 않았습니다.** NAS의 사용자 권한, 메뉴 위치, ARM 성능은 제품과 버전에 따라 달라질 수 있습니다.

서버 전체와 서버 전용 소스·헤더는 [GPL-3.0-only](../../LICENSE), 공유 코드와 앱용 clientlib·브리지, 참조 클라이언트 및 SDK는 [Apache-2.0](../../LICENSES/Apache-2.0.txt)입니다. 비공개 앱 본체는 포함하지 않습니다. [라이선스 범위](../../LICENSING.md)와 [외부 구성요소 고지](../../THIRD_PARTY_NOTICES.md)를 참고하세요.

위 링크는 소스 트리 기준입니다. 배포 묶음에서는 이 안내가 있는 `nas` 폴더의 상위 `templates` 폴더에서 `README.md`, `LICENSE`, `LICENSES/`, `LICENSING.md`, `NOTICE`와 `THIRD_PARTY_NOTICES.md`를 확인하세요.

## Core에 연결할 폴더를 먼저 정하세요

**설치 전에 음악 폴더 연결 범위를 확인하세요.** 기본 템플릿을 그대로 적용하면 Synology는 `/volume1`, QNAP은 `/share`, Unraid는 `/mnt/user`를 통째로 읽기 전용으로 연결합니다. 읽기 전용이어도 Core가 해당 범위에서 접근 가능한 폴더명과 파일명을 살펴볼 수 있습니다. 목록에서 나중에 음악 폴더를 하나 고르더라도 처음부터 연결한 범위가 줄어들지는 않습니다.

- 첫 실행 때 기기를 등록하기 전에도 Core가 `/nas` 아래의 폴더 이름과 파일 확장자 등을 살펴 음악 폴더 후보를 찾습니다. 읽을 수 있고 자동 등록 기준을 충족하는 후보가 정확히 하나라면 그 폴더를 등록하고 색인을 시작합니다. 여러 개면 관리자가 골라야 합니다. 후보가 없어도 직접 추가할 수 있습니다.
- 등록한 폴더에서 음원의 태그와 형식, 표지를 읽습니다. 재생할 때는 음원을 읽어 전송합니다. 원본 음원과 표지를 바꾸거나 음악 폴더에 캐시를 만들지 않습니다.
- 쓰기 가능한 `/config`에는 보관함 DB(`library.db`), 기기 등록 DB(`auth.db`), 설정, 키, 로그, 표지 캐시(`art_cache/`)가 저장됩니다. **Core 전용 폴더를 따로 만들고** 다른 사용자에게 공유하지 마세요. 진입점에서 이 폴더와 하위 파일의 소유권을 변경할 수 있습니다.

### 개인 음악 폴더만 연결하는 예

아래 경로는 예시입니다. 실제로 존재하는 음악 폴더를 지정하세요. 기존의 넓은 연결을 **교체**합니다. 좁은 연결을 한 줄 추가하고 넓은 연결을 남겨 두면 기존 범위도 계속 읽을 수 있습니다.

| NAS | 템플릿 | 음악 폴더 설정 예시 |
|---|---|---|
| Synology | [Container Manager 프로젝트](synology/compose.yaml) | `- /volume1/Music/Personal:/nas/music:ro` |
| QNAP | [Container Station 애플리케이션](qnap/compose.yaml) | `- /share/Music/Personal:/nas/music:ro` |
| Unraid | [Docker 템플릿](unraid/fidenne-core.xml) | Music의 호스트 경로를 `/mnt/user/Music/Personal`로 바꾸고 대상 `/nas/user`와 읽기 전용 `ro`를 유지합니다. |

Synology 예시에서 `volumes` 부분은 다음과 같습니다. 첫 줄은 설정 폴더, 둘째 줄은 음악 폴더입니다.

```yaml
    volumes:
      - /volume1/docker/fidenne-core/config:/config
      - /volume1/Music/Personal:/nas/music:ro
```

처음부터 이 음악 폴더를 지정하고 자동 탐색을 끄려면 같은 서비스에 아래 설정을 추가하세요. 경로는 컨테이너 안의 경로입니다. 이 설정이 있는 동안 폴더 추가·제거는 잠깁니다.

```yaml
    environment:
      FIDENNE_MUSIC_ROOTS: "/nas/music"
```

## 1. 이미지 준비

NAS CPU에 맞는 이미지를 사용하세요. Linux amd64 컴퓨터에서 같은 아키텍처의 NAS용 이미지를 직접 만들려면 Core 소스의 최상위 폴더에서 실행합니다.

```sh
docker build -f docker/Dockerfile -t fidenne-core:0.2.0 .
docker save fidenne-core:0.2.0 | gzip > fidenne-core-0.2.0-amd64.tar.gz
```

ARM64용 빌드는 [소스 루트 안내](../../README.md)를 참고하세요. 템플릿의 `image` 값은 불러온 이미지 태그와 같아야 합니다. Synology에서는 Container Manager의 이미지 추가, QNAP에서는 Container Station의 이미지 가져오기를 사용합니다. Unraid에서는 `docker load -i fidenne-core-0.2.0-amd64.tar.gz`로 불러올 수 있습니다.

## 2. 템플릿 적용

1. 설정 전용 폴더를 만듭니다. 기본 경로는 Synology `/volume1/docker/fidenne-core/config`, QNAP `/share/Container/fidenne-core/config`, Unraid `/mnt/user/appdata/fidenne-core`입니다.
2. Synology에서는 Container Manager의 프로젝트, QNAP에서는 Container Station의 애플리케이션을 만들고 해당 Compose 파일을 사용합니다. Unraid에서는 XML을 `/boot/config/plugins/dockerMan/templates-user/my-fidenne-core.xml`로 복사하고 Docker의 Add Container에서 이 템플릿을 선택합니다.
3. 실행 전에 위 예시처럼 음악 경로를 조정합니다. 호스트 네트워크, 음악 폴더의 읽기 전용 설정과 템플릿의 권한 제한을 유지하세요. 같은 설정 폴더에는 컨테이너 하나만 실행합니다. 같은 폴더에 두 번째 컨테이너를 실행하면 종료 코드 5로 재시작을 반복할 수 있습니다.

<a id="register"></a>
## 3. 앱에서 주소를 직접 입력해 첫 기기 등록

1. 같은 LAN에서 NAS의 주소를 확인합니다. 기본 포트는 `19420`입니다. 아래 첫 명령으로 현재 리스너를 확인하고 두 번째 명령으로 최초 등록 코드(클레임 코드)를 확인합니다. 로그와 등록 코드는 공유하지 마세요.
2. Core 등록을 지원하는 FIDENNE 앱에서 **주소 직접 입력**을 선택하고 NAS의 LAN 주소와 포트를 입력합니다. 해당 Core의 최초 등록 코드를 입력하면 첫 기기가 소유자(`owner`)가 됩니다.
3. 앱 버전에 따라 지원하는 등록 방식, 폴더 관리와 재생 기능이 다릅니다. 자동 검색이나 QR 인식을 전제로 하지 않습니다. 처음 등록할 때 별도의 `pair` 명령은 필요하지 않습니다.

```sh
docker exec fidenne-core fidenne-core status
docker logs fidenne-core
```

<a id="folders"></a>
## 4. 음악 폴더 확인과 수동 추가

등록된 폴더부터 확인합니다. 자동 등록된 폴더가 맞으면 다시 추가할 필요가 없습니다.

```sh
docker exec fidenne-core fidenne-core folders list
```

후보가 여러 개이거나 자동 등록되지 않았다면 폴더 관리를 지원하는 앱의 관리자 화면에서 원하는 폴더를 선택합니다. 또는 NAS 터미널에서 다음처럼 컨테이너 안의 경로를 지정하세요. 위 Unraid 예시에서는 `/nas/music` 대신 `/nas/user`입니다.

```sh
docker exec fidenne-core fidenne-core folders add /nas/music
docker exec fidenne-core fidenne-core status
```

보이지 않는 폴더가 있으면 실제 연결 경로와 해당 사용자의 폴더 접근 및 파일 읽기 권한을 확인합니다. Synology ACL 동작은 실물에서 확인하지 않았습니다. 상위 볼륨 전체로 범위를 넓히기 전에 아래 사용자 설정부터 확인하세요.

## 네트워크 범위

템플릿은 호스트 네트워크를 사용합니다. 기본 설정은 LAN과 사용 가능한 Tailscale 인터페이스를 대상으로 합니다. LAN만 사용하려면 `FIDENNE_BIND_MODE=lan_only`로 설정하세요. NAS별 Tailscale 연결은 실물에서 검증하지 않았습니다.

## 업데이트와 되돌리기

1. 새 이미지 파일을 같은 방법으로 올립니다(태그만 바뀜).
2. compose의 `image:` 태그를 새 버전으로 바꾸고 프로젝트(애플리케이션)를 다시 빌드·시작합니다.
3. 설정 폴더는 그대로 쓰입니다. 라이브러리 DB 형식이 바뀌면 Core가 시작할 때 옮기고, 그 전에 `config/backups/`에 `library-<시각>.db` 백업을 남깁니다.
4. 문제가 생기면 `image:` 태그를 이전 버전으로 되돌립니다. 단, 새 버전이 라이브러리 DB 형식을 이미 바꿨다면 이전 버전은 그 DB를 열지 않고 멈춥니다(형식을 몰래 낮추지 않음). 이때는 컨테이너를 멈추고 `config/library.db`를 다른 곳에 옮긴 뒤, 업데이트 직전에 생긴 `config/backups/library-<시각>.db`를 `config/library.db`로 복사하고 다시 시작하세요. 업데이트 뒤에 만든 플레이리스트 변경은 사라집니다. 기기 연결 정보(`auth.db`)는 별도 파일이라 그대로 남습니다.

## 실물에서 확인할 항목

- [ ] 각 NAS UI가 `read_only`, `cap_drop`, `cap_add`, `security_opt`, `tmpfs`를 받아들이는지
- [ ] Synology ACL이 기본 사용자(10420)에게 음악 공유 폴더 읽기를 허용하는지, 또는 `PUID`/`PGID`가 필요한지
- [ ] 기본 사용자로 음악 공유 폴더를 읽을 수 있는지
- [ ] Tailscale 사용 시 NAS에서 대상 인터페이스가 보이고 Core가 해당 주소에 바인딩하는지
- [ ] NAS 재부팅 뒤 컨테이너가 자동으로 다시 뜨는지
- [ ] 저전력 모델에서 Opus 변환 1개가 끊기지 않는지
- [ ] 7일 장기 실행에서 메모리가 늘지 않는지(`tests/soak/` 참고)

## 직접 정하고 싶을 때

템플릿에는 일부러 `environment` 블록을 두지 않았습니다. 필요한 값만 직접 추가하세요. Unraid는 **Add Container** 화면의 Variables 또는 템플릿 XML의 `<Config ... Type="Variable">`로 추가합니다.

- **`PUID`/`PGID`**: 둘 다 없으면 `10420:10420`으로 실행합니다. 하나만 정하면 다른 하나는 `1000`입니다. 설정 폴더 소유자가 이미 맞으면 `chown`하지 않고, 다를 때만 한 번 `chown -R`합니다. 음악 폴더는 건드리지 않습니다. 기본 설정에서는 컨테이너가 `DAC_READ_SEARCH` 권한을 유지할 수 있으므로 읽는 범위를 제한할 때는 마운트 경로를 좁히세요.
- **`FIDENNE_MUSIC_ROOTS`**: 보통 두지 않습니다. 설정하면 폴더 관리가 잠기고 그 폴더만 씁니다. 기존 `/music` 설치(설정 폴더에 `settings.json`이 없고 `library.db`와 컨테이너의 `/music`이 있는 경우)는 첫 시작 때 자동으로 `/music`을 씁니다.
- **`FIDENNE_SERVE_ENABLED`**: 기본값은 headless에서 켜짐입니다. 끄려면 `false`.
- **`FIDENNE_PORT`**: 기본 19420.
- **`FIDENNE_BIND_MODE`**: `lan_and_tailscale`(기본) 또는 `lan_only`.
- **`FIDENNE_MAX_STREAMS`**(기본 4), **`FIDENNE_MAX_TRANSCODES`**(기본 2, 저전력 NAS는 `1` 권장), **`FIDENNE_ART_CACHE_MB`**(기본 512), **`FIDENNE_RESCAN_INTERVAL_MIN`**(기본 360, `0`은 주기 스캔 끔).
- 이미지에 이미 정해진 값: `FIDENNE_HOST_TYPE=docker`, `FIDENNE_CONFIG_DIR=/config`, `FIDENNE_LOG_STDERR=1`.

NAS 사용자에 맞게 실행하려면 Compose 서비스에 아래 값을 추가합니다. 이미 `environment`가 있다면 그 안에 두 값을 넣으세요.

```yaml
    environment:
      PUID: "1026"
      PGID: "100"
```

이 값을 정한 뒤에는 설정 폴더 소유자와 음악 폴더 읽기 권한이 그 사용자에 맞는지 확인하세요.
