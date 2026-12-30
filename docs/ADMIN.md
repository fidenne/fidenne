# FIDENNE Core 관리 안내 (계약 v1.1)

이 문서는 Core를 **셸 없이** 관리하는 방법과, 셸이 있는 사람을 위한 같은 기능의 CLI를 정리한다. 명령의 정확한 형식은 [PROTOCOL.md](PROTOCOL.md) §5–8, 골든 벡터는 `tests/contract/`가 정본이다. 이 문서의 v1.1 항목은 **계약**이며, 각 기능을 구현한 Core 버전부터 동작한다(앱은 Core가 알리는 `features`로 판단한다).

## 1. 원칙

- 서버 패키지(Docker·NAS 템플릿·`.deb`)를 설치하는 것이 LAN·Tailscale에서 서비스해도 된다는 동의다. 나머지는 앱에서 한다.
- Core는 밖으로 먼저 연결하지 않는다. 업데이트 확인은 앱이 하고 Core는 버전만 알린다.
- 관리 기능은 **페어링된 제어 채널** 위의 역할 기반 명령(`admin.*`)으로만 열린다. 웹 관리 화면은 없다. LAN 상태 페이지(§6)는 읽기 전용이다.

## 2. 역할

| 역할 | 누구 | 할 수 있는 것 |
|---|---|---|
| owner | 처음 클레임한 기기, 언제나 하나 | 모든 관리 + 소유권 넘기기 |
| admin | owner·admin이 관리자로 들인 기기 | 폴더·기기·페어링·설정·진단 |
| listener | 승인·추가로 들어온 기기의 기본값 | 듣기(탐색·검색·스트림·재생목록), 스캔·상태 알림 |

- v1에서 페어링한 기기는 업그레이드할 때 **가장 최근에 연결한 기기** 하나가 owner, 나머지가 admin이 된다(그때는 셸 접근이 있어야 페어링할 수 있었다). 업그레이드 전에 `auth.db` 백업을 먼저 만든다. owner가 30일 넘게 연결하지 않으면 앱이 알려 주므로, 그 기기를 더 쓰지 않으면 다른 기기로 넘기거나 아래 복구를 쓴다.
- "클레임됨"은 해제되지 않은 owner가 있다는 뜻이다. 클레임된 뒤 owner를 없애는 방법은 없고 넘기는 방법만 있다.
- owner는 다른 기기가 해제·강등할 수 없고, 자기 자신도 해제·강등할 수 없다. 다른 기기를 owner로 지정하면 넘어가고, 넘긴 기기는 admin이 된다.
- listener가 관리 명령을 보내면 `forbidden`이다. 앱은 listener에게 읽기 전용 상태 줄만 보여 준다.
- 어느 기기든 앱의 "이 기기 연결 해제"(`device.forget`)로 스스로 빠질 수 있다. owner는 먼저 다른 기기에 넘겨야 한다.

## 3. 처음 설정 (클레임)

1. Core를 처음 시작하면(owner가 없음) **클레임 창**이 30분 동안 열린다.
2. Core는 시작할 때와 5분마다 로그에 12글자 **클레임 코드**와 텍스트 QR을 찍는다. 로그 보는 곳:
   - Synology: Container Manager › 컨테이너 › fidenne-core › 로그
   - QNAP: Container Station › 컨테이너 › 로그
   - Unraid: Docker › 로그 아이콘
   - `.deb`: `journalctl -u fidenne-cored`
3. 앱에서 Core 추가 → 발견된 "클레임 전" Core 선택 → 코드 입력. 이 기기가 owner가 된다.
4. 30분 안에 못 했으면 컨테이너(서비스)를 다시 시작한다. 새 코드로 다시 열린다.

- 클레임은 같은 사설 LAN에서만 된다(Tailscale에서는 안 됨).
- 같은 기기(같은 주소)에서 코드를 3번 틀리면 그 주소만 잠깐 잠긴다(60초부터 두 배씩, 최대 15분). 다른 기기는 계속 시도할 수 있고, 클레임 창 자체는 닫히지 않는다. 다만 한 창에서 실패가 모두 10,000번에 이르면 창이 닫힌다. 그때는 Core를 다시 시작하거나 셸에서 `fidenne-core claim`을 실행한다.
- 코드는 진단 묶음·상태 페이지·발견 광고에 나가지 않는다. 로그를 남에게 보낼 때는 코드 줄을 지운다.
- 앱이 켠 Core(`host_type=app`)는 주인이 그 컴퓨터의 앱이라 클레임 창이 없고, 어떤 기기도 `owner`가 되지 않으며 기기는 코드·승인으로 `listener` 또는 `admin`으로만 들어온다.

