// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0

import {abilityOf,rules} from "./requests.mjs"
import {HOST_CAPABILITIES,open,badRow,badQueue,badFormat,completeAppId} from "./cases.js"

const hooks=new Map(Object.entries({
  browse:["browseRoot","browseChildren"], search:["search"], source:["state","control"],
  queue:["queueGet"], artwork:["artworkGet"], resolve:["trackResolve"],
  "track.play":["trackPlay"], "link.open":["linkOpen"], "queue.append":["queueAppend"],
  "queue.next":["queueNext"], "queue.jump":["queueJump"], shuffle:["setShuffle"],
  repeat:["setRepeat"], "devices.list":["devicesList"], "devices.select":["devicesSelect"],
  "library.save":["librarySave"], "library.remove":["libraryRemove"], "storage.clear":[]
}))
const protocolCapabilities=new Set([...hooks.keys(),"account"])
const noRequestNeeded=new Set(["account","artwork","link.open","storage.clear"])

const devices=["devices.list","devices.select"]
const changes=["POST","PUT","PATCH","DELETE"]
function devicesPaired(s) {
  return devices.every(k=>s.capabilities.includes(k) && typeof s[hooks.get(k)[0]]==="function" &&
    s.requests?.some(r=>r.for?.includes(k) && (k==="devices.list"?r.method==="GET":changes.includes(r.method))))
}

// Requirement names are local to the SDK. Never append these to hello.
const shelves=new Map([
  ["browse.liked",["liked","song"]],["browse.playlists",["playlists","playlist"]],
  ["browse.albums",["albums","album"]],["browse.recent",["recent","song"]],
  ["browse.top.song",["top","song"]],["browse.top.artist",["top","artist"]],
  ["browse.recommended",["recommended",null]]
])
const controls=["transport.play","transport.pause","transport.next","transport.previous","transport.seek"]
const full=["account",...shelves.keys(),"search.song","search.album","search.playlist","search.artist",
  "artwork","source",...controls,"track.play","queue","queue.append","shuffle",...devices,
  "library.save","library.remove","manual.sound"]
const accepted=new Set([...full,...protocolCapabilities,"desktop.identity","transport.toggle"])
// Optional in the product does not waive a strict requirement. A citation
// is an author's declaration, never proof of provider policy or coverage.
export function requirementSummary(rows) {
  const summary={optional:[],serviceNotes:[],missing:[],pending:[],otherUnsupported:[]}
  for (const {name,status,reason} of rows) {
    if (["browse.recommended","transport.toggle"].includes(name)) summary.optional.push(name)
    if (status==="unsupported")
      summary[reason==="service_note"?"serviceNotes":"otherUnsupported"].push(name)
    else if (status==="missing" || status==="pending") summary[status].push(name)
  }
  return summary
}

export function requirementNames(value) {
  if (value==="full") return [...full]
  if (value==="full.identity") return [...full.slice(0,-1),"desktop.identity"]
  const names=value.split(",")
  if (names.some(k=>!accepted.has(k)) || new Set(names).size!==names.length)
    throw Error("Expected unique SDK requirement names or full / full.identity")
  return names
}

