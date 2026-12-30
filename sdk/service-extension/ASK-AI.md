<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->
# Instructions for the assistant

Aim for library, search and listening on every link. Check published API
permissions, eligibility and **always check the official Windows app too**.
Read the service's newest changelog and migration guide first: memory of its
API is often out of date, and removed endpoints must not be used.
Explain limits before editing. Separate remote control, starting a selected
song, hearing the app and processing its sound. Record each requested item
before writing code. Missing information stays pending.

See the [Korean guide](GUIDE.ko.md) and [copyable Korean prompts](PROMPTS.ko.md)
for planning, implementation, repair and offline review. For offline requests,
use only supplied public documentation and invented samples. Leave missing
evidence pending. Stop before installation, sign-in, device or audio changes
and live checks. The connected workflow below requires separate approval.

## Keep a checklist for this request

Use one row per requested feature, even when the API lacks it. Record the
request, official API and eligibility evidence, Windows host support, hooks,
declared requests and grants, offline result, actual Windows result and next
step. Mark implementation as implemented, pending or unsupported with a
specific reason. An example, a stub, a fallback or a citation cannot verify
the user's service. Keep untested live behavior pending.

After generating and reviewing the manifest, run this in the trusted SDK
working copy for the full manual desktop checklist.

```sh
node host-sim/index.mjs --require=full --json
```

The exact expansion has 28 requirements

```text
account,browse.liked,browse.playlists,browse.albums,browse.recent,browse.top.song,browse.top.artist,browse.recommended,search.song,search.album,search.playlist,search.artist,artwork,source,transport.play,transport.pause,transport.next,transport.previous,transport.seek,track.play,queue,queue.append,shuffle,devices.list,devices.select,library.save,library.remove,manual.sound
```

For a different request use the agreed list, for example
`node host-sim/index.mjs --require=browse.playlists,search.song,track.play --json`.
Also available are `transport.toggle`, bare `browse`
and `search` and the protocol names in ABILITIES.md. Bare browse checks
one root and its content. Bare search checks songs. Use explicit roles and
kinds to cover the whole request. Keep unsupported items on the list. For
a verified official Windows app with declared capture, run
`node host-sim/index.mjs --require=full.identity --json`. This replaces
`manual.sound` with `desktop.identity` and keeps the other 27 names.
Never guess an AppID or approve capture automatically. Verify live capture
separately. Keep a requested manual fallback on
the checklist even if declared capture prevents its use.

The JSON `summary.optional` lists requested product options (recommendations
and toggle). `summary.serviceNotes` lists cited provider restrictions as
declared by the author. Review the official source separately. These lists
can overlap. Neither changes the strict gate. Keep separate play and pause
if there is no toggle. Never substitute top or recent items for recommendations.

Compare `requirements[].name` against the original list. A missing array or
row means the check is incomplete, including on kits that ignore this flag.
Check `blocked` and every ordinary finding. A result of `covered_offline`
means sample coverage or, for account and either sound mode, configuration only.
The other states are `missing`, `pending` and `unsupported`. Exit 1 blocks
coverage on any of those states, a failure or an undecided ordinary check.
Declared capabilities skipped by the host also block strict coverage.
Record unrelated skips separately, such as undeclared and unrequested
`link.open`. Never count them as passes. Require `blocked=false`, all
requested names and `covered_offline` for each. Check extra categories
separately.
Exit 2 indicates invalid requirement arguments or an empty template. Use
`--manifest` separately. Never drop a feature just to get exit 0.
The simulator always leaves `liveVerified` false. Only separately approved
checks in Windows can establish live results. Never test another person's
package by executing it.

## Two ways to work

**Fidenne is reachable** if you have the tools `ext_guide` and `ext_check`
(MCP server fidenne-mcp). If you only see `fidenne_status`, ask the person to
turn on MCP in Fidenne and to allow "Develop a service link" for you. Then:

1. `ext_guide` topic start, contract and abilities. Write the service object.
2. `ext_check` with the script, the declaration and the samples. Each finding says what was
   expected, what came, the rule and a hint. Repair and repeat until nothing
   says fail or undecided. This needs no press by the person. Tell the person
   if the same finding comes back three times.
3. `ext_dev_install`. Tell the person what to approve in Fidenne, to enter the
   client ID there and to sign in there. Call it again to learn the answer.
   Never ask for a key, a code, a client ID or a picture of the screen.
4. `ext_run_checks` with `account:true`. The person sees each step and presses.
   You get the first fault as a finding, never a title, an id or an answer of
   the service. Repair, go back to 2, install the new version, run again.
   The MCP checks do not expand the CLI checklist. Check every requested
   row separately and report which live actions were actually exercised.
5. `ext_errors` for faults of later use. Finish with the answer below and the
   file for the person. The development link ends by itself after a day.