### 모든 관리 기기를 잃었을 때 (복구)

설정 폴더(`/config`, `.deb`는 `/var/lib/fidenne-core`)에 빈 파일 `claim`을 만들고 Core를 다시 시작한다. NAS의 파일 관리자(File Station 등)로 할 수 있어 SSH가 필요 없다. 클레임 창이 다시 열리고, 클레임한 기기가 새 owner, 이전 owner는 admin이 된다. 쓰고 나면 파일은 Core가 지운다.

셸이 있으면 `fidenne-core claim`이 같은 일을 재시작 없이 한다.

## 4. 기기 더하기

| 방법 | 언제 | 어떻게 |
|---|---|---|
| 관리 앱에서 추가 | 새 기기가 옆에 있을 때 | 관리 앱의 "기기 추가" → 코드·QR이 뜸(최대 5분) → 새 기기에서 입력·스캔. 같은 LAN에서만 |
| 승인 | 새 기기가 Core를 찾았을 때, Tailscale로 밖에 있을 때도 | 새 기기에서 "연결 요청" → 관리 앱에 "<기기 이름>이 연결하려고 합니다"와 6자리 숫자 → **두 화면의 숫자가 같을 때만** 승인 |
| CLI | 셸이 있을 때 | `fidenne-core pair`(120초, 이렇게 들어온 기기는 admin) |

- 승인 요청은 2분 뒤 사라지고, 한 번에 3개까지만 대기한다(한 주소에서 하나). 6자리 숫자가 다르면 거부한다 — 누군가 중간에서 가로채려는 것일 수 있다. 거부한 주소는 10분 동안 다시 요청하지 못한다.
- 관리 앱에 "공개되지 않은 연결 요청이 버려졌습니다"가 자주 보이면 누군가 승인 경로를 시험하는 것일 수 있다. 그때는 같은 LAN에서 "기기 추가" 코드로 들인다.
- 이름에 보이지 않는 문자나 글자 방향을 바꾸는 문자가 든 요청은 Core가 받지 않는다(승인 화면에서 이름으로 속이지 못하게).
- 새 기기의 기본 역할은 listener다. 관리자로 들일 때 역할을 admin으로 고른다.

## 5. 일상 관리 (앱)

| 화면 | 명령 | 비고 |
|---|---|---|
| 개요 | `admin.status`, `admin.health` | 버전, 가동 시간, 주소(LAN/Tailscale), 경고 |
| 폴더 | `admin.folders.list` · `.candidates` · `.browse` · `.add` · `.remove`, `admin.rescan` | 감지 기준 폴더 아래만 고를 수 있다(밖이면 `outside_base`). 폴더를 빼도 음악 파일은 그대로고, 곡은 목록에서만 빠진다(재생목록 항목과 곡 ID는 남아 폴더를 다시 넣으면 돌아온다). 음악을 새 디스크로 옮겼으면 **옛 폴더를 먼저 빼고** 새 폴더를 넣는다: 옛 폴더가 남아 있으면 새 쪽은 사본으로 보고 새 ID를 준다 |
| 기기 | `admin.devices.list` · `.rename` · `.set_role` · `.revoke` | 해제하면 그 기기의 연결이 1초 안에 끊긴다. 기기 이름은 1–64글자, 보이지 않는 문자 없음. admin은 자기 역할을 듣기 전용으로 낮출 수 있다 |
| 이 기기 연결 해제 | `device.forget` | 어느 역할이든 자기 기기만. 응답 뒤 그 기기의 연결이 모두 닫힌다. owner는 먼저 넘긴다 |
| 승인 | `admin.pairing.open` · `.close` · `.requests` · `.approve` · `.deny` | |
| 설정 | `admin.settings.get` · `.set` | 아래 표 |
| 진단·백업 | `admin.diag.export`, `admin.backup.status` | 진단 묶음에는 경로·이름·코드가 없다 |

### 감지 기준 폴더

| 설치 | 기준 폴더 |
|---|---|
| 컨테이너 | `/nas` (템플릿이 NAS 볼륨을 `/nas/...`에 읽기 전용으로 붙인다) |
| `.deb`·macOS | `/srv`, `/mnt`, `/media`, `/volume*`, `/share`, `/home/*/Music`, `~/Music` |
| 데스크톱 앱이 Core일 때 | 사용자의 음악 폴더(`~/Music`, 언어에 맞춘 음악 폴더, macOS는 `/Volumes` 아래) + 그 컴퓨터에서 직접 더한 폴더 |

