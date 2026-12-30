<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: MIT-0 -->
# Add one ability

Use the simulator only with your own trusted source. Save a baseline run first. In template/services/yours.js append the heading
name to the existing capabilities array and replace only the hooks shown.
Each ten-line example is a fragment of the exported object. The comment
shows the name to append. Keep the existing id, auth and settings.
Paths are illustrative. Use the documented API under your approved HTTPS
base. The snippets assume responses already use the indicated shapes.
Map real fields locally and keep credentials out of the file.
Keep opaque node ids identical between returned rows and `browseChildren`,
and forward hook values unchanged into declared requests. Return artwork urls
only on `api` or an origin listed in `extraOrigins`.

Append each **Request** line to the `requests` array as well. Fidenne shows
these addresses when the extension is added and refuses every other request,
so copy the real method, address and body exactly. `{trackRef}` and similar
names stand for the value Fidenne itself sent to the hook. `{any}` is one free
value and works in reads only.

After each change run `node host-sim/index.mjs --manifest` on a working
copy. Review the diff and merge only required permissions into your manifest.
Repeat the same run and compare as described in README.md. A fixture pass
does not verify your own endpoint.

**Windows coverage**

Use the opt-in `--require=full` or `--require=name,name` checklist in
ASK-AI.md for every requested feature. Checklist names such as
`browse.top.artist` select checks only. Keep protocol capability names in
`capabilities`. Return service data through the matching hooks. Always report
sample coverage and live checks separately.

| Requested feature | Windows behavior and offline evidence |
| --- | --- |
| Account | `account` and browser PKCE configuration. Login and permissions require the person's approval. |
| Library | `browse` provides the root and children. Use explicit roles `liked`, `playlists`, `albums` and `recent` for the respective tabs. |
| Top songs and artists | Return `role:"top"` shelves with song and artist rows. The two kinds are checked separately. They are home shelves. `recommended` is an optional shelf. |
| Detail and search | The playlist and album checks open the returned id and look for a song. Artist details need an album or a song. Exercise each requested `search` kind, including song, playlist, album and artist. |
| Covers | `artwork` resolves a sample row's actual `artRef` to an allowed HTTPS URL. Image retrieval still needs a live check. |
| State and control | `source` needs an active state sample, `state`, `control`, fixed `source.listen` and at least one declared control. Require each requested transport action separately. |
| Starting songs | `track.play` must send the returned song ref and report started. Check list context, continuation and real playback separately. |
| Queue | `queue` reads upcoming songs with `queue.get`. `queue.append` adds a song at the end. Each requires its own hook, declaration and sample. |
| Shuffle | The app uses `shuffle.set` with `track.play` on a press. A shuffle field in state alone cannot start shuffled playback. |
| Playback device | Approve `devices.list` and `devices.select` together. The offline check lists and chooses a different sample device. A live switch always needs the person's choice. |
| Saving | `library.save` and `library.remove` change saved state independently and must return the corresponding boolean. |
| Manual sound | `manual.sound` checks empty identity, capture and app links. This is an app action. Do not add it to the capabilities array. |

The host does not negotiate `queue.next`, `queue.jump`, `repeat`, `resolve`,
`link.open` or `storage.clear`. Their examples below describe the protocol
only. Report them as unsupported on this host even if a fixture runs.

For manual sound, the person plays the unpackaged desktop app in shared
mode, adds it from sounding apps in Other Apps, allows sound and chooses
the existing target in the extension details. A disabled owner can keep a
target claimed. The person can explicitly unlink app sound in the old
extension before choosing the target in the new one. Do not remove the
registered app, change audio routing or assume that signing in grants sound.

Use invented samples for the actual request paths. A GET sample key can be
`"/lists/{id}"`. A change needs the verb as in `"POST /save":{saved:true}`.
Supply active state, a nonempty queue, an alternative device and examples
for each requested role and kind. The checklist rejects generated stand-ins,
empty placeholder hooks and undeclared writes. It checks representative
rows. Test paging, unavailable content and the real provider independently.

## browse

Shows folders and their contents. Needs read and paged reads.

Request: `{for:["browse.root"],method:"GET",url:"/folders"}` and
`{for:["browse.children"],method:"GET",url:"/folder/{nodeId}?cursor={any}"}`

To add later, keep each node id opaque and identical in browseRoot,
browseChildren, search and the declared `{nodeId}` request. Forward the hook
value unchanged: do not shorten or merge ids on the way out (for example,
`pl_demo` and `al_demo` must not both become `demo`). Give kinds with different
fixed endpoints their own request rows. Keep each cursor opaque.

```js
// Append "browse" to capabilities.
async browseRoot(call) {
  const page = await call("/folders")
  return page.items
},
async browseChildren(call,id,cursor) {
  const path = "/folder/" + encodeURIComponent(id)
  const q = encodeURIComponent(cursor ?? "")
  return call(path + "?cursor=" + q)
},
```

