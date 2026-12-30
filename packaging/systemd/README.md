# systemd로 실행하기 (Docker 없는 Linux)

Docker 대신 systemd 서비스로 돌릴 때 쓰는 파일입니다. Docker의 `restart: unless-stopped`와 같은 약속(FR-REL-03, AC-06)을 지킵니다. 어떤 이유로 꺼져도 2초 뒤 다시 뜨고, 상태는 `/var/lib/fidenne-core`에 남습니다.

| 파일 | 설명 |
|---|---|
| `fidenne-cored.service` | 서비스 정의. 전용 사용자 `fidenne`, 상태 폴더만 쓰기 가능, 나머지 파일시스템은 읽기 전용 |
| `fidenne-core.env` | 설정 예시. `/etc/fidenne-core/fidenne-core.env`로 복사됨 |
| `install.sh` | 빌드 폴더에서 바이너리·서비스·설정을 설치. 서비스를 켜지는 않음 |

## 설치

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
sudo packaging/systemd/install.sh build
sudoedit /etc/fidenne-core/fidenne-core.env      # FIDENNE_MUSIC_ROOTS 지정
sudo systemctl enable --now fidenne-cored
sudo -u fidenne FIDENNE_CONFIG_DIR=/var/lib/fidenne-core fidenne-core pair
```

`fidenne` 사용자가 음악 폴더를 읽을 수 있어야 합니다(예: 음악 폴더의 그룹에 `fidenne` 추가). 쓰기 권한은 필요 없고, 주지 않는 것이 맞습니다.

## 잠금 설정

서비스는 `CapabilityBoundingSet=`(권한 없음), `ProtectSystem=strict`, `ProtectHome=read-only`, `RestrictAddressFamilies=AF_UNIX AF_INET AF_INET6 AF_NETLINK`, `SystemCallFilter=@system-service`, `MemoryDenyWriteExecute=yes` 등으로 묶여 있습니다. `systemd-analyze security` 노출 점수는 1.6(OK)입니다.

음악 폴더가 `/home` 아래에 있어도 읽기는 됩니다. `/mnt`, `/srv`, `/media`는 `ProtectSystem=strict`에서 읽기 전용으로 보입니다.

## 확인된 것과 아직 아닌 것

- `systemd-analyze verify`, `systemd-analyze security` 통과.
- 강제 종료 후 재시작, 디스크 고갈, DB 손상 복구는 `tests/recovery/recovery_e2e.sh`가 같은 재시작 규칙(종료 후 N초 뒤 재실행)으로 시험합니다.
- 실제 systemd(PID 1) 아래에서 잠금 설정을 켠 채 끝까지 돌려 보는 시험은 아직 하지 않았습니다. 처음 설치할 때 `journalctl -u fidenne-cored`에서 `Operation not permitted`가 없는지 봐 주세요.