- 기준 폴더 **자체**(`/nas`, `/srv`, `/Volumes` 같은 큰 묶음)는 음악 폴더로 고를 수 없다. 그 아래 폴더를 고른다. `~/Music`처럼 그 자체가 음악 폴더인 곳은 고를 수 있다.
- 앱의 폴더 고르기는 기준 폴더가 여럿이면 이름 없는 맨 위에서 시작한다. 이미 음악 폴더이거나 겹치는 폴더는 흐리게 보인다.
- 셸(CLI)에서는 기준 폴더 밖도 더할 수 있다(§8). 데스크톱 앱 호스트에서는 그렇게 더한 폴더가 앱에서도 기준 폴더로 보인다. 단 그 경로가 나중에 심볼릭 링크로 바뀌면 기준 폴더에서 빠진다.
- `/`와 Core 설정 폴더는 기준 폴더가 되지 않는다. 기준 폴더 아래에 설정 폴더가 있으면(NAS 볼륨에 Core 데이터를 둔 경우) 그 폴더만 보이지 않는다.

### 설정

| 키 | 값 | 헤드리스 기본 | 앱 호스트 기본 | 재시작 |
|---|---|---|---|---|
| `name` | 1–63바이트(한글 21자), 보이지 않는 문자 없음 | `FIDENNE Core` | `FIDENNE Core` | 아니오 |
| `bind_mode` | `lan_and_tailscale` · `lan_only` | `lan_and_tailscale` | `lan_and_tailscale` | 아니오 |
| `discovery` | 켬/끔 | 켬 | 끔(보내기를 켜면 켬) | 아니오 |
| `status_page` | 켬/끔 | 켬 | 끔 | 아니오 |
| `max_streams` | 1–16 | 4 | 2 | 아니오 |
| `max_transcodes` | 1–8 | 2 | 1 | 아니오 |
| `rescan_interval_min` | 0(끔) 또는 5–10080 | 360 | 360 | 아니오 |
| `art_cache_mb` | 16–4096 | 512 | 512 | 아니오 |

- 환경 변수로 정한 값은 앱에 "잠김"으로 보이고 바꿀 수 없다(`locked`, 어느 변수인지는 `env`). 앱으로 관리하려면 그 환경 변수를 지운다. `FIDENNE_MUSIC_ROOTS`가 있으면 폴더 관리 전체가 잠긴다.
- 모든 설정은 재시작 없이 바로 적용된다. 한 번에 여러 키를 바꾸면 전부 적용되거나 하나도 적용되지 않는다. 설정 폴더 디스크가 가득해 쓰지 못하면 `busy`이고 아무것도 바뀌지 않는다.
- Tailscale로 붙어 있는 기기에서 `lan_only`로 바꾸면 자기 연결이 끊기므로 거절된다(`self_lockout`). 같은 LAN에서 바꾼다.
- 설정은 설정 폴더의 `settings.json`(권한 0600)에 원자적으로 쓴다.

## 6. LAN 상태 페이지

브라우저로 `http://<Core의 LAN 주소>:19420/`를 열면 이름·버전·상태(셋업 중·준비됨·스캔 중·문제)·곡 수·폴더 수·가동 시간이 보인다. 모니터링 도구(Uptime Kuma 등)는 `/status.json`을 쓴다.

- 읽기 전용이다. 경로·폴더 이름·기기 이름·곡 제목·IP·코드는 보이지 않는다.
- 헤드리스 기본 켬, 데스크톱 앱 호스트 기본 끔. 설정 `status_page`로 끈다. 끄면 그 포트는 앱 연결(TLS)에만 답한다.

## 7. 발견 (DNS-SD)

Core는 LAN에 `_fidenne-core._tcp`로 자신을 알린다. 광고에는 형식 판, Core ID 앞 16글자, 클레임 여부, 호스트 종류만 들어간다(호스트 이름·사용자 이름 없음). 앱은 연결한 뒤 전체 Core ID로 확인한다. 설정 `discovery`로 끈다.

## 8. 셸이 있는 사람: CLI와 관리 소켓