**Fidenne is not reachable:** work in this folder with Node as described under
Check and answer, then help the person install and link the extension. The
person carries the finished folder to Fidenne and brings back what it shows.
Explain copying `template` to a folder named exactly the manifest `id`, adding
that folder in Fidenne, approving the shown rights and opening the official
service link. The person enters any client ID and signs in inside
Fidenne or the official page; never ask for them. Everything else is the same.

## Build one service

Edit only template/services/yours.js. Combine API and desktop features as in
b.js. Use a.js for remote controls or the desktop-only example in c.js.
Set a unique id. Copy only needed hooks from ABILITIES.md.
The installation folder must be named exactly the manifest `id`: copy
`template` to that name, and do not rename `template` in this kit.

1. Map liked songs, playlists and albums, and for the start page recently
   played, most played and recommended with roles recent, top and
   recommended when the API offers them, artists, owners, revisions,
   duplicate occurrence keys, explicit flags and optional ISRC. Check mixed
   search results and paging. **A list with a role is not a playlist address.**
   Its id is yours, the service does not know it. To start a song of it read
   the list from the position on and send the songs, unless the documents give
   the list an address. Open every kind of row you return, artists too.
   Keep node ids opaque and identical everywhere: `browseRoot`,
   `browseChildren` and `search` return ids that Fidenne sends back unchanged
   to `browseChildren`, and the declared `{nodeId}` request must send that
   exact value. Do not shorten a prefix on the way out (`pl_demo` and
   `al_demo` must not both become `demo`). If kinds use different fixed paths,
   return each endpoint's own id and declare a row for each fixed path.
   Return structured folders with unique id, kind "folder", role and title.
   Use role "top" for separate song and artist lists. Label every period,
   including the first, e.g. "Top Songs (4 weeks)" and "Top Artists (4 weeks)".
   Map each distinct id to the corresponding query. Preserve history order
   and repeats in "recent". Test a repeated song after a removed row using
   its original zero-based contextPosition. A direct search hit has no
   playlist position. Check upcoming queue entries separately from now playing.
2. For desktop listening use the official app, Windows media controls and
   capture. For a packaged app put its exact identity in the manifest; the
   person approves that app in Fidenne. Start music in shared mode.
   Exclusive output blocks capture. Check which controls the app exposes.
   A remote-control API alone moves no sound into Fidenne: add the app's
   identity as well, so that the music can be captured and processed.
3. Never guess identities or links. Use official documents or the person's
   verified values. In Windows PowerShell run `Get-StartApps | Format-List Name,AppID`.
   Have the person match the installed app and confirm its AppID. Put it in
   `identity` and each matching `appLinks[].identity`. Never use an exe name.
   If you cannot run it yourself, ask the person to run it and send you the
   one line of that app. Do this even when the API can control playback.
   The whole AppID counts: package family name, `!` and app id, as in
   `Name_abcdefgh12345!App`. The package name alone fails.
   A declared capture or app link needs a verified identity. Incomplete or
   invalid nonempty identities still fail. If `identity` is blank and
   `appLinks` is empty, the service is in manual desktop mode: no capture is
   granted, the check shows a non-failing manual instruction, and the person
   chooses the sounding app manually in Other Apps and associates its
   existing sound target. Never invent an AppID.
   For an unpackaged Windows app when only an exe or path is available,
   leave `identity` blank and `appLinks` empty; do not invent an AppID.
   If a check reports an unverified `app_identity` finding, explain that
   finding instead of guessing. The person can choose the sounding app
   manually in Other Apps, then manually associate its existing sound target
   with the extension. Fidenne does not grant that target to the extension
   automatically, including after sign-in.
   If unsure keep `identity:""` and `appLinks:[]` marked TODO.
   If another extension owns the app, turning it off keeps the association.
   Have the person review that extension and explicitly unlink its sound
   before choosing the app here. Keep the registration, permission and
   sign-in. Never automate unlinking, remove the app or change its routing.
4. The Windows host does not negotiate `link.open`. B illustrates the
   protocol offline. For selected-song playback use `track.play` following
   the person's press. Without a supported path to start that song,
   use `playable:false,reason:"unavailable"` and explain that selection
   cannot start the song. Preserve real restrictions. Check queue continuation,
   position and seek separately.
5. Keep artwork urls on an exact HTTPS origin declared in `network`, which
   contains `api` and every origin in `extraOrigins`. If covers live on another
   origin, such as a CDN, add that exact origin to `extraOrigins` without a
   path or wildcard. The host fetches the returned `{url}` without the account
   and refuses any other origin. If `artworkGet` calls the API itself, declare
   its `artwork.get` row too. Images may omit width or height; handle missing
   dimensions without failing, and keep every returned image on those origins.
6. Also apply these rules: normalize a requested song kind to
   the provider's documented track type when searching; handle current and
   legacy list item wrappers according to the documents; keep opaque node ids
   exact everywhere including the play context; refuse ambiguous nodes safely
   instead of guessing; make `track.play` work from search results with the
   real returned track ref; keep artwork origins and missing dimensions safe;
   and test list -> detail -> play and search -> play with invented samples.

