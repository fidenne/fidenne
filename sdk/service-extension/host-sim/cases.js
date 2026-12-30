// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
// Named checks of one service with invented answers. Plain JavaScript: Node and
// the isolated runner load this same file. A finding holds fixed words and small
// numbers only. The words for a person are in rules.json.
export const CASES=["declaration","app_identity","links","runner_names","play_lists","open_rows","more_abilities","queue_result"]
// The abilities the host installs today. Keep this equal to _supported in
// apps/flutter/fidenne_ext_host/lib/install.dart.
export const HOST_CAPABILITIES=["browse","search","source","account","artwork","queue",
  "track.play","shuffle","queue.append","library.save","library.remove","devices.list","devices.select"]
const CAPABILITIES=["source","track.play","browse","search","resolve","artwork","queue","account",
  "queue.append","queue.next","queue.jump","shuffle","repeat","devices.list","devices.select",
  "link.open","library.save","library.remove","storage.clear"]
// The runner has the language and setTimeout, nothing of a browser or of Node.
export const ABSENT=["URL","URLSearchParams","TextEncoder","TextDecoder","Buffer","process","console","require",
  "structuredClone","atob","btoa","fetch","crypto","Headers","Request","Response","AbortController",
  "setInterval","setImmediate","Intl","window","document","localStorage"]
const FAULTS=["unknown_method","invalid_params","scope_denied","not_found","busy","cancelled","host_denied","rate_limited","internal"]
const REASONS=["region","subscription","removed","restricted","unavailable","protected","app_exclusive"]
const KINDS=["song","album","artist","playlist"], NODES=["album","artist","playlist","folder"]
const ROLES=["liked","playlists","albums","recent","top","recommended","other"]
const HOOKS={browse:"browseChildren",search:"search",artwork:"artworkGet",queue:"queueGet","track.play":"trackPlay",
  resolve:"trackResolve","link.open":"linkOpen","queue.append":"queueAppend","queue.next":"queueNext",
  "queue.jump":"queueJump",shuffle:"setShuffle",repeat:"setRepeat","devices.list":"devicesList",
  "devices.select":"devicesSelect","library.save":"librarySave","library.remove":"libraryRemove",source:"state"}
const METHODS={browse:"browse.children",search:"search",artwork:"artwork.get",queue:"queue.get",source:"source.state",
  shuffle:"shuffle.set",repeat:"repeat.set",resolve:"track.resolve"}
// Mirrors the Windows host's _completeAumid. A match is a shape check only.
const IDENTITY=/^[a-z0-9][a-z0-9.-]{2,49}_[a-hjkmnp-tv-z0-9]{13}![a-z][a-z0-9._-]{0,63}$/i
export const completeAppId=value=>typeof value==="string" && IDENTITY.test(value)
const ROUTE=/^[a-z][a-z0-9+.-]*:\/\/[a-z0-9_-]+\/\{id\}$/

// Match the Windows manifest's identifier, display labels and numeric version.
function validLabel(value) {
  return typeof value==="string" && value.length>=1 && value.length<=80 &&
    value.trim()===value && !value.toLowerCase().includes("fidenne") &&
    !/[\p{Cc}\p{Cf}\u2028\u2029\u2065]/u.test(value)
}
function validVersion(value) {
  return typeof value==="string" && value.length<=4096 && /^[0-9]+\.[0-9]+\.[0-9]+$/.test(value) &&
    value.split(".").every(part=>Number.isSafeInteger(Number(part)))
}

