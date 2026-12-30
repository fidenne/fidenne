# 장기 실행 시험 (AC-08)

AC-08은 7일 동안 돌려 메모리(RSS)가 5% 넘게 늘지 않고, 열린 파일 수가 일정하게 유지되는지 보는 시험입니다. 여기에는 두 가지 도구가 있습니다.

| 도구 | 하는 일 | 어디서 |
|---|---|---|
| `soak.sh` | Core를 직접 띄우고 실제와 비슷한 부하를 계속 줍니다 | 개발용 Linux (root 필요) |
| `watch.sh` | 이미 돌고 있는 Core를 **관찰만** 합니다. 부하를 주지 않습니다 | 실제 NAS, systemd 서버 |

두 도구 모두 `samples.csv`와 `events.log`를 같은 형식으로 남기고, `analyze.py`가 이를 읽어 판정합니다.

## soak.sh: 부하를 주며 돌리기

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
sudo tests/soak/soak.sh build --duration-sec 7200 --work /tmp/soak
```

필요한 것: root(시험용 주소를 `lo`에 붙임), ffmpeg, python3, iproute2.

돌아가는 동안 하는 일:
- 클라이언트 2개가 번갈아 스트리밍: 원본(바이트 검사), Opus 256·128, 탐색
- 탐색·검색·곡 정보·앨범 아트 호출
- 플레이리스트에 곡을 넣었다 빼기
- 파일을 더하고 바꾸고 지우면서 증분 재스캔
- 새 기기 페어링 후 가장 오래된 기기 해제(인증 정보 교체)

옵션: `--sample-sec`(기본 10), `--rescan-sec`(120), `--turnover-sec`(600).

## watch.sh: 실제 NAS에서 7일 관찰

평소처럼 음악을 들으면서 7일 동안 기록만 합니다. NAS에 python이 없어도 됩니다.

```sh
# Docker(Synology, QNAP, Unraid)
sudo sh watch.sh --docker fidenne-core --config /volume1/docker/fidenne-core/config \
                 --work /volume1/docker/fidenne-soak --days 7
# systemd
sudo sh watch.sh --systemd --config /var/lib/fidenne-core --work /var/tmp/fidenne-soak --days 7
```

SSH를 끊어도 계속 돌게 하려면 `nohup ... &`로 실행하세요. 일찍 끝내려면 `touch <work>/stop`. 끝나면 python3가 있는 컴퓨터로 work 폴더를 옮겨 판정합니다.

```sh
python3 tests/soak/analyze.py <work 폴더>
```

실제 사용은 부하가 들쭉날쭉해서 처음 며칠과 마지막 며칠의 사용량이 크게 다르면 RSS 비교가 흔들릴 수 있습니다. 판정이 FAIL이면 `samples.csv`의 RSS가 계속 오르는지, 사용량에 따라 오르내리는지 그래프로 확인하세요.

## 판정 기준 (analyze.py)

| 항목 | 기준 |
|---|---|
| rss_slope | 처음 15%를 뺀 뒤 RSS의 Theil–Sen 기울기가 하루 0.25 MiB 미만 (6시간 이상 실행에서만 판정, 더 짧으면 참고용) |
| rss_growth | 처음 15%를 뺀 뒤, 마지막 20% 구간 RSS 중앙값이 처음 20% 구간보다 5% 미만 증가 |
| fd_converge | 마지막 구간 최대 열린 파일 수 ≤ 처음 구간 최대 + 4 |
| threads | 마지막 구간 최대 스레드 수 ≤ 처음 구간 최대 + 2 |
| restarts | 데몬 프로세스가 한 번도 바뀌거나 사라지지 않음 |
| failures | 실패한 바이트 검사·스트림·호출이 0 |
| rss_budget | 최대 RSS ≤ 150 MiB (참고용, 판정에는 넣지 않음) |

`analyze.py <work> --json out.json`은 같은 숫자를 `tests/perf/gate.py`가 읽는 형식으로 씁니다(`tests/perf/README.md`).

실행한 시험의 결과는 위 명령으로 생성한 `out.json`에서 확인하세요.