관리 소켓 `$FIDENNE_CONFIG_DIR/run/admin.sock`(0600)은 네트워크에서 닿지 않는다. 같은 사용자 계정(과 root)의 프로그램은 닿는다: 그 프로그램이 더한 폴더는 데스크톱 앱 호스트에서 관리 기기의 기준 폴더도 된다. v1 명령(`status`, `pair.open`, `pair.status`, `devices.list`, `devices.revoke`, `rescan`, `diag.export`)에 v1.1에서 아래가 더해진다. 한 줄 JSON 요청, 한 줄 응답 `{"ok":true,...}` 또는 `{"ok":false,"error":"<코드>"}`.

소켓의 `error` 값은 PROTOCOL.md §8.3의 거절 코드에 소켓 전용 이름이 더해진 것이다. v1부터 있는 소켓 전용 이름: `serve_disabled`(서비스 꺼짐), `already_revoked`(이미 해제된 기기), `export_failed`(진단 묶음 쓰기 실패). v1.1은 소켓 전용 이름을 더 만들지 않고 §8.3 이름(`forbidden`·`exists`·`overlaps`·`unreadable`·`limit`·`locked`·`not_found`·`bad_request`·`unknown_command`·`pairing_locked`·`unsupported`)을 쓴다. `status`에는 지금 열려 있는 리스너 주소를 중복 없이 `addresses` 배열(문자열)로 더한다.

| CLI | 소켓 명령 | 인자 | 비고 |
|---|---|---|---|
| `fidenne-core folders list` | `folders.list` | — | 소켓은 셸 사용자용이라 전체 경로를 보여 준다 |
| `fidenne-core folders add <경로>` | `folders.add` | `path` | 감지 기준 폴더 밖도 된다(셸 = 관리자). `exists`·`overlaps`·`unreadable`·`limit`·`locked`, 이름이 UTF-8이 아니거나 제어 문자가 있으면 `unsupported` |
| `fidenne-core folders remove <root_id>` | `folders.remove` | `root_id` | |
| `fidenne-core settings get [키...]` | `settings.get` | `keys?` | |
| `fidenne-core settings set 키=값 ...` | `settings.set` | `values` | 네트워크 쪽과 같은 범위·잠금 규칙(`self_lockout`은 없음) |
| `fidenne-core devices list` | `devices.list` | — | v1.1에서 `name`·`platform`·`role` 열과 `playing`(재생 중인 곡의 `{title, artist, path}` 또는 `null`)이 붙는다. `playing`은 소켓에만 있고 네트워크 `admin.devices.list`에는 없다 |
| — (관리 소켓만) | `devices.rename` | `device_id`, `name` | 네트워크 `admin.devices.rename`과 같은 이름 규칙·`not_found`·`busy` |
| `fidenne-core devices revoke <device_id>` | `devices.revoke` | `device_id` | v1과 같음. owner는 `forbidden`(먼저 넘기거나 `claim`으로 복구) |
| `fidenne-core devices role <device_id> <역할>` | `devices.set_role` | `device_id`, `role` | `owner`를 주면 넘기기(이전 owner는 admin). owner를 `admin`·`listener`로 바꾸려 하면 `forbidden` — owner는 언제나 하나 |
| `fidenne-core claim` | `claim.open` | — | 클레임 창을 30분 다시 연다(§3 복구와 같음). 기기 추가 창과 동시에 열려도 코드·잠금이 따로다 |

## 9. 업데이트와 백업