// The declaration that belongs to a service.
export function declare(s,capabilities=s.capabilities,abilityOf) {
  const {id,name,version="1.0.0",publisher="Example"}=s
  if (typeof id!=="string" || !/^[a-z0-9_-][a-z0-9_.-]{0,63}$/.test(id) ||
      id.endsWith(".") || id.includes("fidenne"))
    throw Object.assign(new Error("Invalid service id"),{field:"id"})
  if (!validLabel(name)) throw Object.assign(new Error("Invalid service name"),{field:"name"})
  if (!validVersion(version)) throw Object.assign(new Error("Invalid service version"),{field:"version"})
  if (!validLabel(publisher)) throw Object.assign(new Error("Invalid publisher"),{field:"publisher"})
  const registrationUrl=s.registrationUrl, registrationHint=s.registrationHint
  if (registrationUrl!==undefined || registrationHint!==undefined) {
    if (s.auth!=="pkce") {
      const field=registrationUrl!==undefined?"registrationUrl":"registrationHint"
      throw Object.assign(new Error("Invalid "+field+": only pkce auth may declare registration details"),{field})
    }
    if (registrationUrl!==undefined && !validRegistrationUrl(registrationUrl))
      throw Object.assign(new Error("Invalid registrationUrl: use a canonical https developer setup page"),{field:"registrationUrl"})
    if (registrationHint!==undefined && registrationUrl===undefined)
      throw Object.assign(new Error("Invalid registrationHint: registrationUrl is required with it"),{field:"registrationHint"})
    if (registrationHint!==undefined && !validRegistrationHint(registrationHint))
      throw Object.assign(new Error("Invalid registrationHint: use brief plain display text without links"),{field:"registrationHint"})
  }
  const oauth=["pkce","deviceCode"].includes(s.auth), scopes=new Set()
  const identity=completeAppId(s.identity)
  const origins=[...new Set([s.api,...s.extraOrigins??[],s.authorize,s.token,s.device].filter(Boolean).map(originOf))]
  for (const k of capabilities)
    scopes.add(({"queue.append":"queue","queue.jump":"queue","queue.next":"queue",
      "library.save":"library","library.remove":"library","devices.select":"device",
      "track.play":"playback",shuffle:"playback",repeat:"playback","link.open":"open",
      artwork:"artwork","storage.clear":"storage"})[k]??"read")
  if (identity) for (const k of ["capture","read","playback"]) scopes.add(k)
  if (capabilities.includes("source")) scopes.add("playback")
  if (oauth) scopes.add("settings")
  const out={
    protocol:1,id,name,version,publisher,kind:"script",
    entry:"main.js",minApp:"0.2.0",appLinks:s.appLinks??[],scopes:[...scopes],
    network:origins.map(origin=>({origin,purpose:"Approved service requests"})),
    requests:(s.requests??[]).map(r=>({...r,for:r.for.filter(o=>!abilityOf||capabilities.includes(abilityOf(o))),
      url:r.url.startsWith("/")?s.api+r.url:r.url})).filter(r=>r.for.length),
    capture:identity?[{identity:s.identity}]:[],
    settings:oauth?[{key:"clientId",type:"string",label:"Your client ID",required:true}]:[],
    notice:"Experimental desktop integration."
  }
  if (s.auth!=="none") out.auth={type:s.auth,origins:[s.api],scopes:[],
    ...(oauth?{clientIdSetting:"clientId",scopes:s.scopes.split(" "),tokenUrl:s.token,
      ...(s.auth==="pkce"?{authorizeUrl:s.authorize,
        ...(registrationUrl!==undefined?{registrationUrl}:{}),
        ...(registrationHint!==undefined?{registrationHint}:{})}:{deviceUrl:s.device})}:{})}
  return out
}
function originOf(url) {
  const m=/^(https:\/\/[^/?#]+)/.exec(url)
  if (!m) throw Error("https")
  return m[1].replace(/:443$/,"")
}

// An invented answer that has every field. It counts as a list of two, as text and as a number.
const standins=new WeakSet()
let serial=0
export function standin() {
  const token="id"+(++serial), fields=new Map()
  let list
  const rows=()=>list??=[standin(),standin()]
  const proxy=new Proxy([],{has:()=>true,get(_,key) {
    if (key==="then") return undefined
    if (key===Symbol.toPrimitive) return hint=>hint==="number"?1:token
    if (key===Symbol.iterator) return ()=>rows()[Symbol.iterator]()
    if (typeof key==="symbol") return undefined
    if (["toString","toJSON","valueOf"].includes(key)) return ()=>token
    if (key==="length") return 2
    if (/^\d+$/.test(key)) return rows()[key]
    if (key!=="constructor" && typeof Array.prototype[key]==="function") return (...a)=>rows()[key](...a)
    if (typeof String.prototype[key]==="function") return (...a)=>token[key](...a)
    if (!fields.has(key)) fields.set(key,standin())
    return fields.get(key)
  }})
  standins.add(proxy)
  return proxy
}

const bare=id=>String(id).split(/[:/]/).pop()
const copy=x=>JSON.parse(JSON.stringify(x))
const lineOf=e=>{
  const n=Number(/services\/yours\.js:(\d+)/.exec(String(e?.stack??""))?.[1])
  return n>0 && n<100000?n:undefined
}
function matchSample(samples,method,path) {
  const clean=x=>x.replace(/^https:\/\/[^/]+/,"").split("?")[0].split("/")
  const parts=clean(String(path))
  for (const [key,value] of Object.entries(samples??{})) {
    const m=/^(?:([A-Z]+) )?(\S+)$/.exec(key)
    if (!m || (m[1]??"GET")!==method) continue
    const want=clean(m[2])
    if (want.length===parts.length && want.every((w,i)=>w===parts[i] || /^\{\w+\}$/.test(w))) return [key,value]
  }
}
function sampleFor(samples,method,path) {
  const match=matchSample(samples,method,path)
  return match?copy(match[1]):undefined
}

// A declared request check, the same one the app and the host simulator use.
// It lives here so the isolated runner needs this single file only; requests.mjs
// re-exports it for the host simulator and its cases.
const requestMark=/\{([A-Za-z]+)\}/, requestPlain=/^[A-Za-z0-9_-]{1,128}$/
const repeatStates={off:"off",all:"context",one:"track"}
const requestValue=(name,given)=>name==="repeatState"
  ? (typeof given.value==="string" && Object.hasOwn(repeatStates,given.value) ? repeatStates[given.value] : undefined)
  : given[name]
const requestCut=url=>{ const i=url.indexOf("?"); return i<0?[url]:[url.slice(0,i),url.slice(i+1)] }
// Canonical absolute https address without the URL global: the isolated runner
// has no URL or Node names. Origin follows the protocol's https() and
// validHost(): lowercase DNS name with a dot, no local/internal TLD, no
// numeric or hex-like last label, bounded labels, and a canonical port in
// 1..65535 that is not the default 443. Dot path segments differ from Uri.
function validHost(host) {
  if (typeof host!=="string" || !host.includes(".") || host.length>253 || host.includes("%"))
    return false
  const parts=host.split("."), last=parts[parts.length-1]
  if (["local","localhost","internal","lan","home","arpa"].includes(last)) return false
  if (/^(?:[0-9]+|0x[0-9a-f]+)$/i.test(last)) return false
  return parts.every(s=>s.length>0 && s.length<=63 &&
    /^[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?$/.test(s))
}
const registrationHintBad=/[\x00-\x1f\x7f-\x9f\u061c\u200b-\u200f\u2028-\u202e\u2060-\u206f\ufeff]/
const registrationPath=/^(?:\/(?:[A-Za-z0-9_-]+\/)*[A-Za-z0-9_-]+)?\/?$/
export function validRegistrationUrl(value) {
  if (typeof value!=="string" || value.length>512 || !value.startsWith("https://")) return false
  const slash=value.indexOf("/",8), host=slash<0?value.slice(8):value.slice(8,slash)
  const path=slash<0?"":value.slice(slash)
  if (!host || host!==host.toLowerCase() || !validHost(host) ||
      host.split(".").some(s=>s.startsWith("xn--"))) return false
  return registrationPath.test(path)
}
export function validRegistrationHint(value) {
  return typeof value==="string" && value.length>=1 && value.length<=80 &&
    value.trim()===value && !value.toLowerCase().includes("fidenne") &&
    !registrationHintBad.test(value) && !/[:/\\@<>]/.test(value)
}
function requestCanonical(url) {
  if (typeof url!=="string" || /[\x00-\x20\x7f]/.test(url) || url.includes("\\")) return false
  const m=/^https:\/\/([^/?#]*)(\/[^?#]*)(?:\?([^?#]*))?$/.exec(url)
  if (!m || !m[1]) return false
  const authority=m[1], at=authority.lastIndexOf(":")
  let host=authority
  if (at>=0) {
    host=authority.slice(0,at)
    const port=authority.slice(at+1)
    if (!/^[1-9][0-9]*$/.test(port)) return false
    const n=Number(port)
    if (n<1 || n>65535 || n===443 || String(n)!==port) return false
  }
  if (!validHost(host) || host!==host.toLowerCase()) return false
  if (m[2].split("/").some(x=>x==="."||x==="..")) return false
  return !/["<>`^{}|]/.test(m[2]) && !(m[3]!==undefined && /["<>`^{}|]/.test(m[3]))
}
export function allowed(list,operation,given,request) {
  if (operation==="track.play" && Object.hasOwn(given,"position") &&
      (!Number.isSafeInteger(given.position) || given.position<0)) return false
  return list.some(r=>matches(r,operation,given,request))
}
function matches(r,operation,given,{method,url,headers={},body}) {
  if (!r.for.includes(operation) || r.method!==method || !requestCanonical(url)) return false
  const change=!READ_METHODS.includes(method)
  const fits=(want,sent,query)=>{
    const m=requestMark.exec(want)
    if (!m) return want===sent
    const before=want.slice(0,m.index), after=want.slice(m.index+m[0].length)
    if (sent.length<before.length+after.length || !sent.startsWith(before) || !sent.endsWith(after)) return false
    const text=sent.slice(before.length,sent.length-after.length), value=requestValue(m[1],given)
    if (m[1]==="repeatState" && (typeof value!=="string" || !change)) return false
    if (["number","boolean"].includes(typeof value)) return text===String(value)
    if (typeof value==="string" && change) return requestPlain.test(value) && text===value
    if (typeof value!=="string" && m[1]!=="any") return false
    let plain
    try { plain=decodeURIComponent(query?text.replaceAll("+"," "):text) } catch { return false }
    if (/[\x00-\x1f\x7f]/.test(plain) || text.includes(";") ||
        !query && (/[/\\%?#]/.test(plain) || /^\.*$/.test(plain))) return false
    return m[1]==="any" || plain===value
  }
  const [path,query]=requestCut(r.url), [sentPath,sentQuery]=requestCut(url)
  const want=path.split("/"), sent=sentPath.split("/")
  if (want.length!==sent.length || !want.every((x,i)=>fits(x,sent[i],false))) return false
  const parts=new Map()
  for (const part of sentQuery?.split("&")??[]) {
    const at=part.indexOf("="), key=part.slice(0,at)
    if (at<1 || parts.has(key)) return false
    parts.set(key,part.slice(at+1))
  }
  for (const part of query?.split("&")??[]) {
    const at=part.indexOf("="), key=part.slice(0,at), value=part.slice(at+1)
    if (!parts.has(key)) {
      const name=requestMark.exec(value)?.[1]
      if (change || !name || name!=="any" && given[name]!=null) return false
    } else if (!fits(value,parts.get(key),true)) return false
    parts.delete(key)
  }
  if (parts.size) return false
  if (!Object.hasOwn(r,"body")) return body===undefined || body===null
  if (typeof body!=="string" || (headers["content-type"]??"application/json")!=="application/json") return false
  try { return same(fill(r.body,given),JSON.parse(body)) } catch { return false }
}
function fill(want,given) {
  const plain=v=>{ if (!(typeof v==="string" && requestPlain.test(v))) throw Error(); return v }
  if (Array.isArray(want)) return want.flatMap(x=>typeof x==="string" && x.includes("{following}")
    ? given.following.map(ref=>x.replace("{following}",plain(ref))) : [fill(x,given)])
  if (want && typeof want==="object")
    return Object.fromEntries(Object.entries(want).map(([k,v])=>[k,fill(v,given)]))
  const m=typeof want==="string" && requestMark.exec(want)
  if (!m) return want
  const value=requestValue(m[1],given)
  if (!["number","boolean","string"].includes(typeof value)) throw Error()
  if (typeof value==="string") plain(value)
  return m[0]===want?value:want.replace(m[0],String(value))
}
function same(a,b) {
  if (Array.isArray(a)) return Array.isArray(b) && a.length===b.length && a.every((x,i)=>same(x,b[i]))
  if (a && typeof a==="object") return !!b && typeof b==="object" && !Array.isArray(b) &&
    Object.keys(a).length===Object.keys(b).length && Object.keys(a).every(k=>Object.hasOwn(b,k) && same(a[k],b[k]))
  return a===b
}

// A hook call binds the operation and arguments the host received. Requests
// its call() makes must fit a declared row for that same operation and those
// same values, as on the real host. A matching sample never turns a denied
// outgoing request into a pass.
const BOUND={
  browseRoot:["browse.root"],
  browseChildren:["browse.children","nodeId","cursor","kind"],
  search:["search","query","kinds","cursor"],
  queueGet:["queue.get","limit"],
  artworkGet:["artwork.get","artRef","size"],
  trackPlay:["track.play","trackRef","contextRef","position","following","occurrenceKey"],
  trackResolve:["track.resolve","trackRef"],
  queueAppend:["queue.append","trackRef"],
  queueNext:["queue.next","trackRef"],
  queueJump:["queue.jump","revision","position"],
  setShuffle:["shuffle.set","value"],
  setRepeat:["repeat.set","value"],
  devicesList:["devices.list"],
  devicesSelect:["devices.select","id"],
  librarySave:["library.save","trackRef"],
  libraryRemove:["library.remove","trackRef"],
  linkOpen:["link.open","ref"],
  state:["source.listen"],
}
const REQUEST_METHODS=["GET","HEAD","POST","PUT","PATCH","DELETE"], READ_METHODS=["GET","HEAD"]
function binding(hook,args) {
  if (hook==="control") {
    const [action,position]=args
    const operation=action==="yield"?"source.yield":action==="seek"?"transport.seek":"transport."+action
    return {operation,given:action==="seek"?{positionMs:position}:{}}
  }
  const [operation,...names]=BOUND[hook]??["transport."+hook]
  return {operation,given:Object.fromEntries(names.map((name,i)=>[name,args[i]]).filter(([,v])=>v!=null))}
}
function declaredRequests(service,manifest) {
  let rows
  if (manifest) rows=Array.isArray(manifest.requests)?manifest.requests:[]
  else try { rows=declare(service).requests } catch { rows=[] }
  if (!Array.isArray(rows)) return []
  return rows.map(r=>r && typeof r==="object" && !Array.isArray(r) &&
    typeof r.url==="string" && r.url.startsWith("/") && typeof service.api==="string" && service.api
    ? {...r,url:service.api+r.url} : r)
}
export function open(service,manifest) {
  const log=[], declared=declaredRequests(service,manifest)
  let answered="", active=null
  const deny=()=>Object.assign(new Error("not a declared request"),{code:"host_denied",undeclared:true})
  async function call(path,{method="GET",headers={},body,scope}={}) {
    const entry={path:String(path),method,body:body===undefined?"":String(body),line:lineOf(new Error())}
    log.push(entry)
    // Same service-side scope gate as template/main.js, before reading
    // any sample. A hook catching the rejection cannot claim the request.
    if (scope && !(typeof service.scopes==="string" && service.scopes.split(" ").includes(scope))) {
      entry.scopeDenied=true
      throw Object.assign(new Error("scope not declared"),{code:"scope_denied"})
    }
    const absolute=entry.path.startsWith("/")?String(service.api??"")+entry.path:entry.path
    const change=!READ_METHODS.includes(method)
    let ok=false
    if (active && typeof service.api==="string" && service.api &&
        absolute.startsWith(service.api+"/") && !/[\\\s#]/.test(absolute) &&
        REQUEST_METHODS.includes(method) && !(READ_METHODS.includes(method) && body!==undefined) &&
        headers && typeof headers==="object" && !Array.isArray(headers) &&
        Object.entries(headers).every(([k,v])=>["accept","content-type"].includes(k) &&
          ["application/json","text/plain"].includes(v))) {
      try { ok=allowed(declared,active.operation,active.given,{method,url:absolute,headers,body}) }
      catch { ok=false }
    }
    if (!ok || change && active.changed) {
      entry.denied=true
      throw deny()
    }
    active.changed||=change
    const sample=sampleFor(service.samples,method,entry.path)
    if (sample!==undefined) { answered+=JSON.stringify(sample); return sample }
    entry.invented=true
    return standin()
  }
  // Runs a hook and says whether an invented answer was involved.
  async function run(hook,...args) {
    const from=log.length
    active={...binding(hook,args),changed:false}
    let result,error
    try { result=await service[hook](call,...args) } catch (e) { error=e ?? new Error() }
    finally { active=null }
    const calls=log.slice(from), denied=calls.find(c=>c.denied)
    if (denied) error=Object.assign(deny(),{line:denied.line})
    else if (calls.some(c=>c.scopeDenied)) error=Object.assign(new Error("scope not declared"),{code:"scope_denied"})
    return {result,error,calls,invented:calls.find(c=>c.invented)}
  }
  return {run,answered:()=>answered}
}

// A failed run in the words of a finding.
function trouble(r,method,more={}) {
  const e=r.error, name=/^'?(\w+)'? is not defined/.exec(String(e?.message??""))?.[1]
  if (ABSENT.includes(name)) return ["fail","runner_name_missing",{method,field:name,line:lineOf(e),...more}]
  // The simulator itself refused an undeclared outgoing request. A mocked
  // answer never excuses it: the real host stops the request before the wire.
  if (e?.code==="host_denied" && e?.undeclared)
    return ["fail","answered_error",{method,got:"host_denied",line:Number.isSafeInteger(e.line)?e.line:lineOf(e),...more}]
  if (r.calls?.some(c=>c.scopeDenied)) return ["fail","answered_error",{method,got:"scope_denied",...more}]
  // After an invented answer a failure may be the fault of the answer.
  if (r.invented) return ["undecided","needs_sample",{method,line:r.invented.line,...more}]
  if (FAULTS.includes(e?.code)) return ["fail","answered_error",{method,got:e.code,line:lineOf(e),...more}]
  const thrown=["TypeError","ReferenceError","RangeError","SyntaxError"].includes(e?.name)?e.name:"Error"
  return ["fail","threw",{method,thrown,line:lineOf(e),...more}]
}

// The rows of one page, or the finding that stops the case.
async function page(s,hook,args,method,more,seen=new Set()) {
  const r=await s.run(hook,...args)
  if (r.error) return {stop:trouble(r,method,more)}
  const items=Array.isArray(r.result)?r.result:r.result?.items
  if (!Array.isArray(items)) return {stop:["fail","row_incomplete",{method,field:"items",expected:"array",got:typeOf(items),...more}]}
  // Direct pass-through hooks return the simulator's array proxy. Only
  // these placeholders lack evidence. Real array rows still fail badRow.
  const rows=Array.from(items).filter(x=>x!=null)
  if (r.invented && rows.length && rows.every(row=>standins.has(row)))
    return {stop:["undecided","needs_sample",{method,line:r.invented.line,...more}]}
  const next=r.result?.next
  if (hook==="browseChildren" && !rows.length && !r.invented && typeof next==="string" && next) {
    if (seen.has(next) || seen.size>=8)
      return {stop:["undecided","no_rows",{method,...more}]}
    seen.add(next)
    return page(s,hook,[args[0],next,args[2]],method,more,seen)
  }
  return {items:rows,calls:r.calls,invented:r.invented}
}
const typeOf=x=>x===undefined?"missing":x===null?"null":Array.isArray(x)?"array":
  Number.isSafeInteger(x)?"integer":typeof x==="function"?"other":typeof x
export function badRow(x,invented) {
  if (!x || Array.isArray(x) || typeof x!=="object")
    return {field:"items",expected:"object",got:typeOf(x)}
  const song=x.ref!==undefined
  const need=song?["ref","title","artist","album"]:["id","kind","title"]
  for (const field of need) {
    const value=x[field]
    if (value===undefined || value===null) return {field,expected:"string",got:typeOf(value)}
    if (invented) continue // An invented answer has no types.
    const bad=textBad(value)
    if (bad) return {field,...bad}
    if (["ref","id","title"].includes(field) && !value.trim()) return {field,expected:"string",got:"empty"}
  }
  if (!song && !NODES.includes(String(x.kind))) return {field:"kind",expected:"kind",got:"other"}
  if (invented) return
  if (song) return badQueueTrack(x)
  if (present(x,"count") && (!Number.isSafeInteger(x.count) || x.count<0))
    return {field:"count",expected:"integer",got:typeOf(x.count)}
  if (x.role!=null && !ROLES.includes(x.role)) return {field:"role",expected:"role",got:"other"}
  if (x.revision!=null && opaqueBad(x.revision)) return {field:"revision",...opaqueBad(x.revision)}
  for (const field of ["subtitle","artRef"]) if (x[field]!=null && textBad(x[field]))
    return {field,...textBad(x[field])}
  return badAvailability(x)
}
const roleOf=x=>ROLES.includes(x?.role)?x.role:ROLES.includes(x?.id)?x.id:"other"
const kindOf=x=>x.ref!==undefined?"song":NODES.includes(String(x.kind))?String(x.kind):"other"
const present=(o,k)=>Object.hasOwn(o,k)&&o[k]!==undefined
const textBad=v=>{
  if (typeof v!=="string") return {expected:"string",got:typeOf(v)}
  if (v.length>4096) return {expected:"string",got:"other"}
}
const opaqueBad=v=>{
  if (typeof v!=="string") return {expected:"string",got:typeOf(v)}
  if (v.length>4096 || /[\r\n]/.test(v)) return {expected:"string",got:"other"}
  if (!v.trim()) return {expected:"string",got:"empty"}
}
export function badFormat(v) {
  if (v===null || typeof v!=="object" || Array.isArray(v))
    return {field:"format",expected:"object",got:typeOf(v)}
  for (const k of ["sampleRateHz","bits"]) if (present(v,k)) {
    const x=v[k]
    if (typeof x!=="number" || !Number.isSafeInteger(x))
      return {field:"format",expected:"integer",got:typeOf(x)}
    if (x<=0) return {field:"format",expected:"integer",got:"other"}
  }
  if (present(v,"codec")) {
    const bad=opaqueBad(v.codec)
    if (bad) return {field:"format",...bad}
  }
}
function badQueueTrack(x) {
  if (x===null || typeof x!=="object" || Array.isArray(x))
    return {field:"items",expected:"object",got:typeOf(x)}
  for (const f of ["ref","title","artist","album"]) {
    if (!present(x,f)) return {field:f,expected:"string",got:"missing"}
    const bad=textBad(x[f])
    if (bad) return {field:f,...bad}
  }
  if (present(x,"contextPosition")) {
    if (!Number.isSafeInteger(x.contextPosition) || x.contextPosition<0)
      return {field:"contextPosition",expected:"integer",got:typeOf(x.contextPosition)}
    if (typeof x.occurrenceKey!=="string" || !/^[a-zA-Z0-9_-]{1,128}$/.test(x.occurrenceKey))
      return {field:"occurrenceKey",expected:"string",got:"other"}
  }
  if (present(x,"explicit") && typeof x.explicit!=="boolean")
    return {field:"explicit",expected:"boolean",got:typeOf(x.explicit)}
  for (const f of ["isrc","occurrenceKey"]) if (present(x,f) && x[f]!==null) {
    const bad=opaqueBad(x[f])
    if (bad) return {field:f,...bad}
  }
  if (present(x,"format")) {
    const bad=badFormat(x.format)
    if (bad) return bad
  }
  if (present(x,"durationMs") && (!Number.isSafeInteger(x.durationMs) || x.durationMs<0))
    return {field:"durationMs",expected:"integer",got:typeOf(x.durationMs)==="integer"?"other":typeOf(x.durationMs)}
  if (present(x,"artRef") && x.artRef!==null) {
    const bad=textBad(x.artRef)
    if (bad) return {field:"artRef",...bad}
  }
  return badAvailability(x)
}
function badAvailability(x) {
  if (present(x,"playable") && typeof x.playable!=="boolean")
    return {field:"playable",expected:"boolean",got:typeOf(x.playable)}
  if (x.playable===false) {
    if (!present(x,"reason") || typeof x.reason!=="string" || !REASONS.includes(x.reason))
      return {field:"reason",expected:"string",got:!present(x,"reason")?"missing":
        typeof x.reason!=="string"?typeOf(x.reason):"other"}
  } else if (present(x,"reason"))
    return {field:"reason",expected:"missing",got:typeOf(x.reason)}
}
export function badQueue(r) {
  if (r===null || typeof r!=="object" || Array.isArray(r))
    return {field:"result",expected:"object",got:typeOf(r)}
  if (r.currentRef!=null && opaqueBad(r.currentRef))
    return {field:"currentRef",...opaqueBad(r.currentRef)}
  if (present(r,"complete") && r.complete!==null && typeof r.complete!=="boolean")
    return {field:"complete",expected:"boolean",got:typeOf(r.complete)}
  if (present(r,"revision") && r.revision!==null) {
    const bad=opaqueBad(r.revision)
    if (bad) return {field:"revision",...bad}
  }
  if (!present(r,"items") || !Array.isArray(r.items))
    return {field:"items",expected:"array",got:typeOf(r.items)}
  if (r.items.length>50) return {field:"items",expected:"array",got:"other"}
  for (const item of r.items) {
    const bad=badQueueTrack(item)
    if (bad) return bad
  }
  if (present(r,"source") && r.source!==null) {
    const bad=textBad(r.source)
    if (bad) return {field:"source",...bad}
  }
}
function emptyQueueSample(value) {
  if (!value || typeof value!=="object" || Array.isArray(value)) return
  if (!Object.hasOwn(value,"currently_playing") || !Array.isArray(value.queue)) return
  const out=copy(value)
  // Empty upcoming items do not imply the current track disappeared.
  out.queue=[]
  return out
}

const all={
  declaration({service,manifest}) {
    const rows=[]
    for (const k of service.capabilities??[]) if (HOOKS[k] && typeof service[HOOKS[k]]!=="function")
      rows.push(["fail","hook_missing",{capability:k}])
    let want
    try { want=declare(service) } catch (error) {
      const key=error?.field
      if (["id","name","version","publisher"].includes(key))
        return [...rows,["fail","declaration_differs",{field:key}]]
      const field=key==="registrationUrl" || key==="registrationHint" ? key : "api"
      return [...rows,["fail","service_settings",{field}]]
    }
    const text=x=>{
      if (x===null || typeof x==="string" || typeof x==="boolean" || Number.isFinite(x))
        return JSON.stringify(x)
      if (Array.isArray(x)) return "["+Array.from(x,text).join(",")+"]"
      if (typeof x!=="object") throw new TypeError("Non-JSON declaration value")
      return "{"+Object.keys(x).sort().map(k=>JSON.stringify(k)+":"+text(x[k])).join(",")+"}"
    }
    // Older kits ask authors to edit the generated metadata manually. Match
    // explicit author fields exactly and still validate manual values.
    if (!validVersion(manifest?.version) || service.version!==undefined && want.version!==manifest.version)
      rows.push(["fail","declaration_differs",{field:"version"}])
    if (manifest?.publisher!==undefined && !validLabel(manifest.publisher) ||
        service.publisher!==undefined && want.publisher!==manifest?.publisher)
      rows.push(["fail","declaration_differs",{field:"publisher"}])
    for (const field of ["protocol","kind","entry","id","name","scopes","network","requests","capture","appLinks","settings","auth"]) {
      const left=want[field], right=manifest?.[field]
      const strip=x=>field==="network"?x?.map?.(n=>n?.origin):field==="settings"?x?.map?.(n=>n?.key):x
      const none=x=>x===undefined || Array.isArray(x) && !x.length
      if (none(left) && none(right)) continue
      try {
        if (text(strip(left))===text(strip(right))) continue
      } catch { /* Invalid declarations never match, even on both sides. */ }
      rows.push(["fail","declaration_differs",{field}])
    }
    return rows
  },
  app_identity({service:s,manifest}) {
    const invalidLinks=s.appLinks!=null && !Array.isArray(s.appLinks)
    const links=Array.isArray(s.appLinks)?s.appLinks:[]
    const blank=s.identity==null || typeof s.identity==="string" && !s.identity.trim()
    if (blank) {
      // Manual mode needs no service or manifest capture/link declaration at all.
      const empty=x=>x===undefined || Array.isArray(x) && !x.length
      const manual=empty(s.appLinks) && empty(s.capture) &&
        empty(manifest?.appLinks) && empty(manifest?.capture)
      return manual? [["hint","manual_desktop",{}]] : [["fail","identity_missing",{}]]
    }
    const rows=[]
    const trimmed=typeof s.identity==="string"?s.identity.trim():""
    const invalid=!!trimmed && (/[\\/]/.test(s.identity)||/\.exe$/i.test(trimmed))
    if (typeof s.identity!=="string")
      rows.push(["fail","identity_incomplete",{expected:"package_and_app",got:"other"}])
    else if (!completeAppId(s.identity))
      rows.push(["fail","identity_incomplete",{expected:"package_and_app",got:
        invalid || s.identity.includes("!")?"other":
        /_[a-z0-9]{13}$/.test(s.identity)?"family_only":"name_only"}])
    if (invalidLinks || links.some(x=>!x || typeof x!=="object" ||
        typeof x.route!=="string" || !ROUTE.test(x.route)))
      rows.push(["fail","route_form",{field:"route"}])
    if (links.some(x=>x?.identity!==s.identity)) rows.push(["fail","identity_differs",{field:"appLinks"}])
    return rows
  },
  async links({service:s,create}) {
    if (!s.capabilities.includes("link.open")) return [["skipped","not_declared",{capability:"link.open"}]]
    if ((s.appLinks??[]).some(x=>!ROUTE.test(x.route))) return [["fail","route_form",{field:"route"}]]
    const before=globalThis.fidenne
    globalThis.fidenne={account:"sample",fetch:async()=>({status:200,body:"{}"})}
    try { await create(s).linkOpen("abc123") }
    catch (e) { return [["fail",e?.code==="host_denied"?"link_not_in_routes":"answered_error",{method:"link.open",got:FAULTS.includes(e?.code)?e.code:"internal"}]] }
    finally { globalThis.fidenne=before }
    if (!HOST_CAPABILITIES.includes("link.open"))
      return [["skipped","host_unsupported",{capability:"link.open"}]]
    return []
  },
  async runner_names({service:s,source="",manifest}) {
    // Written names first: an invented answer does not reach every line.
    const text=source.replace(/\/\*[\s\S]*?\*\/|(^|[^:])\/\/.*$|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'/gm,(_,k)=>(k??"")+" ")
    const used=new Set(ABSENT.filter(name=>
      new RegExp("(?<![.\\w$])"+name+"\\s*[.(]").test(text) &&
      !new RegExp("\\b(?:const|let|var|function|class)\\s+"+name+"\\b").test(text))), old=new Map()
    for (const name of ABSENT) {
      const d=Object.getOwnPropertyDescriptor(globalThis,name)
      if (!d || !d.configurable) continue
      const value=globalThis[name]
      old.set(name,d)
      Object.defineProperty(globalThis,name,{configurable:true,get() {
        // Node itself reads some of these. Only the service's own file counts.
        if (/services\/yours\.js/.test(new Error().stack)) used.add(name)
        return value
      },set(){}})
    }
    try {
      const x=open(s,manifest), ref="abc123"
      for (const [hook,...args] of [["browseRoot"],["browseChildren","liked",null],["search","word",KINDS,null],
        ["state"],["artworkGet",'[{"url":"'+s.api+'/x","width":9}]',128],["queueGet",10],["trackPlay",ref,null,null,[ref]],
        ["trackPlay",ref,"list",0,null],["trackResolve",ref],["queueAppend",ref],["queueNext",ref],["queueJump","1",0],
        ["setShuffle",true],["setRepeat","all"],["devicesList"],["devicesSelect","one"],["linkOpen",ref],
        ["librarySave",ref],["libraryRemove",ref],
        ...["play","pause","toggle","next","previous","seek"].map(k=>["control",k,1000])]) {
        if (typeof s[hook]!=="function") continue
        const r=await x.run(hook,...args)
        const [,code,more]=r.error?trouble(r,undefined):[]
        if (code==="runner_name_missing") used.add(more.field)
      }
    } finally { for (const [name,d] of old) Object.defineProperty(globalThis,name,d) }
    return [...used].map(field=>["fail","runner_name_missing",{field}])
  },
  async play_lists({service:s,manifest}) {
    for (const k of ["browse","track.play"]) if (!s.capabilities.includes(k)) return [["skipped","not_declared",{capability:k}]]
    const x=open(s,manifest), top=await page(x,"browseRoot",[],"browse.root")
    if (top.stop) return [top.stop]
    const lists=[], rows=[]
    let nodes=[]
    for (const root of top.items) {
      const p=await page(x,"browseChildren",[String(root.id),null],"browse.children",{role:roleOf(root)})
      if (p.stop) { rows.push(p.stop); continue }
      nodes=nodes.concat(p.items.filter(n=>n.ref===undefined && n.id!==undefined).slice(0,1))
      const song=p.items.find(n=>n.ref!==undefined && (n.playable!==false || p.invented))
      if (song) lists.push([root,String(song.ref)])
    }
    const attempt=async (list,ref)=>{
      const id=String(list), r=await x.run("trackPlay",ref,id,0,null)
      // What was sent, with the list and the song taken out.
      r.sent=r.calls.filter(c=>c.method!=="GET").map(c=>[c.path,c.body].map(t=>{
        for (const [part,mark] of [[ref,"@"],[bare(id),"#"]]) t=t.split(part).join(mark).split(encodeURIComponent(part)).join(mark)
        return t.replace(/id\d+/g,"@")
      }).join(" "))
      return r
    }
    const known=[]
    for (const n of nodes) known.push(...(await attempt(n.id,"abc123")).sent.filter(t=>t.includes("#")))
    for (const [root,ref] of lists) {
      const id=String(root.id), role=roleOf(root), at={method:"track.play",role}
      const r=await attempt(id,ref)
      // An id the script made up itself is unknown to the service.
      const invented=!/id\d+/.test(id) && !x.answered().includes(JSON.stringify(bare(id)))
      const cited=Object.entries(s.documents??{}).some(([k,v])=>bare(k)===bare(id) && k!==id && /^https:\/\//.test(v))
      const address=r.sent.some(t=>known.includes(t) || !known.length && /[:/"]#["/]/.test(t))
      if (invented && !cited && address)
        rows.push(["fail","list_is_no_address",{...at,line:r.calls.find(c=>c.method!=="GET")?.line}])
      else if (r.error) rows.push(trouble(r,"track.play",{role}))
      else if (r.result?.mode!=="started") rows.push(["fail","list_song_not_started",{...at,expected:"started",
        got:r.result?.mode==="unavailable"?"unavailable":"other"}])
      else if (!r.calls.some(c=>c.method!=="GET")) rows.push(["fail","list_song_not_started",{...at,expected:"started",got:"no_request"}])
      else rows.push(["pass","ok",at])
    }
    return rows.length?rows:[["undecided","no_song_list",{method:"browse.children"}]]
  },
  async open_rows({service:s,manifest}) {
    if (!s.capabilities.includes("browse")) return [["skipped","not_declared",{capability:"browse"}]]
    const x=open(s,manifest), rows=[], first=new Map()
    const take=(p,method,role)=>{
      for (const row of p.items) {
        const bad=badRow(row,p.invented), kind=kindOf(row)
        if (bad) { rows.push(["fail","row_incomplete",{method,kind,role,...bad}]); break }
        if (kind!=="song" && !first.has(kind)) first.set(kind,String(row.id))
      }
    }
    const top=await page(x,"browseRoot",[],"browse.root")
    if (top.stop) return [top.stop]
    for (const root of top.items) {
      const role=roleOf(root), p=await page(x,"browseChildren",[String(root.id),null],"browse.children",{role})
      if (p.stop) rows.push(p.stop)
      else {
        if (p.items.length) take(p,"browse.children",role)
        else rows.push(["undecided",p.invented?"needs_sample":"no_rows",{method:"browse.children",role,line:p.invented?.line}])
      }
    }
    if (s.capabilities.includes("search")) for (const kind of s.kinds??KINDS) {
      const p=await page(x,"search",["word",[kind],null],"search",{kind})
      if (p.stop) rows.push(p.stop)
      else if (!p.calls.length) rows.push(["hint","kind_not_searched",{method:"search",kind}])
      else if (!p.items.some(r=>kindOf(r)===kind))
        rows.push(["undecided",p.invented?"needs_sample":"no_rows",{method:"search",kind,line:p.invented?.line}])
      else take(p,"search")
    }
    for (const [kind,id] of first) {
      const p=await page(x,"browseChildren",[id,null,kind],"browse.children",{kind})
      if (p.stop) rows.push(p.stop[1]==="answered_error" && p.stop[2]?.got!=="host_denied"
        ?["fail","row_not_opened",p.stop[2]]:p.stop)
      else if (!p.items.length && p.invented) rows.push(["undecided","needs_sample",{method:"browse.children",kind,line:p.invented.line}])
      else rows.push(["pass","ok",{method:"browse.children",kind}])
    }
    return rows
  },
  async more_abilities({service:s,manifest}) {
    const capabilities=Array.isArray(s.capabilities)?s.capabilities:[]
    const has=k=>capabilities.includes(k), found=new Map()
    const unsupported=new Set()
    try {
      const map=s.unsupported
      if (map && typeof map==="object" && !Array.isArray(map))
        for (const [k,v] of Object.entries(map))
          if (CAPABILITIES.includes(k) && typeof v==="string" &&
              /^https:\/\/[^\s/?#]+(?:[/?#][^\s]*)?$/.test(v)) unsupported.add(k)
    } catch { /* Optional notes never fail a check. */ }
    const usual=k=>{
      if (HOST_CAPABILITIES.includes(k) && !unsupported.has(k) && !has(k) && !found.has(k))
        found.set(k,"ability_usual")
    }
    for (const [k,hook] of Object.entries(HOOKS)) if (!has(k) && typeof s[hook]==="function") found.set(k,"ability_not_declared")
    if (typeof s.state==="function") {
      const {result}=await open(s,manifest).run("state")
      for (const k of ["shuffle","repeat"]) if (!has(k) && result?.[k]!==undefined) found.set(k,"ability_not_declared")
    }
    // A service that can be controlled from afar usually offers these too.
    if (s.auth!=="none" && (has("track.play") || typeof s.control==="function"))
      for (const k of ["queue","queue.append","queue.next","shuffle","repeat","devices.list","devices.select","link.open"])
        usual(k)
    if (has("library.save")!==has("library.remove")) usual(has("library.save")?"library.remove":"library.save")
    const rows=[...found].map(([capability,code])=>["hint",code,{capability,method:METHODS[capability]??capability}])
    for (const k of [...new Set(capabilities)])
      if (CAPABILITIES.includes(k) && !HOST_CAPABILITIES.includes(k))
        rows.push(["skipped","host_unsupported",{capability:k}])
    if (has("browse")) {
      const top=await page(open(s,manifest),"browseRoot",[],"browse.root")
      if (top.items?.some(r=>r.role===undefined && ROLES.includes(r.id))) rows.push(["hint","root_without_role",{field:"role"}])
    }
    return rows
  },
  async queue_result({service:s,manifest}) {
    if (!s.capabilities.includes("queue")) return [["skipped","not_declared",{capability:"queue"}]]
    if (typeof s.queueGet!=="function") return [["fail","hook_missing",{capability:"queue"}]]
    const rows=[]
    const inspect=(run,invented)=>{
      const bad=badQueue(run.result)
      if (!bad) return
      if (invented) rows.push(["undecided","needs_sample",{method:"queue.get",line:invented.line}])
      else rows.push(["fail","queue_invalid",{method:"queue.get",...bad}])
    }
    const r=await open(s,manifest).run("queueGet",50)
    if (r.error) return [trouble(r,"queue.get")]
    inspect(r,r.invented)
    if (s.samples && typeof s.samples==="object") {
      const samples={...s.samples}, keys=new Set()
      for (const c of r.calls) {
        const match=matchSample(s.samples,c.method,c.path)
        if (match) keys.add(match[0])
      }
      let replayed=false
      for (const key of keys) {
        const empty=emptyQueueSample(s.samples[key])
        if (empty!==undefined) { samples[key]=empty; replayed=true }
      }
      if (replayed) {
        const e=await open({...s,samples},manifest).run("queueGet",50)
        if (e.error) rows.push(trouble(e,"queue.get"))
        else inspect(e,e.invented)
      }
    }
    return rows
  }
}

/// The findings of one case. A case without a fault has one row "pass".
export async function runCase(name,context) {
  if (!Object.hasOwn(all,name)) return []
  let rows
  try { rows=await all[name](context) }
  catch (e) { rows=[trouble({error:e},undefined)] }
  if (!rows.some(r=>["fail","undecided","pass","skipped"].includes(r[0]))) rows=[["pass","ok",{}],...rows]
  const seen=new Set(), out=[]
  for (const [verdict,code,more] of rows) {
    const row={case:name,verdict,code}
    for (const [k,v] of Object.entries(more)) if (v!==undefined) row[k]=v
    const key=JSON.stringify(row)
    if (!seen.has(key) && out.length<40) { seen.add(key); out.push(row) }
  }
  return out
}