Use call with exact HTTPS origins. Keep login endpoints separate. The Windows
installer accepts no sign-in or browser PKCE. Device code and key examples
are offline protocol examples. Explain any
unsupported flow. Require a press for login and consent for new rights.
Never collect secrets, extract sessions or request protected media.
For PKCE, the service object may optionally set `registrationUrl` to the
actual developer setup page from official documents and `registrationHint`
to a brief plain path shown with it; never derive the URL from the login
host. The manifest stores them as `auth.registrationUrl` and
`auth.registrationHint`, only for PKCE, and the hint only beside the URL.
The URL is a canonical `https://` address of at most 512 characters
with a lower-case dotted ASCII host (no IP, local/private name, port,
userinfo, query, fragment or `xn--` IDN) and optional slash-separated
`[A-Za-z0-9_-]+` path segments with an optional trailing slash. The hint is
1 to 80 UTF-16 units of plain display text with no leading or trailing space,
no control or bidi characters and none of `:` `/` `\` `@` `<` `>`. The host
only shows a human-visible external link: it grants no network origin, runs
no script, opens nothing automatically and never collects credentials.

## Check and answer

List **every** request in `requests` as `{for,method,url,body}`, including the
ones with changing parts. Fidenne shows them to the person and refuses any
other, also reads. Rules:

- `for` names what Fidenne asked, such as `browse.children` or `track.play`.
  Each ability in ABILITIES.md shows its row.
- `{trackRef}`, `{nodeId}`, `{query}` and so on are the values Fidenne sent to
  the hook. `{any}` is one path part or query value of your own, in reads only.
  Fixed parts must be sent exactly as written, and nothing may be added.
- The offline simulator applies the same declared request check as Fidenne.
  Every outgoing call must fit a row for the operation and hook values that
  started it, with the exact path and body. Shortening an opaque node id or
  changing a track ref is refused with `host_denied` even when a sample would
  answer the call.
- A change belongs to one press and must contain the pressed value. A press
  allows one change. Keep refs to letters, digits, `_` and `-`, at most 128,
  and put any service prefix into the template (`"x:{trackRef}"`), or the
  change is refused.
- While listening one fixed address is read, without changing parts.
- A change that needs another free value is not possible. Say so.

In `documents` map each confirmed URL, path or scope to its published source,
for example `documents:{"/songs":"https://docs.example/songs"}`.
Leave uncited items unconfirmed. The offline check trusts citations.

In `samples` map a path to the answer the documents show, with made-up values,
for example `samples:{"/lists/{id}":{"rows":[{"key":"k1","name":"One"}]}}`.
Never paste a real answer. Without a sample the check invents an answer that
has every field. Where that is not enough it says `undecided`, which is not a
pass. The code runs without Node and without a browser: no `URL`,
`URLSearchParams`, `Buffer`, `fetch` or `console`. Use `encodeURIComponent`.

The queue check runs `queueGet` on normal samples and on an empty queue made
with the same fake API. Replay preserves `currently_playing` and empties only
the `queue` array. Test an unknown current track separately with an explicit
null sample. A rejected read remains a failed check. `items` is required, at most 50 songs;
`complete` is an optional boolean; `revision` when present must be a non-blank
single-line string, so omit it or use null when unknown and never return an
empty or whitespace revision; `source` is an optional string. Unrelated extra
fields are ignored and finding values contain fixed words and numbers only,
never answer text.

Fidenne carries browse, search, source, account, artwork, queue, track.play,
shuffle, queue.append, library.save, library.remove and the approved pair
devices.list plus devices.select. A declared ability
the host does not carry is reported as skipped with a reason, not as working.
To note an optional unimplemented usual ability, set `unsupported` to an
object mapping its capability to an official `https://` documentation URL,
for example `unsupported:{"repeat":"https://docs.example/player"}`. This
suppresses only the optional usual suggestion, never a fault, and invalid or
unrelated entries are ignored.

Only for your own trusted code, run `node host-sim/index.mjs --manifest`,
review grants, then run `node host-sim/index.mjs` (add `--json` for a report
to read by program). Also run the requested checklist above. Repair every
fail and undecided, and answer each hint. Add
the ability or say why the service has none. For other packages use
only the trusted kit's `node inspect.mjs path/to/folder`. Never run them.

Include the following in the final report.
- The first YOURS block and what works offline. Skip the example results.
  “no request declared” must say none.
- What fails or falls back and why. Distinguish missing setup from limits.
- Give the first error code and next action. Keep documented provider limits
  incomplete in strict results. Walk the user through checking activation
  availability, required scopes, home, search and queue without claiming access.
- What to register, where, the callback, any developer setup page
  (`registrationUrl` and `registrationHint`) and where to enter the client ID.
- Unconfirmed paths, scopes, app details (including any unverified
  `app_identity` finding) and untested live actions.

## Prompt for a working extension

> Add <ability> only. Preserve id, settings, login and other hooks.
> Show the smallest change and any new grant. Compare saved runs.
> List regressions and untested actions. No secrets or live tests.
