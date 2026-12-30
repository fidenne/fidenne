# 릴리스: 재현 가능한 빌드 · 체크섬 · SBOM · 서명

FR-SEC-06(재현 가능한 빌드, Cosign 서명, SBOM 공개)과 AC-11의 "Cosign 서명 및 재현 가능 빌드 일치"를 위한 도구입니다. NAS 사용자가 받은 바이너리가 공개 소스에서 나온 것임을 스스로 확인할 수 있게 하는 것이 목적입니다.

모두 사람이 직접 실행하는 스크립트입니다. 자동으로 도는 워크플로는 아직 넣지 않았습니다(GitHub Actions 사용 시간 문제로 보류).

| 파일 | 하는 일 |
|---|---|
| `tools/release/repro-build.sh` | 커밋 하나를 서로 다른 두 폴더에서 두 번 빌드해 바이너리가 바이트 단위로 같은지 확인하고, 배포용 tar.gz · `SHA256SUMS` · SBOM · `BUILDINFO`를 만듦 |
| `tools/release/sbom.py` | SPDX 2.3 SBOM. 동봉 구성요소는 `components.json`, 시스템 라이브러리는 `ldd` + `dpkg`로 찾음 |
| `tools/release/components.json` | 동봉 구성요소 목록과 시스템 패키지 라이선스 표. `THIRD_PARTY_NOTICES.md`와 함께 고침 |
| `tools/release/sign.sh` | `SHA256SUMS`(또는 이미지 다이제스트)에 Cosign / Ed25519 서명 |
| `tools/release/verify.sh` | 사용자용: 체크섬 → 서명 → (선택) 직접 다시 빌드해 해시 비교 |

## 1. 빌드

Ubuntu 24.04에서, 깨끗한 체크아웃의 태그를 빌드합니다. 작업 폴더의 수정 사항은 들어가지 않습니다(`git archive`로 커밋 내용만 꺼내 빌드).

```bash
tools/release/repro-build.sh --ref v0.1.0 --out dist
```

재현성을 위해 하는 일:

- `SOURCE_DATE_EPOCH` = 커밋 시각. tar 안의 모든 시각도 이 값.
- `-ffile-prefix-map`으로 빌드 경로를 `/usr/src/fidenne-core`로 바꿈. 끝나면 바이너리에 실제 빌드 경로가 남지 않았는지 검사.
- 정적 라이브러리는 결정적 모드(`ar D`, `ranlib -D`), 링커 빌드 ID는 내용 해시(`--build-id=sha1`).
- tar는 이름순 정렬, 소유자 0/0, `gzip -n`.
- `TZ=UTC`, `LC_ALL=C`, `umask 022`.

두 빌드의 해시가 다르면 실패하고 작업 폴더를 남깁니다(`diffoscope`로 비교).

결과물(`dist/`):

| 파일 | 내용 |
|---|---|
| `fidenne-core-<버전>-linux-<arch>.tar.gz` | `bin/`(데몬, 스캔 워커, CLI), `share/doc/`(라이선스·고지), `share/systemd/`(있으면) |
| `fidenne-core-<버전>.spdx.json` | SBOM |
| `BUILDINFO` | 커밋, `SOURCE_DATE_EPOCH`, 컴파일러·링커·CMake 버전, 바이너리 해시, 런타임·빌드 패키지 버전 |
| `SHA256SUMS` | 위 세 파일의 SHA-256 |

시스템 라이브러리(OpenSSL, SQLite, libFLAC, libopus 등)는 tar에 넣지 않고 배포판 패키지를 씁니다. SBOM에는 `DYNAMIC_LINK` 관계로, 동봉 소스는 `STATIC_LINK` 관계로 적힙니다. 다른 사람이 같은 결과를 내려면 `BUILDINFO`의 패키지 버전이 같아야 합니다.

### arm64 압축 파일 검증

**2026-12-15 · NOT_RUN** — 사용 가능한 Ubuntu 24.04.5 환경은 x86_64라서 arm64 빌드와 압축 파일 검증을 실행하지 못했습니다.