- 앱이 자기 릴리스의 최신 Core 버전과 `core.info.version`을 비교해 "새 Core가 있습니다"와 그 설치 방식의 업데이트 방법을 보여 준다. Core는 스스로 업데이트하지 않는다(컨테이너 안에서 하려면 Docker 소켓 = NAS 루트 권한이 필요하다).
- 설정 폴더 하나에 모든 것(신원, 기기, 설정, 라이브러리 DB, 커버 캐시)이 있다. NAS의 백업 도구(Hyper Backup·HBS·appdata 백업)에 넣는다.
- Core는 매일 `library.db`, `auth.db`, `settings.json` 스냅샷을 `backups/`에 둔다(`auth.db`·`settings.json` 7개, `library.db` 3개까지). 앱의 백업 화면(`admin.backup.status`)에 마지막 시각이 보인다. 경고 `backup_stale`은 `library.db`의 백업만 보고 정한다.
- **시작할 때 `library.db`를 열지 못하면** Core는 아무 파일도 바꾸지 않고 이유를 한 줄로 알리고 끝난다(종료 코드 3): 디스크가 가득 참, 다른 프로그램이 사용 중, 권한 없음, 읽기 오류, 더 새 버전의 파일, 업데이트 전 백업 실패. 원인을 없애고 다시 시작하면 된다. `auth.db`는 같은 경우 종료 코드 2, `settings.json`을 읽을 수 없으면 3이다.
- **SQLite가 손상이라고 한 `library.db`만** `library.db.broken-<UTC 시각>`으로 옮긴다(`-wal`·`-shm`도 함께). 먼저 옮긴 것을 덮어쓰지 않는다. 그 자리에는 가장 최근의 정상 백업(재생목록이 있는 것 먼저)이 들어가고, 백업이 없으면 빈 라이브러리로 시작해 음악을 다시 스캔한다. 음악과 곡 ID는 그대로지만 백업 뒤에 바뀐 재생목록은 빠진다. `fidenne-core status`와 앱의 경고(`library_put_aside`)가 이것을 알리고, 옮긴 파일을 지우면 알림도 사라진다. 지우기 전에는 그 파일에서 재생목록을 되찾을 수 있을지 모른다.
- **`library.db`가 없는데 백업이 있으면** 빈 라이브러리로 시작하고(지우는 것이 처음부터 다시 하는 방법이다) 그때 있던 백업은 계속 남긴다. 새 백업이 밀어내지 않는다. `fidenne-core status`와 앱의 경고(`library_was_missing`)가 알린다. 되돌리려면 Core를 멈추고 그 백업을 `library.db`로 복사한다(`library.db-wal`·`-shm`이 있으면 지운다). 필요 없으면 그 백업 파일을 지운다. 어느 쪽이든 경고가 사라진다.
- **실행 중에 `library.db`가 손상되면** 경고 `library_damaged`가 뜨고(`fidenne-core status`에도), 재생목록 변경과 새 목록은 `busy`로 거절된다. 다음 시작 때 이 파일은 옆으로 치워지고 마지막 백업이 들어가므로, 저장했다고 답하면 거짓이 되기 때문이다. Core는 재생목록이 바뀐 뒤(10분에 한 번까지)와 읽기 오류를 만났을 때 파일을 검사한다. 손상된 순간부터 그 검사까지 사이의 변경은 저장됐다고 답했어도 다시 시작하면 빠질 수 있다. 할 일: 디스크를 확인하고, `library.db`와 `library.db-wal`을 다른 곳에 복사해 둔 다음 Core를 다시 시작한다.
- **재생목록 변경의 `ok`는 디스크에 쓰인 뒤에 온다**(전원이 나가도 남는다). 스캔 결과는 기다리지 않는다. 전원이 나가면 마지막 몇십 초의 스캔은 다시 한다.
- **실행 중에 저장하지 못하면**(디스크 가득, 읽기 오류) 재생목록 변경은 `busy`로 거절되고 목록은 바꾸기 전 그대로다. 폴더 빼기도 `busy`이고 폴더는 그대로 있다. 그때 돌던 스캔은 판단 없이 끝나고(로그 `scan_interrupted`, `db_error`) 어떤 곡도 사라진 것으로 표시하지 않는다. 오류로 끝난 스캔은 주기 스캔을 꺼 두어도 1분 뒤에 다시 하고, 또 실패하면 4분, 16분, 64분, 256분, 그다음은 17시간마다 한다. 음악 폴더 안의 어느 폴더를 읽지 못했을 때도 그 안의 곡은 그대로 두고 같은 간격으로 다시 본다(권한이 없는 폴더는 다음 스캔 때). 백업은 만든 뒤 검사해서 정상일 때만 남기고 옛 백업을 정리한다. 디스크 읽기 오류(I/O 오류)가 나면 그 음악 폴더 전체가 오프라인이 되고 곡은 그대로 남는다. Core는 30초마다 오류가 난 자리를 다시 물어보고, 답하면 바로 스캔해서 되돌린다(같은 오류가 되풀이되면 15분에 한 번까지).
- `library.db`의 백업은 재생목록이 있는 것 3개와 없는 것 3개까지 따로 둔다. 비었거나 새로 만든 라이브러리의 백업이 재생목록이 있는 백업을 밀어내지 않는다. `auth.db`도 같다(페어링한 기기가 있는 것 7개, 없는 것 7개).
- 읽을 수 없는 내용의 `settings.json`은 `settings.json.bad`로 옮기고, 이전 `.bad`는 시각을 붙여 남긴다.
- 옛 Core는 새 DB 형식을 거절한다. 되돌릴 때는 `backups/`의 스냅샷으로 복원한다(경고 `library_db_too_new`).