## search

Finds songs or collections. Needs read and catalogue access.

Request: `{for:["search"],method:"GET",url:"/find?q={query}&kinds={any}&cursor={any}"}`

To add later, forward the requested kinds without changing browse.

```js
// Append "search" to capabilities.
async search(call,query,kinds,cursor) {
  const q = encodeURIComponent(query)
  const types = encodeURIComponent(kinds.join(","))
  const continuation = encodeURIComponent(cursor ?? "")
  const page = await call(
    "/find?q="+q+"&kinds="+types+"&cursor="+continuation
  )
  return {items:page.items,next:page.next ?? null}
},
```

## source

Shows the current song and transport controls. Needs read and playback permissions with reliable state and command endpoints.

Request: `{for:["source.listen"],method:"GET",url:"/state"}`. Only one fixed
address may be read while listening. Add one row for each control, such as
`{for:["transport.pause","source.yield"],method:"POST",url:"/control",body:{action:"pause"}}` and
`{for:["transport.seek"],method:"POST",url:"/control",body:{action:"seek",positionMs:"{positionMs}"}}`

Map state timestamps in milliseconds and expose only real controls.
Successful transport, track starts, queue changes, shuffle, repeat and device
selection flag a refresh for the next 250 ms subscription tick. Only the
listener schedules state reads. They never overlap within a subscription.
A read overtaken by a successful command is discarded. Changing subscriptions
retires the old poll and invalidates its queue snapshot.
Long cooldowns use timer steps of at most 60 seconds. For HTTP 429,
the host can supply a filtered `retry-after` header in seconds (0–3600).
The template waits at least one second, including when the header is absent.
Throw `{code:"unknown_method"}` for unsupported controls.

```js
// Append "source" to capabilities.
async state(call) {
  const state = await call("/state")
  return {...state,at:Date.now()}
},
async control(call,action,positionMs) {
  const body = JSON.stringify({action,positionMs})
  const headers = {"content-type":"application/json"}
  await call("/control",{method:"POST",headers,body})
},
```

## account