arm64 Ubuntu 24.04 실기에서 배포할 커밋을 체크아웃하고 저장소 루트에서 다음 명령을 Bash로 실행합니다. 빌드 스크립트는 두 빌드의 바이너리를 비교합니다. 이어서 배포 파일의 체크섬을 확인하고, 압축을 푼 실행 파일 세 개가 모두 AArch64이며 `BUILDINFO`의 해시와 일치하는지 검사합니다.

```bash
set -euo pipefail
export LC_ALL=C
. /etc/os-release
[[ $ID == ubuntu && $VERSION_ID == 24.04 ]]
[[ $(uname -m) == aarch64 && $(dpkg --print-architecture) == arm64 ]]
ref=$(git rev-parse HEAD)
out=$(mktemp -d "$PWD/dist-arm64.XXXXXXXX")
echo "$out"
(
  date -u
  echo "$PRETTY_NAME $(uname -m) $ref"
  tools/release/repro-build.sh --ref "$ref" --out "$out"
  cd "$out"
  sha256sum --check --strict SHA256SUMS
  grep -Fx "commit=$ref" BUILDINFO
  grep -Fx 'arch=arm64' BUILDINFO
  name=fidenne-core-$(sed -n 's/^version=//p' BUILDINFO)-linux-arm64
  tar -xzf "$name.tar.gz"
  for bin in fidenne-cored fidenne-scan-worker fidenne-core; do
    file="$name/bin/$bin"
    test -x "$file"
    readelf -h "$file" | grep -E 'Machine:[[:space:]]+AArch64'
    hash=$(sha256sum "$file")
    grep -Fx "sha256 $bin ${hash%% *}" BUILDINFO
  done
  echo 'PASS arm64'
) 2>&1 | tee "$out/verify.log"
```

명령이 종료 코드 0으로 끝나고 로그 마지막 줄이 `PASS arm64`이면 통과입니다. 출력된 폴더에서 tar.gz, SBOM, `BUILDINFO`, `SHA256SUMS`와 `verify.log`를 함께 보관합니다. 로그는 검증 기록으로만 쓰며 서명 대상에는 포함되지 않습니다.

## 2. 서명

`SHA256SUMS` 하나에 서명하면 그 안에 해시가 적힌 tar.gz · SBOM · BUILDINFO가 모두 묶입니다.

방법은 둘 중 하나를 고르면 됩니다.

- **키 없는(keyless) 서명 — 권장.** `sign.sh --dist dist --keyless`. 브라우저로 GitHub 또는 Google 계정에 로그인하면 Sigstore가 10분짜리 인증서를 내주고, 서명 기록이 공개 투명성 로그(Rekor)에 남습니다. 보관할 비밀 키가 없습니다. 대신 서명한 계정(이메일)이 공개 기록에 남습니다.
- **키 쌍 서명.** `cosign generate-key-pair`로 만든 키로 `sign.sh --dist dist --key cosign.key`. 공개 키(`cosign.pub`)를 저장소에 올려 두고, 비밀 키는 저장소 밖(가능하면 하드웨어 토큰)에 둡니다.

Docker 이미지는 레지스트리에 올린 뒤 태그가 아니라 다이제스트로 서명합니다.

```bash
tools/release/sign.sh --image ghcr.io/<계정>/fidenne-core@sha256:<다이제스트> --keyless
```

## 3. 사용자 쪽 확인

```bash
# 키 쌍으로 서명한 경우
tools/release/verify.sh --dist ./download --key cosign.pub
# 키 없는 서명인 경우
tools/release/verify.sh --dist ./download --identity <서명한 이메일> --issuer https://github.com/login/oauth
# 직접 다시 빌드해서 비교까지
tools/release/verify.sh --dist ./download --key cosign.pub --rebuild ~/src/fidenne-core
```

## 4. Docker 이미지 독립 빌드와 SBOM 확인

아래는 linux/amd64용 검증 절차입니다. 저장소 루트에서 Bash, Docker Buildx(BuildKit 0.13 이상), jq, Syft를 사용합니다. HEAD의 추적 파일만 내보내고 임시 Dockerfile에서 빌드·실행 단계 모두 Ubuntu 24.04 이미지와 서명된 apt 저장소를 고정합니다. 릴리스마다 보안 업데이트를 반영해 두 고정값을 함께 검토하세요.