// A strict run exercises only the trusted author's hooks, using the same
// request guard as the ordinary cases. Never print hook data or exceptions.
export async function requirements(names,s,manifest,findings) {
  const samples=open(s,manifest)
  const pending=reason=>({status:"pending",reason})
  const missing=reason=>({status:"missing",reason})
  const unsupported=reason=>({status:"unsupported",reason})
  const covered={status:"covered_offline",reason:"sample_checked"}
  const caps=new Set(s.capabilities)
  const configured={status:"covered_offline",reason:"configuration_only"}
  let invalid=findings.some(f=>f.case==="declaration" && f.verdict==="fail" && f.code!=="hook_missing")
  try {
    const login=[s.authorize,s.token,s.device].filter(Boolean).map(url=>new URL(url).origin)
    rules(manifest.requests,manifest.scopes,manifest.network.map(n=>n.origin).filter(o=>!login.includes(o)))
  } catch { invalid=true }
  function wiring(k) {
    if (!HOST_CAPABILITIES.includes(k)) return unsupported("windows_host")
    if (!caps.has(k)) return missing("not_declared")
    if (hooks.get(k)?.some(h=>typeof s[h]!=="function")) return missing("missing_hook")
    if (devices.includes(k) && !devicesPaired(s)) return missing("device_pair")
    if (invalid) return pending("check_manifest")
    if (k!=="account" && k!=="artwork" && !s.api) return missing("missing_api")
  }
  async function probe(hook,args,mode="read") {
    const r=await samples.run(hook,...args)
    if (r.error) throw pending(r.calls.some(c=>c.denied)?"request_denied":
      r.calls.some(c=>c.scopeDenied)?"scope_denied":"hook_error")
    if (r.invented) throw pending("needs_sample")
    if (mode==="read" && !r.calls.some(c=>c.method==="GET")) throw missing("no_read")
    if (mode==="write" && !r.calls.some(c=>changes.includes(c.method))) throw missing("no_change")
    return r.result
  }
  const rows=value=>{
    const items=Array.isArray(value)?value:value?.items
    if (!Array.isArray(items) || items.some(r=>!r || badRow(r,false))) throw pending("invalid_page")
    return items
  }
  const kind=row=>row.ref!==undefined?"song":row.kind
  const playable=row=>row.playable!==false
  async function children(id,nodeKind) {
    const seen=new Set()
    let cursor=null
    for (;;) {
      const result=await probe("browseChildren",[id,cursor,nodeKind])
      const items=rows(result)
      if (items.length || !result?.next) return items
      cursor=result.next
      if (typeof cursor!=="string" || seen.has(cursor) || seen.size>=8) throw pending("invalid_page")
      seen.add(cursor)
    }
  }
  const roots=async()=>rows(await probe("browseRoot",[],"optional"))
  async function detail(row) {
    if (kind(row)==="song") return covered
    const problem=wiring("browse")
    if (problem) return problem
    const items=await children(row.id,row.kind)
    return items.some(item=>playable(item) && (kind(item)==="song" ||
      kind(row)==="artist" && kind(item)==="album"))?covered:pending("needs_detail")
  }
  async function browse(name) {
    const [role,type]=shelves.get(name)??[null,null]
    const entries=(await roots()).filter(row=>kind(row)!=="song" && playable(row) && (!role || row.role===role))
    if (!entries.length) return missing("missing_root_role")
    for (const root of entries) {
      const match=(await children(root.id)).find(r=>playable(r) && (!type || kind(r)===type))
      if (match) return detail(match)
    }
    return pending("needs_kind_sample")
  }
  async function search(name) {
    const type=name.split(".")[1]??"song"
    if (Array.isArray(s.kinds) && !s.kinds.includes(type)) return missing("kind_not_searched")
    const result=rows(await probe("search",["word",[type],null])).find(r=>kind(r)===type && playable(r))
    return result?detail(result):pending("needs_kind_sample")
  }
  // Pass through a ref actually returned by the service, never a display
  // label, an example id or the generated proxy used in the ordinary cases.
  async function reference(art) {
    const pick=list=>list.find(row=>art?typeof row.artRef==="string" && row.artRef.trim():
      kind(row)==="song" && playable(row))
    if (!wiring("search") && (!s.kinds || s.kinds.includes("song"))) {
      const item=pick(rows(await probe("search",["word",["song"],null])))
      if (item || !art) return item
    }
    if (!wiring("browse")) for (const root of await roots()) {
      if (kind(root)==="song" || !playable(root)) continue
      const items=await children(root.id)
      const item=pick(items)
      if (item) return item
      const list=items.find(r=>["playlist","album"].includes(kind(r)) && playable(r))
      if (list) {
        const song=pick(await children(list.id))
        if (song) return song
      }
    }
    if (!wiring("queue")) {
      const q=await probe("queueGet",[50])
      if (!badQueue(q)) return pick(q.items)
    }
  }
  async function device() {
    const data=await probe("devicesList",[])
    if (!Array.isArray(data?.items) || data.items.length>100 ||
        !["thisComputer","elsewhere","unknown"].includes(data.current) ||
        (data.restrictedActive!==undefined && typeof data.restrictedActive!=="boolean") ||
        (data.restrictedActive===true
          ? data.current!=="elsewhere" || data.currentId!==null
          : data.currentId==null?data.current!=="unknown":typeof data.currentId!=="string"))
      return pending("invalid_devices")
    const ids=new Set(),labels=new Set()
    for (const item of data.items) {
      const name=typeof item?.name==="string"?item.name.trim().toLowerCase():""
      if (typeof item?.id!=="string" || !/^[A-Za-z0-9_-]{1,128}$/.test(item.id) ||
          !name || name.length>128 || /[\x00-\x1f\x7f-\x9f\u202a-\u202e\u2066-\u2069]/.test(name) ||
          ids.has(item.id) || labels.has(name)) return pending("invalid_devices")
      ids.add(item.id)
      labels.add(name)
    }
    const target=data.items.find(item=>item.id!==data.currentId)
    if (!target) return pending("needs_other_device")
    await probe("devicesSelect",[target.id],"write")
    return covered
  }
  async function check(name) {
    if (typeof s.unsupported?.[name]==="string" && /^https:\/\/[^\s/?#]+(?:[/?#][^\s]*)?$/.test(s.unsupported[name]))
      return unsupported("service_note")
    if (s.auth!=="none" && s.auth!=="pkce") return unsupported("windows_auth")
    if (name==="desktop.identity") {
      const capture=manifest.capture
      if (invalid || !completeAppId(s.identity) ||
          !findings.some(f=>f.case==="app_identity" && f.verdict==="pass") ||
          !Array.isArray(capture) || capture.length!==1 || capture[0]?.identity!==s.identity ||
          !["capture","read","playback"].every(scope=>manifest.scopes?.includes(scope)))
        return missing("desktop_identity")
      return configured
    }
    if (name==="manual.sound") {
      if (invalid || !findings.some(f=>f.code==="manual_desktop" && f.verdict==="hint"))
        return missing("manual_mode")
      return configured
    }
    const k=name.startsWith("browse.")?"browse":name.startsWith("search.")?"search":
      name.startsWith("transport.")?"source":name
    const problem=wiring(k)
    if (problem) return problem
    if (k==="account") return s.auth==="pkce" && [s.api,s.authorize,s.token].every(x=>
      typeof x==="string" && x.startsWith("https://"))?configured:missing("pkce_settings")
    if (k==="browse") return browse(name)
    if (k==="search") return search(name)
    if (devices.includes(k)) return device()
    if (k==="source") {
      const state=await probe("state",[])
      if (state?.available!==true || (state.format!=null && badFormat(state.format)) || !state.track?.ref || badRow(state.track,false) ||
          !["playing","canSeek","canNext","canPrevious"].every(x=>typeof state[x]==="boolean") ||
          !["positionMs","durationMs","at"].every(x=>Number.isSafeInteger(state[x]) && state[x]>=0))
        return pending("needs_active_state")
      const actions=name==="source"?[...controls,"transport.toggle"].filter(op=>
        s.requests?.some(r=>r.for.includes(op))):[name]
      if (!actions.length) return missing("no_controls")
      for (const op of actions) {
        const action=op.split(".")[1]
        const flag={next:"canNext",previous:"canPrevious",seek:"canSeek"}[action]
        if (flag && !state[flag]) return pending("control_unavailable")
        await probe("control",action==="seek"?[action,1000]:[action],"write")
      }
      return covered
    }
    if (k==="queue") {
      const q=await probe("queueGet",[50])
      return badQueue(q) || !q.items.length?pending("needs_queue_items"):covered
    }
    if (k==="artwork") {
      const item=await reference(true)
      if (!item) return pending("needs_art_ref")
      const data=await probe("artworkGet",[item.artRef,128],"optional")
      if (typeof data?.url!=="string" || /[\\\s#]/.test(data.url) ||
          ![s.api,...s.extraOrigins??[]].some(origin=>origin && data.url.startsWith(origin+"/")))
        return pending("invalid_artwork")
      const url=new URL(data.url)
      return url.protocol==="https:" && !url.username && !url.password && !url.hash &&
        [s.api,...s.extraOrigins??[]].includes(url.origin)?covered:pending("invalid_artwork")
    }
    if (k==="shuffle" && wiring("track.play")) return missing("requires_track_play")
    const ref=k==="shuffle"?true:(await reference(false))?.ref
    if (!ref) return pending("needs_song_ref")
    const args=[ref]
    const result=await probe(hooks.get(k)[0],args,"write")
    if (k==="track.play" && result?.mode!=="started") return pending("not_started")
    if (k.startsWith("library.") && result?.saved!==(k==="library.save")) return pending("wrong_saved_state")
    return covered
  }
  const results=[]
  for (const name of names) {
    let evidence
    try { evidence=await check(name) }
    catch (error) { evidence=error?.status==="missing" || error?.status==="pending"?error:pending("invalid_sample") }
    results.push({name,...evidence})
  }
  return results
}

export function personal(s,source,findings=[]) {
  const capabilities=s.capabilities??[]
  const hostCapabilities=new Set(HOST_CAPABILITIES)
  const queueProblem=(findings??[]).find(f=>f?.case==="queue_result" &&
    ["fail","undecided"].includes(f.verdict))
  const appProblem=(findings??[]).find(f=>f?.case==="app_identity" && f.verdict==="fail")
  const identity=typeof s.identity==="string"?s.identity:""
  const identityOk=s.identity==null || typeof s.identity==="string"
  const blankIdentity=identityOk && !identity.trim()
  const linksEmpty=s.appLinks===undefined || (Array.isArray(s.appLinks) && s.appLinks.length===0)
  const captureEmpty=s.capture===undefined || (Array.isArray(s.capture) && s.capture.length===0)
  const links=Array.isArray(s.appLinks)?s.appLinks:[]
  const desktop=completeAppId(identity)
  const login=!!(s.auth==="pkce" && s.api && s.authorize && s.token)
  const wired=k=>k==="account"?login:hooks.get(k)?.every(h=>typeof s[h]==="function")===true
  const operations=new Set((s.requests??[]).flatMap(r=>Array.isArray(r?.for)?r.for:[]))
  const coveredAbilities=new Set([...operations].map(abilityOf).filter(Boolean))
  const hasRequest=k=>k==="source"
    ? operations.has("source.listen") && [...operations].some(o=>o!=="source.listen" && abilityOf(o)==="source")
    : k==="browse" ? operations.has("browse.children")
    : coveredAbilities.has(k)
  function status(k) {
    if (!capabilities.includes(k)) return "not declared"
    if (!protocolCapabilities.has(k)) return "unknown capability (unsupported by current host)"
    if (!hostCapabilities.has(k)) return "offline-only: unsupported by current host"
    if (["devices.list","devices.select"].includes(k) &&
        !devicesPaired(s)) return "requires the device pair and both request declarations"
    if (k==="account" && ["key","deviceCode"].includes(s.auth)) return "offline-only: Windows requires PKCE"
    if (!wired(k)) return k==="account"?"incomplete sign-in settings":"missing hook"
    if (!noRequestNeeded.has(k) && !hasRequest(k))
      return s.api?"missing request declaration":"offline-only: no API origin; missing request declaration"
    if (k==="queue" && queueProblem)
      return "queue_result "+queueProblem.verdict+(queueProblem.code?": "+queueProblem.code:"")
    return ""
  }
  const works=k=>status(k)===""
  const app=desktop && works("link.open") && links.some(a=>
    a.identity===s.identity && /^[a-z][a-z0-9+.-]*:\/\/[a-z0-9_-]+\/\{id\}$/.test(a.route))
  const lines=["YOURS | "+s.name+" ("+s.id+") | offline wiring only"]
  function row(label,ok,fallback,why) {
    lines.push(label+" | "+(ok?"works":fallback?"falls back ("+fallback+")":"not possible ("+why+")"))
  }
  for (const k of new Set([...capabilities,"browse","search"])) {
    const why=status(k)
    row(k==="browse"?"browse (library)":k,why==="",k==="source" && desktop && "Windows app",why)
  }
  if (!capabilities.includes("account") && s.auth!=="none")
    row("sign-in",hostCapabilities.has("account") && login,false,
      hostCapabilities.has("account")?"incomplete settings":"offline-only: unsupported by current host")
  const playback=works("source")||works("track.play")
  const manual=!appProblem && blankIdentity && linksEmpty && captureEmpty && playback
  row("listening",!appProblem && desktop && playback,
    !appProblem && (desktop?"Windows media controls and capture":manual?"manual sound target in Other Apps":false),
    appProblem?"app_identity failed"+(appProblem.code?": "+appProblem.code:""):
      "no working playback or verified Windows identity")
  row("chosen song",works("track.play"),app && "open in app after a press",
    "no track.play or verified app route configured")

  const endpoints=new Set([s.api,s.authorize,s.token,s.device,...s.extraOrigins??[],
    ...s.endpoints??[],...(s.requests??[]).map(r=>r.url?.split("?")[0])].filter(Boolean))
  // Older services may have no inventory. Only literal calls can be inferred.
  for (const [,path] of source.matchAll(/\bcall\s*\(\s*["']([^"']+)["']\s*(?=[,)])/g))
    endpoints.add(path)
  const scopes=s.scopes?.split(/\s+/).filter(Boolean)??[]
  for (const [kind,values] of [["endpoints",endpoints],["scopes",scopes]]) {
    const missing=[...values].filter(v=>!/^https:\/\/[^/\s]+\/\S*/.test(s.documents?.[v]??""))
    lines.push("unconfirmed "+kind+" | "+(missing.join(", ")||"none listed without a citation"))
  }
  const bare=[...new Set(capabilities)].filter(k=>protocolCapabilities.has(k) &&
    !noRequestNeeded.has(k) && !hasRequest(k))
  lines.push("no request declared | "+(bare.join(", ")||"none")+(bare.length?" (Fidenne refuses their calls)":""))
  return lines.join("\n")+"\n"
}
