<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->
# Windows용 스트리밍 확장 만들기

기존 스트리밍 탭에서 쓰던 ‘홈에서 재생목록 열기 → 곡 선택 → 재생 기기 확인 → 대기열에 추가’ 흐름을 예로 듭니다. 확장은 서비스의 공식 API 응답을 곡과 목록으로 변환합니다. Fidenne은 공통 홈, 검색창, 상세 화면과 플레이어를 그립니다. 소리는 서비스의 공식 앱이 냅니다.

먼저 가상 서비스에서 한 곡을 읽습니다. 이어서 [홈 구성](#홈에-일곱-목록-보이기), [재생](#선택한-곡부터-재생하기), [설치](#windows에-설치하고-소리-연결하기) 순으로 기능을 늘립니다. AI와 함께 작업할 때는 [한국어 요청문](PROMPTS.ko.md)을 사용합니다. 예제의 주소와 권한 이름은 모두 가상입니다. 특정 서비스의 현재 지원 범위나 제휴를 뜻하지 않습니다.

## 첫 곡을 오프라인에서 읽기

1. Node.js 24.2 이상을 준비합니다. SDK 사본에서 이 문서가 있는 폴더를 엽니다. PowerShell에서 `node --version`으로 버전을 확인합니다.
2. 아래 파일을 찾습니다. 시뮬레이터와 매니페스트 생성기는 Node 권한으로 코드를 실행합니다. 직접 검토한 코드에만 사용합니다. 다른 사람이 보낸 폴더는 신뢰하는 SDK에서 `node inspect.mjs ../received`로 목록과 해시만 읽습니다. 이 결과로 서명이나 안전성을 확인할 수는 없습니다.

```text
service-extension/
  template/
    extension.json       설치 시 표시할 권한과 요청 목록
    main.js              Fidenne 호출을 아래 함수로 전달하는 어댑터
    services/
      yours.js           직접 작성하는 파일
      a.js               브라우저 로그인과 원격 재생 예제
      b.js               기기 코드 예제 (오프라인 전용)
      c.js               키와 데스크톱 연결 예제 (오프라인 전용)
  host-sim/index.mjs     오프라인 검사
  host-sim/rules.json    검사 코드 설명
  fake-service/          가상 서비스 자료
  inspect.mjs            정적 검사
  update.mjs             어댑터 업데이트
```

3. `template/services/yours.js`의 라이선스 주석을 남기고 나머지를 아래 코드로 바꿉니다. [예제 A](template/services/a.js)의 저장한 곡 한 페이지를 읽는 부분을 줄였습니다. `id`가 비어 있으면 기본 예제 A가 선택됩니다.

```js
export default {
  id: "org.example.harbor", name: "Harbor",
  api: "https://pier.invalid", auth: "none",
  identity: "", appLinks: [], documents: {},
  capabilities: ["browse"],
  requests: [
    {for:["browse.children"], method:"GET",
     url:"/me/saved?limit=3&offset={any}"}
  ],
  samples: {
    "/me/saved": {
      offset:0, limit:3, total:1, revision:"r1",
      entries:[{media:{uri:"s1", name:"파도", artists:[{name:"항구"}],
                       record:"밤바다", length:180000}}]
    }
  },
  async browseRoot() {
    return [{id:"liked", role:"liked", kind:"folder", title:"좋아요"}]
  },
  async browseChildren(call, key, cursor) {
    if (key !== "liked") throw {code:"not_found"}
    const offset = Number(cursor ?? 0)
    const p = await call("/me/saved?limit=3&offset=" + offset)
    const items = p.entries.map(e => e.media).filter(Boolean).map(x => ({
      ref:x.uri, title:x.name, artist:x.artists.map(a => a.name).join(", "),
      album:x.record, durationMs:x.length, explicit:false
    }))
    const end = p.offset + p.limit
    return {items, revision:p.revision, next:end < p.total ? String(end) : null}
  }
}
```

4. 아래 명령을 차례로 실행합니다. 첫 명령이 `template/extension.json`을 다시 씁니다. 두 번째 명령에서 ID와 GET 주소를 확인합니다. 마지막 두 명령은 일반 검사와 지정한 항목의 결과를 보여 줍니다.

```powershell
node host-sim/index.mjs --manifest
node inspect.mjs template
node host-sim/index.mjs
node host-sim/index.mjs --require=browse.liked --json
```

5. 첫 `YOURS`에서 내 확장을 찾습니다. 이 예제의 목표는 `liked`를 열어 아래 한 곡을 반환하는 것입니다. 아래는 함수 반환값의 예시입니다. 시뮬레이터가 이 JSON을 그대로 출력하지는 않습니다. 예제에는 실제 API 근거 문서와 다른 기능이 없으므로 미확인 항목도 확인합니다.

```json
{
  "items": [
    {"ref":"s1","title":"파도","artist":"항구","album":"밤바다","durationMs":180000,"explicit":false}
  ],
  "revision":"r1",
  "next":null
}
```

## 실제 서비스의 로그인과 권한 정하기

1. 공식 개발자 문서에서 최신 변경 내역, 사용 약관, 개발 앱 등록 조건, 계정 등급, 지역, 호출 한도와 페이지 크기를 확인합니다. 기능마다 문서 주소, HTTP 메서드, 경로, 필요한 OAuth 권한과 응답 예를 기록합니다. [작성 규칙](ASK-AI.md)에 맞춰 `documents`에 근거를 넣습니다. 폐지된 주소와 비공개 API는 제외합니다.
2. Windows에 설치할 수 있는 인증 방식은 로그인 없음(`none`)과 브라우저 PKCE(`pkce`) 두 가지입니다. 공개 조회나 인증이 필요 없는 앱 연결은 `none`을 사용합니다. PKCE에는 `authorize`와 `token`을 지정합니다. [예제 B](template/services/b.js)의 기기 코드(`deviceCode`)와 [예제 C](template/services/c.js)의 사용자 입력 키(`key`)는 오프라인 시뮬레이터 전용입니다. 서비스가 이 방식이나 서버 비밀키를 필수로 요구하면 Windows에서 해당 로그인을 지원하지 않습니다.
3. PKCE의 경우 공식 개발자 페이지에서 데스크톱 공개 클라이언트를 등록합니다. Windows 기본 반환 주소는 `http://127.0.0.1:53684/callback`입니다. 실제 호스트에 표시되는 주소와 경로, 포트를 맞춥니다. 이 주소는 로그인 응답 수신용입니다. API 주소에는 HTTPS를 사용합니다.
4. 아래는 예제 A에서 가져온 설정을 담은 JSON입니다. 필요한 속성을 기존 `export default` 객체에 합칩니다. `account`를 기존 기능 목록에 추가합니다. 실제 서비스의 주소와 필요한 권한만 사용합니다.

```json
{
  "auth":"pkce",
  "api":"https://pier.invalid",
  "authorize":"https://login.invalid/authorize",
  "token":"https://login.invalid/token",
  "scopes":"library catalog player.read player.write queue"
}
```

5. 등록 페이지를 안내하려면 PKCE에서만 `registrationUrl`에 공식 등록 페이지의 HTTPS 주소를 넣습니다. 로그인 주소로 추측하지 않습니다. 포트, 쿼리, 프래그먼트 없이 512자 이내로 작성합니다. 선택 사항인 `registrationHint`에는 ‘개발자 설정에서 앱 만들기’처럼 짧은 안내를 넣습니다. URL이 있어야 하며 앞뒤 공백 없이 UTF-16 기준 1~80단위입니다. [허용 문자](README.md#adapt-one-file)를 확인합니다. 이 링크는 사용자가 직접 열며 네트워크 권한을 추가하지 않습니다.
6. PKCE를 사용하면 사용자가 설치 후 Fidenne 설정에 클라이언트 ID를 직접 입력하고 로그인을 시작합니다. 호스트가 인증과 갱신을 관리합니다. 확장은 계정 참조를 사용합니다. 암호, 키, 인증 코드, 토큰과 실제 계정 응답을 코드, 예시, 대화 또는 저장소에 넣지 않습니다.

### 요청 한 건이 허용되는 과정

사용자가 목록을 누르면 호스트가 `browse.children` 작업으로 `browseChildren`을 호출합니다. 함수가 `call`로 요청하면 호스트는 매니페스트의 작업, 메서드, 주소와 본문을 대조합니다. 예를 들어 다음 두 선언을 기존 `requests`에 추가합니다.

```json
[
  {"for":["browse.children"],"method":"GET","url":"/contents/{nodeId}?limit=3&offset={any}"},
  {"for":["queue.append"],"method":"POST","url":"/append","body":{"ref":"{trackRef}"}}
]
```

- 첫 요청에서 `nodeId`는 사용자가 연 행의 ID입니다. 읽기에서만 `{any}` 한 자리에 페이지 값 하나를 넣을 수 있습니다. 두 번째 요청에서 `trackRef`는 사용자가 선택한 곡입니다. 쓰기 본문을 임의 값으로 바꾸지 않습니다.
- `call`의 기본 메서드는 GET입니다. JSON 본문은 `JSON.stringify`로 보냅니다. 성공 응답에 본문이 없으면 `null`이므로 바로 속성을 읽지 않습니다. 인증 헤더와 쿠키를 직접 붙이지 않습니다.
- 서비스 객체의 `scopes`는 서비스가 발급하는 권한 목록입니다. 생성된 매니페스트의 최상위 `scopes`는 Fidenne에 요청하는 권한입니다. `network`에 주소가 있어도 개별 요청 선언이 필요합니다. 변경할 때마다 매니페스트를 다시 만들고 추가된 권한을 검토합니다.

## 홈에 일곱 목록 보이기

첫 예제의 `browseRoot`를 아래 함수로 바꿉니다. 함수만 바꾸면 아직 `liked` 외에는 열리지 않습니다. 다음 표의 각 경로에 맞춰 `browseChildren`, `requests`, `samples`를 함께 늘립니다. 예제 A에는 처음 세 가지 보관함만 들어 있습니다. 나머지 가상 경로는 매핑 방법을 설명하기 위해 추가했습니다.

```js
async function browseRoot() {
  return [
    ["playlists","playlists","내 재생목록"],
    ["albums","albums","내 앨범"],
    ["liked","liked","좋아요"],
    ["recent","recent","최근 들은 음악"],
    ["chart_s","top","자주 들은 곡 (4주)"],
    ["chart_a","top","자주 들은 아티스트 (4주)"],
    ["picks","recommended","추천 곡"]
  ].map(([id, role, title]) => ({id, role, title, kind:"folder"}))
}
```

위 함수를 객체 바깥에 두었다면 객체 안에는 기존 메서드 대신 `browseRoot,`를 넣습니다. 같은 이름의 메서드를 두 번 선언하지 않습니다.

| 루트 ID | 가상 GET 경로 | 하위 데이터 | 화면에서 확인할 내용 |
| --- | --- | --- | --- |
| playlists | /me/lists | playlist 행 | 내 재생목록에서 목록을 눌러 곡을 엽니다. |
| albums | /collection/records | album 행 | 앨범 표지를 눌러 수록곡을 엽니다. |
| liked | /me/saved | 곡 | 저장한 곡이 보입니다. |
| recent | /me/recent | 재생 기록의 곡 | 서비스가 돌려준 순서와 중복을 유지합니다. |
| chart_s | /me/top/songs | 곡만 | 곡 순위로 분류됩니다. |
| chart_a | /me/top/artists | artist 행만 | 아티스트 순위에서 앨범이나 곡으로 이동합니다. |
| picks | /me/picks | 곡 | 서비스가 추천을 제공할 때만 표시합니다. |

`id`는 다시 열 때 쓰는 값이고 `role`은 화면에서 쓰는 용도입니다. `title`을 번역해도 용도가 바뀌지 않습니다. 홈은 재생목록, 최근 기록, 순위, 앨범, 좋아요, 나머지 순으로 정렬합니다. 같은 ID를 두 번 쓰면 하나로 합쳐집니다. 두 순위에는 서로 다른 ID와 같은 `top`을 줍니다. 공통 홈은 하위 행의 종류로 곡과 아티스트를 구별합니다. 혼합 목록은 한 종류의 순위로 판별할 수 없습니다.

`playlists`, `albums`, `liked`, `recent`는 각각 해당 탭과 연결됩니다. `top`과 `recommended`는 홈에 표시합니다. Fidenne이 재생 확인 후 기억하는 이어 듣기와 최근 기록은 별도로 나타날 수 있습니다. 이 영역을 만들기 위해 가짜 서비스 기록을 반환하지 않습니다.

기간별 순위를 지원하면 **첫 목록부터** 제목에 종류와 실제 기간을 씁니다. 예를 들어 6개월 순위도 있다면 `chart_s_6m`과 `chart_a_6m`을 추가하고 각각 ‘자주 들은 곡 (6개월)’, ‘자주 들은 아티스트 (6개월)’로 표시합니다. 각 ID를 해당 기간의 요청과 예시 응답에 연결합니다. 화면은 ID에서 기간을 알아내지 않습니다. 기간을 모르면 임의로 붙이지 않습니다.

### 목록에서 상세 화면까지 연결하기

1. 루트 ID를 경로로 바꿀 때는 고정된 표를 사용합니다. 아래는 예제 A의 세 경로를 확장한 함수입니다. 각 목록과 상세 경로에 `?limit=3&offset={any}`를 붙여 GET을 선언합니다. 실제 서비스에 맞춰 페이지 크기와 매개변수를 함께 바꿉니다.

```js
const paths = new Map([
  ["playlists","/me/lists"], ["albums","/collection/records"],
  ["liked","/me/saved"], ["recent","/me/recent"],
  ["chart_s","/me/top/songs"], ["chart_a","/me/top/artists"],
  ["picks","/me/picks"]
])
function childrenPath(key, cursor) {
  const path = paths.get(key) ?? "/contents/" + encodeURIComponent(key)
  return path + "?limit=3&offset=" + Number(cursor ?? 0)
}
```

2. 아래 JSON은 재생목록과 앨범 목록에 각각 넣을 행의 예입니다. 곡에는 `ref`를 쓰고 열 수 있는 항목에는 `id`와 `kind`를 씁니다. 각 목록에 맞는 행만 반환합니다.

```json
[
  {"id":"pl_demo","kind":"playlist","title":"새벽","subtitle":"항구","revision":"p3"},
  {"id":"al_demo","kind":"album","title":"밤바다","subtitle":"항구","revision":"a2"}
]
```

3. `browseChildren(call,key,cursor)`에서 `await call(childrenPath(key,cursor))`로 페이지를 읽습니다. `pl_demo`를 누르면 첫 요청은 `/contents/pl_demo?limit=3&offset=0`입니다. 앨범은 `/contents/al_demo?limit=3&offset=0`입니다. 두 ID에서 공통 부분인 `demo`만 잘라 보내면 서로 다른 목록을 구분할 수 없고 요청도 거부됩니다. 서비스가 구분할 수 없는 ID를 준다면 추측해서 열지 않습니다.
4. 첫 예제의 곡 전용 변환을 [A의 item과 page](template/services/a.js)처럼 종류별로 나눕니다. 실제 API의 현행 항목과 이전 형식에서 곡 객체가 어디에 들어 있는지 확인합니다. 삭제된 항목은 건너뜁니다. 재생 제한이 명시된 곡에는 `playable:false`와 `reason:"unavailable"`을 넣습니다. 같은 곡이 여러 번 나오면 순서를 보존하고 서비스가 제공하는 출현별 키를 `occurrenceKey`에 넣습니다.
5. `next`에는 다음 페이지를 여는 문자열을 넣고 마지막에는 `null`을 넣습니다. 세 칸 중 한 칸이 삭제되어 두 곡만 표시해도 다음 오프셋은 3입니다. 서비스가 별도 커서를 주면 숫자로 바꾸지 않습니다. `revision`에는 서비스가 제공하는 목록 버전을 사용합니다.

### 검색에서 같은 곡 열기

`search`를 추가하고 [A의 search](template/services/a.js)를 복사합니다. 예제의 선언은 `{for:["search"],method:"GET",url:"/find?q={query}&limit=3&offsets={any}"}`입니다.

1. `search(call,query,kinds,cursor)`에서 검색어를 한 번 URL 인코딩합니다. 서비스가 곡을 `track`으로 부르면 요청에서 `song`을 그 이름으로 매핑합니다. 응답을 읽을 때도 서비스의 실제 그룹 이름을 사용합니다.
2. 곡, 앨범, 재생목록, 아티스트 결과를 상세 화면과 같은 변환 함수로 처리합니다. 곡 ‘파도’가 목록에서 `s1`이면 검색에서도 `ref:"s1"`을 반환합니다. 제목이나 검색 결과 번호는 ID로 쓸 수 없습니다.
3. 종류별로 이어 보기를 관리합니다. 곡 3개, 앨범 1개를 받고 앨범만 끝났다면 다음 커서에 곡 오프셋만 남깁니다. 예제 A의 경우 `JSON.stringify({song:3})`입니다. 다음 호출은 남은 종류만 조회합니다.
4. 검색 결과에서 곡을 직접 재생하고, 별도로 앨범을 열어 같은 곡을 선택합니다. 두 요청의 곡 참조가 같고 두 번째에만 앨범 문맥이 있는지 확인합니다.

### 표지 크기 선택하기

`artwork`를 선언합니다. 곡과 목록의 `artRef`에는 나중에 다시 찾을 이미지 참조를 넣습니다. 예제 A는 가상 이미지 후보 배열을 문자열로 저장합니다. 공개 이미지 호스트가 API와 다르면 `extraOrigins`에 정확한 HTTPS 원본을 추가합니다. 이 설정이 다른 API 호출이나 계정 인증을 허용하지는 않습니다.

```js
async function artworkGet(call, ref, size) {
  const choices = JSON.parse(ref)
  const images = choices.filter(i => Number.isFinite(i.width) && i.width > 0)
    .sort((a,b) => a.width - b.width)
  const selected = images.find(i => i.width >= size) ?? images.at(-1) ?? choices[0]
  if (!selected) throw {code:"not_found"}
  return {url:selected.url}
}
```

객체에 `artworkGet,`을 추가합니다. 후보는 허용된 공개 이미지 주소만 남깁니다. 이미지가 없으면 행에 `artRef`를 넣지 않습니다. 128픽셀을 요청할 때 폭이 64와 240이면 240을 선택합니다. 폭 정보가 전부 빠져도 첫 유효 후보를 씁니다. 실제 이미지가 내려오고 화면에 보이는지는 Windows에서 확인합니다.

## 선택한 곡부터 재생하기

`source`의 재생은 현재 플레이어를 다시 시작합니다. 목록에서 특정 곡을 시작하려면 `track.play`가 필요합니다. [예제 A](template/services/a.js)의 `trackPlay`와 네 가지 PUT 선언을 함께 살펴봅니다. 다음 표는 A가 가상 서비스에 보내는 본문입니다. A의 `a:`는 해당 서비스가 정한 고정 접두사이며 선언에도 들어갑니다.

| 사용자가 누른 위치 | 전달받은 값 | PUT /start 본문 |
| --- | --- | --- |
| 검색 단일 곡 | ref가 s1 | `{"tracks":["a:s1"]}` |
| 다음 곡이 지정된 목록 | ref가 s1, following이 ["s2"] | `{"tracks":["a:s1","a:s2"]}` |
| 앨범 | context가 al_demo | `{"context_uri":"a:al_demo","offset":{"uri":"a:s1"}}` |
| 재생목록의 두 번째 항목 | context가 pl_demo, position이 1 | `{"position":1,"context_uri":"a:pl_demo","offset":{"uri":"a:s1"}}` |

목록에 삭제된 행이 있으면 화면 순번과 원본 위치가 달라집니다. 예제 A는 페이지 시작 위치에 삭제 전 행 번호를 더해 곡의 `contextPosition`에 저장합니다. 원본 위치나 행 식별자를 확인할 수 없으면 위치를 생략합니다. 노드의 선택 항목 `count`와 곡의 `contextPosition`은 0 이상의 안전한 정수입니다. 위치가 있는 곡의 `occurrenceKey`는 영문자, 숫자, 밑줄, 하이픈을 조합한 1~128자입니다. 이 키는 같은 곡의 서로 다른 행을 구분하며 요청 선언에 새 변수를 허용하지 않습니다.

`trackPlay(call,ref,context,position,following,occurrenceKey)`에서 위치는 0부터 시작하며 문맥이 있을 때만 받습니다. `following`은 문맥 없이 최대 200개의 후속 곡 참조를 받습니다. 좋아요 같은 가상 폴더에 서비스의 재생 주소가 없으면 곡 참조를 사용합니다. 실제로 전달한 내용에 따라 성공 시 `{mode:"started",follows:"context"}`, `"yes"` 또는 `"no"`로 이어 재생 여부를 알립니다. 시작할 수 없으면 `{mode:"unavailable",reason:"unavailable"}`을 반환합니다. 요청 수락 후에도 현재 곡을 확인해야 합니다.

### 플레이어 상태와 기기 확인하기

- `state(call)`에 고정된 `source.listen` GET을 연결합니다. 활성 응답의 현재 곡도 같은 곡 변환 함수를 통과시킵니다. `positionMs`와 `durationMs`는 밀리초, `at`은 관측 시각인 `Date.now()`입니다. `available`, `playing`, `canSeek`, `canNext`, `canPrevious`는 실제 상태를 반영합니다. 재생 기기가 없을 때는 [A의 빈 상태](template/services/a.js)를 사용합니다.
- `control(call,action,positionMs)`에서 `play`, `pause`, `toggle`, `next`, `previous`, `seek`를 서비스 명령에 연결합니다. 각 `transport.*`에 개별 요청이 필요합니다. `source.yield`는 일시 정지로 전달되므로 A처럼 같은 요청의 `for`에 두 작업을 넣습니다.
- 셔플을 누르면 `setShuffle(call,value)`가 `shuffle.set`으로 불리며 값은 불리언입니다. 선택한 곡부터 섞어 재생하려면 `track.play`도 구현합니다.
- `devicesList`와 `devicesSelect`를 함께 구현합니다. 최대 100개 기기에 고유한 ID와 공백 및 대소문자 차이를 제외해도 서로 다른 이름을 줍니다. 현재 위치는 `thisComputer`, `elsewhere`, `unknown` 중 확인 가능한 값으로 둡니다. 활성 위치만 알고 `currentId`를 모르면 전환이 제한됩니다.

```json
{
  "items":[{"id":"desk","name":"작업실 PC"},{"id":"room","name":"거실"}],
  "current":"elsewhere",
  "currentId":"room"
}
```

위 예에서 사용자가 작업실 PC를 선택하면 `devices.select`의 본문은 `{"id":"desk"}`입니다. `{id}`로 선언하고 변경 후 목록을 다시 읽습니다. 서비스 기기 전환과 Windows에서 소리를 가져올 앱 지정은 각각 확인합니다.

### 대기열과 보관함 변경하기

1. `queueGet(call,limit)`에서 `queue.get` GET에 `{limit}`을 연결합니다. 허용 범위는 1~50입니다. 현재 곡을 제외한 다음 곡을 재생 순서대로 `items`에 넣습니다. 같은 곡이 두 번 있어도 유지합니다. `source`는 목록 출처, `complete`는 전체 목록 여부입니다. 같은 응답에서 현재 곡을 확인할 수 있으면 `currentRef`에 곡 참조를 넣고, 모르면 생략합니다. 더 최근 조회나 재생 위치 변경으로 무효가 된 응답은 버립니다. 빈 대기열에 버전이 없으면 `revision`을 만들지 않습니다.
2. `queueAppend(call,ref)`에서 앞의 POST 선언에 맞춰 `await call("/append",{method:"POST",body:JSON.stringify({ref})})`를 실행합니다. 응답의 성공 조건을 확인한 다음 대기열을 다시 읽어 끝에 들어갔는지 확인합니다. 전송 결과가 불확실할 때는 중복 추가를 피하도록 먼저 조회합니다.
3. `librarySave`와 `libraryRemove`에 각각 쓰기 요청을 지정합니다. 성공을 확인한 뒤 저장은 `{saved:true}`, 해제는 `{saved:false}`를 반환합니다. 좋아요 목록을 다시 열어 상태를 확인합니다.

## 기능별 권한 찾아보기

프로토콜 1, 생성기 기본 버전 1.0.0, 최소 앱 버전 0.2.0 기준입니다. 다음은 Windows 호스트가 협상하는 13개 기능과 생성기가 추가하는 권한입니다. [기능별 함수와 요청 예제](ABILITIES.md)를 함께 봅니다.

| capabilities 값 | 구현할 함수 또는 설정 | 매니페스트 권한 |
| --- | --- | --- |
| account | auth, OAuth 설정 | read, OAuth이면 settings |
| browse | browseRoot, browseChildren | read |
| search | search | read |
| artwork | artworkGet | artwork |
| source | state, control | read, playback |
| track.play | trackPlay | playback |
| shuffle | setShuffle | playback |
| queue | queueGet | read |
| queue.append | queueAppend | queue |
| devices.list | devicesList | read |
| devices.select | devicesSelect | device |
| library.save | librarySave | library |
| library.remove | libraryRemove | library |

검증된 앱 ID로 캡처를 선언하면 `capture`, `read`, `playback`이 추가됩니다. OAuth 설정은 `settings`를 추가합니다. 요청을 하나 더 허용하려면 기능과 선언을 모두 검토합니다.

프로토콜 예제에 있는 `queue.next`와 `queue.jump`는 queue, `repeat`는 playback, `resolve`는 read, `link.open`은 open, `storage.clear`는 storage 권한으로 생성됩니다. 이 여섯 기능은 이 Windows 호스트에서 협상되지 않습니다. 예제 A 전체를 복사하면 미지원 선언도 따라옵니다. 요구사항에 있는 미지원 항목은 결과에 남깁니다.

## 오프라인 검사 결과 읽기

`documents`에는 예를 들어 `"/songs":"https://docs.example/songs"`처럼 경로나 권한별 근거를 적습니다. `samples`에는 GET 경로별로 가상의 정상 응답을 넣고 쓰기에는 `"POST /save":{"saved":true}`처럼 메서드도 적습니다. 목록마다 실제로 열리는 상세 응답, 가상 표지, 활성 재생 상태, 비어 있지 않은 대기열과 다른 기기를 준비합니다. [전체 28개 항목](ASK-AI.md)을 확인합니다.

```powershell
node host-sim/index.mjs --manifest
node inspect.mjs template
node host-sim/index.mjs
node host-sim/index.mjs --require=browse.playlists,search.song,track.play --json
node host-sim/index.mjs --require=full --json
```

마지막 명령은 소리를 수동 연결하는 경우입니다. 공식 앱 ID를 확인하고 캡처를 선언했다면 `node host-sim/index.mjs --require=full.identity --json`으로 검사합니다. 이때 `manual.sound`가 `desktop.identity`로 바뀝니다. 이 이름과 `browse.top.artist` 같은 검사 이름은 기능 목록에 넣지 않습니다.

| 결과 | 확인할 내용 |
| --- | --- |
| 종료 0 | 요청한 이름이 requirements에 모두 있고 각 항목이 covered_offline이며 blocked가 false인지 확인합니다. |
| 종료 1 | missing, pending, unsupported와 일반 검사 FAIL, UNDECIDED를 확인합니다. 빠진 선언, 응답 예와 호스트 지원 여부를 구분합니다. |
| 종료 2 | 빈 템플릿과 인자 오류를 확인합니다. 매니페스트 생성은 따로 실행합니다. |
| SKIP 또는 항목 누락 | 검사하지 않은 항목으로 기록합니다. |
| liveVerified가 false | 시뮬레이터의 정상적인 한계입니다. 계정과 소리 항목은 설정만 확인합니다. |

`summary.optional`에는 검사 대상으로 요청한 추천과 재생 전환 명령이 표시됩니다. `summary.serviceNotes`는 작성자가 근거 링크를 제시한 미지원 항목입니다. 두 목록 모두 통과를 의미하지 않습니다. `full`은 추천을 포함하며 `transport.toggle`은 따로 요청해야 합니다. 지원하지 않는 전환 명령은 `unknown_method`로 응답합니다.

변경 전후를 비교하려면 수정 전에 `node host-sim/index.mjs --save before.json`, 수정 후에 `node host-sim/index.mjs --save after.json`을 실행합니다. 저장 파일에는 기본 예제 A, B, C와 데스크톱 예제의 결과만 들어갑니다. 기본 예제는 `node host-sim/index.mjs --compare before.json after.json`으로 사라지거나 실패한 기능을 찾습니다.

내 `yours.js`는 수정 전후에 각각 매니페스트를 다시 생성한 다음 아래 명령을 실행합니다. 각 시점의 출력을 별도 파일에 보관하고 같은 가상 데이터에서 `findings`의 판정과 `requirements`의 이름별 상태를 비교합니다. 앱 ID를 사용하는 경우 양쪽 모두 `full.identity`로 바꿉니다.

```powershell
node host-sim/index.mjs --json
node host-sim/index.mjs --require=full --json
```

## Windows에 설치하고 소리 연결하기

아래는 사용자가 직접 확인할 절차입니다. 먼저 해당 Windows 빌드에서 서비스 확장을 활성화할 수 있는지 확인합니다. 서명이나 승인이 필요해 막히면 그 단계와 필요한 조치를 기록하고 멈춥니다. 모의 검사 통과나 폴더 복사만으로는 활성화, 서비스 접근 또는 소리 연결을 확인할 수 없습니다.

1. 실제 서비스 설정을 마친 뒤 생성된 `extension.json`에서 ID, 게시자, 버전, 권한과 주소를 읽습니다. 생성기 기본 게시자는 Example입니다. 배포 전에 실제 작성자와 버전을 반영합니다. 타인이 만든 확장을 Fidenne 공식 확장으로 표시하지 않습니다.
2. 원본 `template`을 유지한 채 매니페스트 ID와 이름이 같은 새 폴더에 복사합니다. 아래는 첫 예제 ID를 유지했을 때의 명령입니다. 대상이 이미 있으면 먼저 별도 위치를 선택합니다.

```powershell
Copy-Item -LiteralPath ./template -Destination ../org.example.harbor -Recurse
node inspect.mjs ../org.example.harbor
```

3. Fidenne에서 확장 폴더를 추가합니다. `extension.json`이 바로 보이는 폴더를 선택합니다. 요청 내역을 읽고 필요한 권한을 승인합니다. PKCE를 쓰면 설정에 클라이언트 ID를 입력하고 공식 로그인 화면에서 직접 동의합니다. 가상 주소로는 실제 로그인할 수 없습니다.
4. 공식 Windows 앱에서 곡을 재생합니다. 패키지 앱은 PowerShell의 `Get-StartApps`에서 실제 앱의 AppID를 확인합니다. 확인된 전체 ID만 `identity`에 넣고 매니페스트를 다시 생성해 설치합니다. 정확한 앱과 소리 권한을 별도로 승인합니다.
5. 실행 파일 경로만 아는 경우 `identity:""`, `appLinks:[]`를 유지합니다. 공유 모드에서 소리가 나는 앱을 **다른 앱(Other Apps)** 에 추가하고 소리를 허용합니다. 확장 상세에서 기존 소리 대상을 선택합니다. 다른 확장이 그 대상을 사용 중이면 해당 확장에서 소리 연결을 먼저 해제합니다. 비활성화한 확장도 대상을 점유할 수 있습니다.
6. 홈에서 목록을 열어 두 번째 곡을 누릅니다. 서비스 앱, Fidenne의 현재 곡과 실제로 들리는 곡을 비교합니다. 검색에서 같은 곡도 눌러 봅니다. 곡 전환, 일시 정지, 탐색, 셔플, 이어 재생, 대기열과 저장 상태를 따로 기록합니다. 실제 계정 변경과 기기 전환은 사용자가 선택한 경우에만 진행합니다.

### 처음 연결한 화면에서 확인하기

- 확장 상세에서 사용 상태와 승인한 기능을 확인합니다. 로그인 후에도 특정 목록만 막히면 그 요청의 `scope`와 계정에 동의한 `scopes`를 대조합니다.
- 홈에서 기간별 곡 순위와 아티스트 순위를 각각 엽니다. 아티스트에서 앨범과 곡까지 이동하고 최근 기록에 같은 곡이 두 번 있으면 두 자리 모두 확인합니다.
- 재생목록에서 같은 곡의 두 번째 등장을 선택합니다. 다음 곡이 원본 순서와 맞는지 확인한 뒤 검색에서 같은 곡을 직접 재생해 이전 목록 위치가 남지 않는지 봅니다. 대기열은 현재 곡과 다음 곡을 구분해 비교합니다.

### 데스크톱 앱과 현재 곡이 맞지 않을 때

Windows에서 일부 데스크톱 앱에만 제공되는 재생 확인 기능은 앱이 식별되고 해당 세션이 하나로 구분될 때 선택한 곡과 대조합니다. 제목과 아티스트는 양끝 공백을 뺀 값이 일치해야 합니다. 양쪽에 앨범명이 있으면 그것도 일치해야 합니다. 다른 버전의 곡, 여러 세션과 비어 있는 아티스트를 확인합니다. 모든 서비스가 이 확인 경로를 사용할 수 있는 것은 아닙니다. 일반 확장에서는 `state`가 돌려주는 곡 참조와 재생 상태를 우선 확인합니다.

## 증상별로 다시 확인하기

| 증상 | 확인하고 고치는 순서 |
| --- | --- |
| Example A가 표시됩니다 | yours.js의 id를 채우고 매니페스트를 다시 생성합니다. 설치 폴더 이름과 ID를 맞춥니다. |
| 로그인 후 돌아오지 않습니다 | 등록한 반환 주소와 포트, 공개 클라이언트 유형을 확인합니다. 로그인 중에만 반환 주소가 열립니다. |
| scope_denied | 계정 연결, 서비스 권한 문자열, 호출의 scope를 비교합니다. 401과 403도 이 오류가 됩니다. 권한 변경 후 다시 동의합니다. |
| host_denied | 작업명, 메서드, 경로, 쿼리, JSON 본문과 원본 주소를 비교합니다. ID 잘림과 이중 인코딩을 확인합니다. |
| 목록은 보이는데 상세가 비어 있습니다 | 루트와 상세 ID의 충돌, 새 응답 형식, 삭제된 항목과 다음 페이지 계산을 확인합니다. |
| 순위 하나가 사라집니다 | 두 루트에 서로 다른 ID와 top 역할을 주고 곡과 아티스트를 별도 목록으로 반환합니다. |
| 표지가 비어 있습니다 | artRef가 있는 행으로 128픽셀 요청을 확인합니다. 이미지 원본 선언과 크기 없는 후보도 확인합니다. |
| 재생 요청 후 소리가 없습니다 | 공식 앱에서 먼저 소리를 확인합니다. 활성 기기, 공유 출력, 선택한 앱과 소리 승인을 차례로 확인합니다. |
| 기기 목록만 표시됩니다 | 두 기기 기능과 쓰기 선언, 현재 ID, 다른 기기 ID를 확인합니다. |
| rate_limited 또는 busy | 즉시 반복하지 않습니다. 서비스의 대기 지침을 따르고 쓰기 작업은 현재 상태부터 다시 읽습니다. |

실제 확인 기록에는 앱과 확장 버전, 확인한 기능, 기대한 동작, 관찰한 동작, 미확인 항목을 구분해 적습니다. 계정 정보나 원본 응답은 제외합니다. SDK가 바뀌면 [업데이트 절차](README.md)를 따르고 매니페스트와 검사 결과를 다시 비교합니다.

## 재생 위치와 공급자 제한 확인

- 위치 재생을 지원하는 호스트에서는 `track.play` 변경 요청에 `{trackRef}` 또는
  `{contextRef}`와 `{position}` 쌍을 선언합니다. 앨범이나 재생목록의 원본 순서를
  확인한 경우에만 0부터 시작하는 정수 위치를 보냅니다. 검색·필터 결과와 이전
  호스트에는 곡 단독 요청을 유지합니다. 선언이 달라지면 동의를 다시 받습니다.
- `browseChildren(call,id,cursor,kind)`의 마지막 값은 생략될 수 있습니다.
  album, artist, playlist, folder 종류가 있으면 이전에 연 항목이 캐시에서
  사라져도 종류와 원본 ID로 다시 엽니다. 종류를 모르면 추측하지 않습니다.
  `kind`는 요청 템플릿 변수가 아닙니다. 빈 페이지에도 다음 커서가 있으면
  계속 읽고 반복 커서는 중단합니다. 앨범 수록곡에 이미지가 없으면 확인된
  상위 앨범 표지를 사용합니다. 이미지 너비는 null일 수 있습니다.
- 제어에 성공하면 구독 중인 상태를 다음 250ms 주기에 다시 조회합니다.
  셔플·큐 추가·다음 삽입·큐 이동에 성공하면 큐
  변경 알림은 1초 안에 모아서 보냅니다. 429 응답은 호스트가 전달한
  `retry-after` 초 값을 따르며 헤더가 없으면 1초 기다립니다. 긴 대기는 60초 단위로 나눕니다.
- `--require=full`은 추천을 포함하고 `transport.toggle`은 별도 요청합니다.
  선택 기능은 `summary.optional`, 작성자가 근거 URL을 기재한 제한은
  `summary.serviceNotes`, 누락은 `summary.missing`에 표시합니다.
  근거는 직접 검토해야 하며 제한 항목도 엄격 검사에서는 미통과입니다.
  추천 대신 최근 곡을 넣거나 재생·일시 정지를 토글로 표시하지 않습니다.