```bash
set -euo pipefail
rev=$(git rev-parse HEAD)
epoch=$(git show -s --format=%ct "$rev")
base=ubuntu@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391
snap=20261214T000000Z
out=$(mktemp -d)
echo "$out"
mkdir "$out/context"
git archive "$rev" | tar -x -C "$out/context"
cd "$out"
sed "s|^RUN apt-get update |RUN rm -f /etc/apt/sources.list.d/ubuntu.sources \&\& for suite in noble noble-updates noble-security; do echo deb '[signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg]' http://snapshot.ubuntu.com/ubuntu/$snap/ \$suite main universe; done > /etc/apt/sources.list \&\& apt-get update |" context/docker/Dockerfile > Dockerfile.locked
test "$(grep -c "snapshot.ubuntu.com/ubuntu/$snap/" Dockerfile.locked)" = 2
printf '%s\n' "$rev" "$epoch" "$base" "$snap" > inputs.txt
docker buildx version >> inputs.txt
syft version >> inputs.txt
for run in a b; do
  (
    builder=$(docker buildx create --driver docker-container)
    trap 'docker buildx rm "$builder"' EXIT
    docker buildx inspect --bootstrap "$builder" >> inputs.txt
    docker buildx build --builder "$builder" --no-cache --platform linux/amd64 \
      --build-arg BASE_IMAGE="$base" --build-arg SOURCE_DATE_EPOCH="$epoch" \
      --provenance=false --sbom=false -f Dockerfile.locked \
      --metadata-file "$run.json" --output "type=oci,dest=$run.tar,rewrite-timestamp=true" context
  )
  jq -er '."containerimage.digest" | select(test("^sha256:[0-9a-f]{64}$"))' "$run.json" > "$run.digest"
done
cmp a.digest b.digest
syft scan oci-archive:a.tar -o spdx-json=image.spdx.json
jq -e '.spdxVersion == "SPDX-2.3" and
  any(.packages[]; .name == "libsqlite3-0" and (.versionInfo | length > 0)) and
  all(.packages[]; .name != "build-essential")' image.spdx.json
sha256sum a.tar image.spdx.json > image.sha256
```

첫 줄에 출력한 임시 폴더에서 결과를 확인합니다. 두 빌더의 BuildKit 버전이 같은지 inputs.txt에서 확인하고 a.digest와 b.digest가 다르면 재현 실패로 기록합니다. 이때 두 JSON의 containerimage.config.digest와 OCI 레이어별 해시를 비교하고 apt 로그와 패키지 설치 시각도 확인하세요. 타임스탬프 보정은 파일 내용 속 시각까지 바꾸지는 않습니다.

SBOM은 첫 번째 최종 이미지에서 별도로 생성합니다. jq 검사는 런타임 라이브러리 버전과 빌드 전용 패키지 유입 여부를 표본으로 확인합니다. 직접 복사한 실행 파일과 정적 의존성은 누락될 수 있으므로 구성요소 목록과 대조하세요. 배포 전에 레지스트리의 이미지 다이제스트와 a.digest가 같은지 확인하고 inputs.txt, Dockerfile.locked, 두 digest 파일, image.spdx.json과 image.sha256을 보관합니다.

## 시험한 것 (2026-12-12, Ubuntu 24.04 amd64)

- `repro-build.sh`를 서로 다른 경로·병렬도(`-j2`, `-j1`)로 두 번 실행 → 세 바이너리와 tar.gz · SBOM · BUILDINFO까지 `SHA256SUMS`가 완전히 같음.
- 쓰고 버린 임시 키로 `sign.sh --key … --no-tlog` → `verify.sh --key … --offline` 통과 (cosign v2, 공개 로그에는 아무것도 올리지 않음).
- 실패해야 하는 경우도 확인: 받은 파일 하나를 바꾸면 체크섬 단계에서, `SHA256SUMS`에 줄을 더하면 서명 단계에서, 다른 키의 공개키로 확인하면 서명 단계에서 실패.
- `verify.sh --rebuild`로 BUILDINFO의 커밋을 다시 빌드 → 세 바이너리 해시가 릴리스와 같음.
- 키 없는 서명(`--keyless`)은 브라우저 로그인과 공개 로그가 필요해 여기서는 돌려보지 않았습니다.

