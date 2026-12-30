<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->
# Service extension kit

[한국어로 스트리밍 확장 만들기](GUIDE.ko.md) · [AI 요청문](PROMPTS.ko.md)

The extension author is responsible for following the attached service's terms.
An extension by others must not be called official Fidenne.

For the shared music screen, start with the [folder example](GUIDE.ko.md#홈에-일곱-목록-보이기).
Give each song or artist chart its own id and a title showing the period
from the first chart onward. Keep repeated plays in history. Hand over
the offline results, missing features and [Windows checks](GUIDE.ko.md#windows에-설치하고-소리-연결하기).
Simulation cannot confirm activation, account access or audible playback.

## Prompts to paste

Give this folder to an assistant and replace SERVICE by the service's name.

> Read ASK-AI.md. Look up SERVICE's official developer documents and its
> newest API changes, then build an extension that links SERVICE. I want my
> library, search, and the sound of its Windows app in Fidenne. Also apply
> these rules: normalize a requested song kind to the provider's
> documented track type; handle current and legacy list item wrappers as
> documented; keep opaque node ids exact everywhere including the play
> context; refuse ambiguous nodes safely instead of guessing; make track.play
> work from search with the real returned track ref; keep artwork on declared
> origins and handle missing image dimensions; and test list -> detail -> play
> and search -> play with invented samples, never real data.

> ASK-AI.md를 읽어줘. SERVICE 공식 개발자 문서와 최근 API 변경 안내를
> 찾아보고, SERVICE를 연동하는 확장을 만들어줘. 보관함과 검색을 쓰고,
> SERVICE Windows 앱의 소리도 Fidenne에서 듣고 싶어. 그리고 다음 규칙도 지켜줘:
> 요청한 song kind를 문서에 맞는 provider 트랙 타입으로
> 변환하고, 현재·레거시 목록 항목 래퍼를 문서대로 처리하고, 불투명한 노드
> id를 재생 context까지 포함해 그대로 쓰고, 모호한 노드는 추측하지 말고
> 안전하게 거부하고, 검색에서 돌려받은 실제 트랙 ref로 track.play가 되게
> 하고, 아트워크는 선언한 원본만 쓰고 크기 정보가 없어도 처리하고, 가짜
> 샘플로 목록→상세→재생과 검색→재생을 시험해줘. 진짜 응답이나 개인 정보는
> 넣지 마.

To check a finished extension:

> Compare every address, limit and scope with the newest official documents and
> replace what was removed. If the Windows app is not set, tell me how to
> find its AppID and add it, or explain leaving identity blank for an
> unpackaged app and using Other Apps manually. Then show the YOURS block again.

> 모든 주소와 개수 제한, 권한을 최신 공식 문서와 비교해서 없어진 건 새 걸로 바꿔줘.
> Windows 앱이 설정 안 됐으면 AppID 찾는 방법을 알려주고 넣어줘. 패키지가 없는
> 앱이면 identity를 비우고 Other Apps에서 직접 연결하는 방법을 설명해줘.
> 끝나면 YOURS 결과를 다시 보여줘.

## Desktop assistant help

An agent editing this folder offline may run the checks and explain failures,
then help the person install and link the extension. Copy `template` to a
folder named exactly the manifest `id`, add that folder in Fidenne, approve
the rights it shows and open the official service link. For browser PKCE the person enters
the client ID in Fidenne and signs in on the service's official page.
Never ask for a password, key, token, code or client ID. Sign-in and the final
approval stay with the person.

## Before you start

Use the simulator **only for your own trusted code**. Every mode that imports
the template, including manifest generation, executes JavaScript with Node
privileges. For someone else's unpacked folder use the trusted kit's
`node inspect.mjs path/to/folder` instead. This reads a static inventory,
manifest and SHA-256 digest without importing package code. Use a stable
local copy. These preliminary checks do not verify signatures, grant trust
or replace installation validation.

## Adapt one file

Use Node 24.2+ from this directory. Follow ASK-AI.md and edit only
template/services/yours.js. A nonempty id selects it. Otherwise A is selected.
Run `node host-sim/index.mjs --manifest` to generate template/extension.json.
Inspect it with `node inspect.mjs template`. Review every grant, destination and
request: Fidenne lets out only what `requests` lists.
The installation folder must be named exactly the manifest `id`. Copy
`template` to that folder; do not rename `template` in this kit.
The adapter is Apache-2.0. The personal template and examples are MIT-0.

* Windows accepts only no sign-in (`none`) or browser PKCE (`pkce`).
  A illustrates PKCE and remote controls.
* B and C are offline examples. Windows rejects B's device code and C's
  person-entered key. C also illustrates a desktop-only declaration.
* Fidenne manages sign-in and refresh after a press. Enter the client id in
  Fidenne. The adapter gets an opaque account handle. If authentication
  requires another form, that ability is **not possible**.
* For PKCE the service object may optionally set `registrationUrl` to the
  extension author's actual developer setup page from official documents, and
  `registrationHint` to a brief plain path shown beside it. Never derive
  `registrationUrl` from the sign-in or token host. The manifest copies them
  to `auth.registrationUrl` and `auth.registrationHint`; both are optional,
  existing manifests without them are unchanged, and they are refused for
  other sign-in types or when the hint has no URL. `registrationUrl` is a
  canonical `https://` address of at most 512 characters with a lower-case
  dotted ASCII host (no IP, local/private name, port, userinfo, query,
  fragment or `xn--` IDN) and optional slash-separated `[A-Za-z0-9_-]+` path
  segments with an optional trailing slash. `registrationHint` is 1 to 80
  UTF-16 units of plain display text with no leading or trailing space, no
  control or bidi characters, and none of `:` `/` `\` `@` `<` `>`. The host
  shows the URL only as a human-visible external link: it grants no network
  origin, runs no script, opens nothing automatically and never collects
  credentials or codes.
* Use exact HTTPS origins including nondefault ports. Keep sign-in origins
  separate from API origins. No local addresses, redirects, cookies or media
  locators. The broker adds authorization only for the approved account and
  origin. The helper call defaults to GET and returns JSON or null.
* Approve the exact desktop app separately for media controls or capture.
  Support depends on the session and shared output. For an unpackaged Windows
  app when only an exe or path is available, leave `identity` blank and keep
  `appLinks` empty: blank identity has no verified links, so never invent an
  AppID or add an app link. If a check reports an unverified `app_identity`
  finding, explain it. The person chooses the sounding app manually in Other
  Apps, then manually associates its existing sound target in the extension's
  details; nothing is granted to the extension automatically, including after
  sign-in. Only link.open can request navigation after a fresh press. New
  rights require fresh approval.

Manifest generation removes a leading UTF-8 BOM from a configured yours.js.
Run `node host-sim/index.mjs` for your YOURS block first. “Works” means the
current host offers the capability, its hook or settings are present, and its
required request is declared. Current host capabilities are the
`HOST_CAPABILITIES` array exported by `host-sim/cases.js`, matching the host's
`_supported` set: browse, search, source, account, artwork, queue, track.play,
shuffle, queue.append, library.save, library.remove, devices.list and
devices.select. Declare both device operations with a GET list and a change
request bound to the selected device ID. Supply a distinct target in samples. Protocol 1 defines
more optional abilities, such as repeat, but the current host does not yet
offer every one of them; YOURS calls those offline-only and unsupported by the
current host rather than works. A declared ability without a needed request is
reported as missing request declaration, and the `no request declared` line
still lists it. Account, artwork, link opening and storage clearing do not need
a request row. Unconfirmed items lack a citation.

Optional `service.unsupported` map: map a capability the service does not
offer to its official HTTPS developer documentation URL, for example
`unsupported:{repeat:"https://docs.example.invalid/repeat"}`. That skips the
usual `ability_usual` hint for the mapped capability instead of asking for it
again. It does not declare, enable or excuse a missing hook, request or
declared ability, and use only official HTTPS documentation.

For the 28 offline requirements including recommended items, see ASK-AI.md.
Use `--require=full --json` for manual sound or `--require=full.identity --json`
only after confirming the official Windows AppID. A shape check cannot
verify the installed app. Supply a cover sample for the 128 px request.

The CHECK lines run your hooks with invented answers: a song from every root
list, every kind of row, the app identity, names the runner lacks. They also
apply the host's declared request check: each outgoing call must match a row
for the operation and hook values that started it, with the same path and
body. Shortening an opaque node id (for example turning `pl_demo` and
`al_demo` both into `demo`) or changing a track ref fails with `host_denied`
even if a sample answers the call. `FAIL` and `UNDECIDED` need a repair or a
sample. The codes are in host-sim/rules.json.
An assistant that can reach Fidenne does this there, see ASK-AI.md.
List computed paths yourself. A queue answer from an empty queue may omit
`revision`; treat an omitted revision as unversioned, do not invent one or
jump until a complete snapshot supplies it. The four separate fixtures model
an account handle, synthetic responses and timers. Offline limits: they
exercise no real login, Windows capture, decoder, sandbox, playback or
personal endpoints, and invented answers are not proof that a live service
endpoint or permission exists. Live requests are disabled until the isolated
host and broker are available. Format hints must never configure audio output.
Keep node ids opaque and unchanged from returned rows into `browseChildren`
and the declared `{nodeId}` request. Artwork urls must use `api` or an origin
listed in `extraOrigins`; add a CDN origin there without a path.

## Layout and upgrades

The adapter library is template/main.js. The author owns template/services/yours.js,
template/extension.json and all settings. The other services files are examples.
Keep the existing directory and its imports. From the **new** kit preview the
old template, then apply the same update after review.

```sh
node update.mjs ../old/template
node update.mjs ../old/template --apply
```

Only main.js is replaced. An update never regenerates the manifest, changes
settings or touches services/yours.js. Edit a hook when an endpoint changes.
See [Abilities](ABILITIES.md) for adding one feature at a time.

## Compare runs

```sh
node host-sim/index.mjs --save before.json
# Make the change, then use a fresh output filename.
node host-sim/index.mjs --save after.json
node host-sim/index.mjs --compare before.json after.json
```

Compare runs of the same fixtures. Added means newly
declared. Broken means previously passing and now absent or failed. Each
check records the abilities it calls. If a grouped check stops, inspect
the last called ability first. Later untested actions are inconclusive.
Snapshots contain ability statuses only.

## Optional metadata lookup

For script extensions, `contentPolicy.lookup` in `template/extension.json`
accepts `"allow"` or `"deny"` for non-AI metadata and video searches using
only the song title, artist, album and duration. An explicit deny always
blocks these searches. If omitted, both `lyrics` and `ai` must be `"allow"`.
User consent and destination settings still apply. This grants no lyrics,
AI, account or network permissions. Web players cannot declare this field.

The current generator does not preserve this option. After each
`node host-sim/index.mjs --manifest`, review the generated manifest and
restore your intended policy before installing or sharing the extension.