Receives account state with read permission. Fidenne handles browser PKCE
sign-in after a press and refreshes authorization. Windows rejects a package
whose sign-in requires device code or a person-entered key.
For PKCE you may also set `registrationUrl` to the actual developer setup page
from official documents, and optionally `registrationHint` to a brief plain
path shown beside it. Never derive `registrationUrl` from the sign-in host.
The manifest copies them to `auth.registrationUrl` and `auth.registrationHint`
only for PKCE; old manifests without them stay unchanged. `registrationUrl` is
a canonical `https://` address of at most 512 characters with a lower-case
dotted ASCII host (no IP, local/private name, port, userinfo, query, fragment
or `xn--` IDN) and optional slash-separated `[A-Za-z0-9_-]+` path segments
with an optional trailing slash. `registrationHint` requires that URL and is
1 to 80 UTF-16 units of plain display text with no leading or trailing space,
control or bidi characters, and none of `:` `/` `\` `@` `<` `>`. The host
shows the URL only as a human-visible external link: no network origin is
granted, no script runs, nothing opens automatically and no credentials or
codes are collected.

Enter the client ID in Fidenne. Fidenne registers and checks the callback.
The adapter receives only an account handle.

```js
// Append "account" to capabilities.
auth:"pkce",
authorize:"https://auth.example/login",
token:"https://auth.example/token",
// Optional PKCE setup page from official documents, never from the login host:
// registrationUrl:"https://developers.example/setup",
// registrationHint:"Create an app, then copy its client ID",
api:"https://api.example",
scopes:"read",
// Keep authorization endpoints separate from API origins.
```

## queue

Shows upcoming songs. Needs read and ordered reads.

Request: `{for:["queue.get"],method:"GET",url:"/queue?limit={limit}"}`

To add later, preserve the revision and mark truncated results incomplete.

```js
// Append "queue" to capabilities.
async queueGet(call,limit) {
  const q = await call("/queue?limit="+limit)
  return {
    items:q.items.slice(0,limit),
    complete:q.complete === true && q.items.length <= limit,
    revision:q.revision,
    source:q.source
  }
},
```

## queue.jump

Starts a queued song while preserving the tail. Needs queue permission and atomic revision checks.

Request: `{for:["queue.jump"],method:"POST",url:"/jump",body:{revision:"{revision}",position:"{position}"}}`

To add later, disable jump for partial snapshots and reject stale revisions.

```js
// Append "queue.jump" to capabilities.
async queueJump(call,revision,position) {
  const body = JSON.stringify({revision,position})
  const result = await call("/jump",{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  const mode = result.started ? "started" : "unavailable"
  return {mode}
},
```

## track.play

Starts a selected song. Needs playback and remote play access.

Request: `{for:["track.play"],method:"POST",url:"/play",body:{ref:"{trackRef}"}}`.
A body can also use `{contextRef}`, `{position}` and, as a list item, `{following}`.
Add one row for each shape of the body.
On hosts supporting indexed playback, a change may bind both the opaque
`{contextRef}` and zero-based safe integer `{position}` instead of `{trackRef}`.
For example use `body:{context_uri:"x:album:{contextRef}",offset:{position:"{position}"}}`.
Send a JSON number. Use only a confirmed provider index in that exact context.
Keep a separate track row for a missing position, filtered results or older hosts.

For a paged album or playlist, set each song's optional `contextPosition` to
the absolute upstream index before dropping deleted or unavailable entries.
Do not infer it from visible row numbers. Example A includes a deleted entry
and a repeated song. The optional node `count` and song `contextPosition`
must be nonnegative safe integers. A host may supply the node kind as a
third argument after the node ID and cursor in `browseChildren` (after `call`).

Each indexed row must have an `occurrenceKey`. Omit the position if no key is available.
For an indexed row, `trackPlay(call,ref,context,position,following,occurrenceKey)`
may receive the row's opaque key (1–128 ASCII letters, digits, underscores
or hyphens). Treat it as a local consistency check. It does not authorize
another request placeholder. If the row changed, avoid starting a different
recording. Use the selected track alone or report unavailable.
A changed declaration needs renewed consent.

To add later, report only confirmed continuation, even if context was supplied.
Send the opaque track and context refs unchanged into the declared request, and
keep each position or following list in its own matching row.

```js
// Append "track.play" to capabilities.
async trackPlay(call,ref) {
  const result = await call("/play",{
    method:"POST",
    headers:{"content-type":"application/json"},
    body:JSON.stringify({ref})
  })
  if (result.started) return {mode:"started",follows:"no"}
  return {mode:"unavailable",reason:"unavailable"}
},
```

## resolve

Checks whether remote playback is possible. Needs read permission.
Playback locators are reserved.

Request: `{for:["track.resolve"],method:"GET",url:"/available/{trackRef}"}`

```js
// Append "resolve" to capabilities.
async trackResolve(call,ref) {
  const id = encodeURIComponent(ref)
  const result = await call("/available/"+id)
  if (result.remote === true) {
    return {mode:"remote"}
  }
  const reason = "unavailable"
  return {mode:"unavailable",reason}
},
```

## artwork

Displays cover images. Needs artwork and an approved image origin.

Request: `{for:["artwork.get"],method:"GET",url:"/cover/{artRef}?size={size}"}`.
Fidenne loads the returned picture itself, without the account.

To add later, map artRef to a public image at the requested size on an exact
HTTPS origin declared in `network`: `api` or one of `extraOrigins`. Add a CDN
origin to `extraOrigins` with only scheme and host when covers live there; do
not use a path, wildcard or another origin, because the host fetches the
returned `{url}` without the account and refuses it otherwise. If `artworkGet`
calls the API itself, declare its `artwork.get` row too.

```js
// Append "artwork" to capabilities.
async artworkGet(call,ref,size) {
  const id = encodeURIComponent(ref)
  const path = "/cover/"+id
  const q = "?size="+size
  const image = await call(path+q)
  if (!image.public) throw {code:"scope_denied"}
  const url = image.url
  return {url}
},
```

## link.open

Opens a destination on a user press. Needs open and an approved HTTPS origin or verified app route.

Request: `{for:["link.open"],method:"GET",url:"/page/{ref}"}`

To add later, return navigation only and keep playback separate.

```js
// Append "link.open" to capabilities.
async linkOpen(call,ref) {
  const id = encodeURIComponent(ref)
  const page = await call("/page/"+id)
  const uri = page.url
  if (!uri.startsWith("https://api.example/")) {
    throw {code:"host_denied"}
  }
  return {uri}
},
```

## devices.list

Shows available playback targets. Add both device hooks, capabilities and
requests. They need read and device grants. Return at most 100 items, unique
safe ids and distinct names after trimming and ignoring case. Set current
to thisComputer, elsewhere or unknown. Include currentId for known activity.
Without a current id, a known active location suppresses switching.
The sole exception is an explicitly restricted remote player. Exclude it
from all choices and return `current:"elsewhere",currentId:null,restrictedActive:true`.
Never use this exception for an unidentified player. With the flag absent or
false, ordinary checks apply. After a switch, confirm the selected id is
current and appears exactly once in the refreshed list.

Request: `{for:["devices.list"],method:"GET",url:"/devices"}`

To add later, map stable ids and leave locality unknown unless verified.

```js
// Append both "devices.list" and "devices.select" to capabilities.
async devicesList(call) {
  const data = await call("/devices")
  const items = data.rows.map(({id,name})=>({id,name}))
  return {
    items,
    currentId:data.active,
    current:data.location ?? "unknown"
  }
},
```

## queue.append

Adds a song at the end. Needs queue and permission to write.

Request: `{for:["queue.append"],method:"POST",url:"/queue/append",body:{ref:"{trackRef}"}}`

After a successful append, insertion, jump or shuffle the template emits queue.changed() with no arguments.
Notifications require negotiated queue and read access and are coalesced
within one second. Return `currentRef` on queue reads when the service
identifies the current track in the same response. Use null or omit it when
unknown. The template cancels superseded queue reads and clears old jump
revisions on queue changes. Re-read the queue before trying a jump again.

```js
// Append "queue.append" to capabilities.
async queueAppend(call,ref) {
  const path = "/queue/append"
  const body = JSON.stringify({ref})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  if (!result.accepted) throw {code:"busy"}
},
```

## queue.next

Inserts a song immediately after the current one. Needs queue and permission to write.

Request: `{for:["queue.next"],method:"POST",url:"/queue/next",body:{ref:"{trackRef}"}}`

To add later, use an insert endpoint that preserves the tail.

```js
// Append "queue.next" to capabilities.
async queueNext(call,ref) {
  const path = "/queue/next"
  const body = JSON.stringify({ref})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  if (!result.accepted) throw {code:"busy"}
},
```

## shuffle

Switches shuffle on or off. Needs playback and permission to write.

Request: `{for:["shuffle.set"],method:"POST",url:"/shuffle",body:{value:"{value}"}}`

To add later, send a boolean and refresh observed state.

```js
// Append "shuffle" to capabilities.
async setShuffle(call,value) {
  const path = "/shuffle"
  const body = JSON.stringify({value})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  if (!result.accepted) throw {code:"busy"}
},
```

## repeat

Sets repeat mode. Needs playback and permission to write.

Request: `{for:["repeat.set"],method:"POST",url:"/repeat",body:{mode:"{repeatState}"}}`

`{repeatState}` is a single declared placeholder for a repeat.set change row
only. It reads the pressed repeat value and stands for `off` for off, `context`
for all and `track` for one, in a path part, query value or body string just
like `{value}`. Legacy `{value}` keeps the pressed value unchanged. A row
using `{repeatState}` for another operation or a read is refused, and an
invalid or missing pressed value never fits. There are no other transforms.

This documents the repeat protocol only. The current host does not negotiate
repeat, and adding this row does not enable it.

To add later, map off, all and one and refresh observed state.

```js
// Append "repeat" to capabilities.
async setRepeat(call,value) {
  const state = {off:"off",all:"context",one:"track"}[value]
  const path = "/repeat"
  const body = JSON.stringify({mode:state})
  const result = await call(path,{method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  if (!result.accepted) throw {code:"busy"}
},
```

## devices.select

Moves playback to a listed device. Needs device and permission to write plus devices.list.

Request: `{for:["devices.select"],method:"POST",url:"/devices/select",body:{id:"{id}"}}`

To add later, use ids from devices.list and re-list after selection.

```js
// Use with the devices.list example above.
async devicesSelect(call,id) {
  const path = "/devices/select"
  const body = JSON.stringify({id})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  if (!result.accepted) throw {code:"busy"}
},
```

## library.save

Saves a remote song. Needs library and permission to write.

Request: `{for:["library.save"],method:"POST",url:"/library/save",body:{ref:"{trackRef}"}}`

To add later, require a confirmed save before changing the display.

```js
// Append "library.save" to capabilities.
async librarySave(call,ref) {
  const path = "/library/save"
  const body = JSON.stringify({ref})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  return {saved:result.saved}
},
```

## library.remove

Removes a remote save. Needs library and permission to write.

Request: `{for:["library.remove"],method:"POST",url:"/library/remove",body:{ref:"{trackRef}"}}`

To add later, leave local likes untouched.

```js
// Append "library.remove" to capabilities.
async libraryRemove(call,ref) {
  const path = "/library/remove"
  const body = JSON.stringify({ref})
  const result = await call(path,{
    method:"POST",body,
    headers:{"content-type":"application/json"}
  })
  return {saved:result.saved}
},
```

## storage.clear

Clears instance storage on request. Needs storage.

To add later, append the flag only. This complete minimal object illustrates the built-in hook.

```js
// Append "storage.clear" to capabilities.
export default {
  id:"local.example",
  name:"Example",
  auth:"none",
  appLinks:[],
  capabilities:["storage.clear"],
  // No custom deletion code.
  // The host isolates each instance.
}
```
