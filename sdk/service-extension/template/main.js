// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
import custom from "./services/yours.js"
import example from "./services/a.js"
const service=custom.id?custom:example
export {service}
export default create(service)

export function create(service) {
  const has=k=>service.capabilities.includes(k)
  function fail(code, fields={}) { throw Object.assign(new Error(code), {code,...fields}) }
  let blockedUntil = 0
  async function send(url, options) {
    if (blockedUntil > Date.now()) fail("rate_limited",{retryAfterMs:blockedUntil-Date.now()})
    const r = await fidenne.fetch(url, options)
    if (r.status === 429) {
      const retryAfterMs = 1000
      blockedUntil = Date.now()+retryAfterMs
      fail("rate_limited",{retryAfterMs})
    }
    return r
  }
  function decode(r) {
    if (r.status < 200 || r.status >= 300)
      fail(({400:"invalid_params",401:"scope_denied",403:"scope_denied",
        404:"not_found",409:"busy"})[r.status] || (r.status>=500?"busy":"internal"))
    return r.body ? JSON.parse(r.body) : null
  }

  let closed=false
  async function call(path,{method="GET",headers={},body,scope}={}) {
    if (closed) fail("cancelled")
    const url=path.startsWith("/")?service.api+path:path
    if (!service.api || !url.startsWith(service.api+"/") || /[\\\s#]/.test(url)) fail("host_denied")
    if (scope && !service.scopes?.split(" ").includes(scope)) fail("scope_denied")
    if (!["GET","HEAD","PUT","POST","PATCH","DELETE"].includes(method) ||
        (["GET","HEAD"].includes(method) && body!==undefined)) fail("invalid_params")
    if (Object.entries(headers).some(([k,v])=>!["accept","content-type"].includes(k) ||
        !["application/json","text/plain"].includes(v))) fail("invalid_params")
    const account=fidenne.account
    if (service.auth!=="none" && !account) fail("scope_denied")
    const r=await send(url,{method,headers,body,account})
    return decode(r)
  }

  let generation=0, timer, previous, changedAt=-Infinity
  function stop() { generation++; clearTimeout(timer) }
  function listen(active) {
    stop()
    if (!active) return
    const current=generation
    async function poll() {
      let delay=5000
      try {
        const state=await service.state(call)
        if (generation!==current) return
        fidenne.state.publish(state)
        if (state.playing) delay=1000
        if (has("queue") && previous!==state.track?.ref && Date.now()-changedAt>=1000) {
          previous=state.track?.ref
          changedAt=Date.now()
          fidenne.queue.changed()
        }
      } catch (e) {
        if (e.code==="cancelled" || e.code==="scope_denied") return
        delay=Math.max(delay,e.retryAfterMs||0)
      }
      if (generation===current) timer=setTimeout(poll,delay)
    }
    poll()
  }


  function hello({protocol,minor=0,knownCapabilities}) {
    if (protocol!==1 || !Number.isSafeInteger(minor) || minor<0) fail("invalid_params")
    return {protocol,minor:0,
      capabilities:service.capabilities.filter(k=>!knownCapabilities || knownCapabilities.includes(k))}
  }
  const extension={hello,capabilities:service.capabilities,shutdown(){ closed=true; stop() }}
  if (has("storage.clear")) extension.storageClear=()=>{ snapshot=null; previous=undefined }
  for (const [cap,key] of Object.entries({
    "queue.append":"queueAppend","queue.next":"queueNext","queue.jump":"queueJump",
    shuffle:"setShuffle",repeat:"setRepeat","devices.list":"devicesList",
    "devices.select":"devicesSelect","library.save":"librarySave","library.remove":"libraryRemove",
    "link.open":"linkOpen"
  })) if (has(cap)) extension[key]=async (...args)=>{
    if (key==="setShuffle" && typeof args[0]!=="boolean" ||
        key==="setRepeat" && !["off","all","one"].includes(args[0])) fail("invalid_params")
    if (key==="queueJump" && (!snapshot || snapshot.revision!==args[0] ||
        !Number.isInteger(args[1]) || args[1]<0 || args[1]>=snapshot.length))
      return {mode:"unavailable"}
    if (cap.startsWith("queue.") || key==="setShuffle" || key==="setRepeat" ||
        key==="devicesSelect") snapshot=null
    const result=await service[key](call,...args)
    if (key==="linkOpen") {
      const uri=result?.uri
      if (typeof uri!=="string" || /[\\\s]/.test(uri)) fail("host_denied")
      const web=service.api && uri.startsWith(service.api+"/")
      const route=service.appLinks?.some(({route})=>{
        const prefix=route.slice(0,-4)
        return uri.startsWith(prefix) && /^[A-Za-z0-9_-]{1,128}$/.test(uri.slice(prefix.length))
      })
      if (!web && !route) fail("host_denied")
      return {uri}
    }
    if (key==="queueJump" && !["started","unavailable"].includes(result?.mode)) fail("internal")
    if (cap.startsWith("library.") && result?.saved!==(cap==="library.save")) fail("internal")
    return result
  }
  if (has("browse")) {
    extension.browseRoot=()=>service.browseRoot(call)
    extension.browseChildren=(...args)=>service.browseChildren(call,...args)
  }
  if (has("search")) extension.search=(...args)=>service.search(call,...args)
  if (has("artwork")) extension.artworkGet=async (...args)=>{
    const {url}=await service.artworkGet(call,...args)
    if (![service.api,...service.extraOrigins??[]].some(origin=>origin && url.startsWith(origin+"/")) ||
        /[\\\s#]/.test(url)) fail("host_denied")
    return {url}
  }
  let snapshot
  if (has("queue")) extension.queueGet=async limit=>{
    if (!Number.isInteger(limit)||limit<1||limit>50) fail("invalid_params")
    const q=await service.queueGet(call,limit)
    const complete=q.complete===true && q.items.length<=limit
    snapshot=complete && q.revision ? {revision:q.revision,length:q.items.length} : null
    return {...q,complete,items:q.items.slice(0,limit)}
  }
  if (has("track.play")) extension.trackPlay=async (...args)=>{
    const [,context,position,following]=args
    if (position!=null && (!context || !Number.isSafeInteger(position) || position<0) ||
        following!=null && (context!=null || !Array.isArray(following) || following.length>200 ||
          following.some(x=>typeof x!=="string" || !x.trim()))) fail("invalid_params")
    snapshot=null
    const result=await service.trackPlay(call,...args)
    if (result?.mode==="started") {
      if (!["yes","context","no"].includes(result.follows??"no")) fail("internal")
      return {mode:"started",follows:result.follows??"no"}
    }
    if (result?.mode==="unavailable") return {mode:"unavailable",reason:result.reason??"unavailable"}
    fail("host_denied")
  }
  if (has("resolve")) extension.trackResolve=async ref=>{
    const result=await service.trackResolve(call,ref)
    if (result.mode==="remote") return {mode:"remote"}
    return {mode:"unavailable",reason:"unavailable"}
  }
  if (has("source")) {
    extension.listen=listen
    for (const action of ["play","pause","next","previous","toggle","seek","yield"])
      extension[action]=position=>service.control(call,action==="yield"?"pause":action,position)
  }
  for (const [key,fn] of Object.entries(extension)) {
    if (typeof fn !== "function" || ["listen","shutdown","hello"].includes(key)) continue
    extension[key]=async (...args) => {
      try { return await fn(...args) }
      catch (e) {
        if (["invalid_params","scope_denied","not_found","busy","cancelled",
          "host_denied","rate_limited"].includes(e.code)) fail(e.code,
            e.code==="rate_limited"?{retryAfterMs:e.retryAfterMs}:{})
        fail("internal")
      }
    }
  }
  return extension
}