## 아직 남은 것

- **Docker 실측.** 위 절차로 두 다이제스트와 이미지 SBOM을 확인하고 결과를 기록해야 합니다. 일반 빌드의 기본값은 아직 고정되지 않았습니다.
- **arm64 tar.gz.** 같은 스크립트를 arm64 Ubuntu 24.04(또는 arm64 컨테이너)에서 돌리면 됩니다.
- **자동화.** 태그를 달면 빌드·서명하는 워크플로는 GitHub Actions 사용 시간 문제로 보류했습니다.
- **실제 서명.** 어떤 방식(키 없는 서명 / 키 쌍)으로 누가 서명할지는 공개 전에 정해야 합니다. 키 없는 서명은 서명 계정이 공개 로그에 남습니다.

## 릴리스 전 게이트: 제로 환경 E2E

Core를 내보내기 전에 `tests/e2e/zero_env_e2e.sh`를 한 번 통과시킵니다.

```bash
tests/e2e/zero_env_e2e.sh <build-dir>                    # amd64 (이 저장소의 기준 빌드)
tests/e2e/zero_env_e2e.sh <build-dir> --image <tag>      # arm64 Mac 등 다른 아키텍처의 컨테이너 이미지
```

스크립트는 빈 설정 폴더와 `/nas/music`만 있는 진짜 제로 환경(Core 설정 환경 변수 없음)에서 클레임·발견·폴더 자동 추가·스캔·원본/Opus 재생·승인+SAS·거부/속도 제한·해제·재시작 유지·복구·진단 묶음·종료와 적대적 재전송/티켓 오용/마운트 해제까지 21단계를 확인합니다. `--image` 없이 돌리면 root(또는 `CAP_NET_ADMIN`)와 `ip netns`, `unshare`가 필요하고, 컨테이너 이미지로 돌리면 Docker가 필요합니다. CI(GitHub Actions)는 소유자 결정으로 아직 보류 중이므로, 릴리스마다 이 스크립트를 사람이 직접 돌려 결과를 남깁니다.

## 공개 레지스트리

C-13 번들을 공개 레지스트리에 올리는 단계입니다. `--execute` 없이 실행하면 드라이런으로 로컬 검사를 하고 실행할 명령만 출력하며, 레지스트리에 로그인하거나 푸시하지 않습니다.

사전 조건:

- 이미지 내용의 라이선스를 점검합니다(`docs/SECURITY.md` 참조).
- 양 아키텍처(amd64·arm64)의 C-15 `tests/e2e/zero_env_e2e.sh`를 통과합니다.
- 소유자 승인.

실행:

```bash
tools/release/push-image.sh --bundle <dir> --image ghcr.io/<owner>/fidenne-core [--execute] [--latest]
```

`--execute`는 서명·체크섬 검증, 양 아키텍처 아카이브와 `BUILDINFO`의 다이제스트·`emulated` 검사, 로그인 상태와 기존 태그 다이제스트 검사 후 amd64·arm64 이미지를 푸시하고, 마지막에 `<버전>`과 `<major>.<minor>` 매니페스트 리스트를 만듭니다. `--latest`를 준 경우에만 `latest`를 올립니다. 마지막 줄에는 최종 매니페스트 리스트 다이제스트가 출력됩니다.

롤백은 `<major>.<minor>` 태그를 직전 버전으로 옮기는 것으로 합니다. 다이제스트는 절대 삭제하지 않습니다.

다이제스트 서명은 선택 사항입니다(`tools/release/sign.sh --image ...`). Core 자체는 업데이트를 묻지 않고, 앱이 자체 릴리스 파일인 `core-compat.json`으로 비교합니다.
