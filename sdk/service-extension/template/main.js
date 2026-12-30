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
    const remaining=blockedUntil-Date.now()
    if (remaining>0) fail("rate_limited",{retryAfterMs:remaining})
    const r = await fidenne.fetch(url, options)
    if (r.status === 429) {
      const raw=r.headers?.["retry-after"]
      const seconds=typeof raw==="string" && /^[0-9]{1,5}$/.test(raw)?Number(raw):1
      const now=Date.now()
      blockedUntil=Math.max(blockedUntil,now+Math.min(3600,Math.max(1,seconds))*1000)
      const retryAfterMs=blockedUntil-now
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
  async function call(path,{method="GET",headers={},body,scope,readNotFoundReason=false}={}) {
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
    // A hook can distinguish known playback refusals locally. No provider
    // message or arbitrary reason may travel on the protocol error channel.
    if (readNotFoundReason===true && (r.status===403 || r.status===404)) {
      let detail
      try { detail=JSON.parse(r.body)?.error } catch {}
      if (detail && (detail.status===undefined || detail.status===r.status)) {
        if (r.status===403 && detail.reason==="PREMIUM_REQUIRED")
          fail("scope_denied",{reason:detail.reason})
        if (r.status===404 && ["NO_ACTIVE_DEVICE","DEVICE_NOT_FOUND"].includes(detail.reason))
          fail("not_found",{reason:detail.reason})
      }
    }
    return decode(r)
  }

  let generation=0, timer, previous, changedAt=-Infinity
  let refresh, queueTimer, queueEnabled=false
  function queueChanged() {
    if (closed || !queueEnabled || queueTimer!==undefined) return
    const wait=changedAt+1000-Date.now()
    if (wait>0) {
      queueTimer=setTimeout(()=>{ queueTimer=undefined; queueChanged() },wait)
      return
    }
    changedAt=Date.now()
    fidenne.queue.changed()
  }
  let snapshot, queueEpoch=0
  function invalidateQueue() {
    queueEpoch++
    snapshot=null
  }
  function stop() {
    invalidateQueue()
    previous=undefined
    generation++
    clearTimeout(timer)
    clearTimeout(queueTimer)
    queueTimer=refresh=undefined
  }
  function listen(active) {
    stop()
    if (!active || closed) return
    const current=generation
    // Timers inherit their caller's request. Only the subscription owns
    // this chain. A completed transport request may only set a flag.
    let due=0, pending=false
    refresh=()=>{ pending=true }
    async function poll() {
      if (generation!==current) return
      const now=Date.now()
      if (blockedUntil>now || !pending && due>now) {
        timer=setTimeout(poll,blockedUntil>now?Math.min(60000,blockedUntil-now):Math.min(250,due-now))
        return
      }
      pending=false
      let delay=5000
      try {
        const state=await service.state(call)
        if (generation!==current) return
        // A successful command overtook this read. Let the subscription
        // fetch a fresh state instead of briefly reverting the player.
        if (pending) {
          timer=setTimeout(poll,250)
          return
        }
        fidenne.state.publish(state)
        if (state.playing) delay=1000
        if (queueEnabled && previous!==state.track?.ref) {
          invalidateQueue()
          previous=state.track?.ref
          queueChanged()
        }
      } catch (e) {
        if (generation!==current) return
        if (e.code==="cancelled" || e.code==="scope_denied") return stop()
        delay=Math.max(delay,e.retryAfterMs||0)
      }
      if (generation===current) {
        due=Date.now()+delay
        timer=setTimeout(poll,Math.min(60000,Math.max(250,blockedUntil-Date.now())))
      }
    }
    poll()
  }


  function hello({protocol,minor=0,knownCapabilities,grantedScopes}) {
    if (protocol!==1 || !Number.isSafeInteger(minor) || minor<0) fail("invalid_params")
    const capabilities=service.capabilities.filter(k=>knownCapabilities===undefined ||
      Array.isArray(knownCapabilities) && knownCapabilities.includes(k))
    queueEnabled=capabilities.includes("queue") &&
      (grantedScopes===undefined || Array.isArray(grantedScopes) && grantedScopes.includes("read"))
    return {protocol,minor:0,capabilities}
  }
  const extension={hello,capabilities:service.capabilities,shutdown(){ closed=true; stop() }}
  if (has("storage.clear")) extension.storageClear=()=>{ invalidateQueue(); previous=undefined }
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
    const changesQueue=cap.startsWith("queue.") || key==="setShuffle" || key==="setRepeat" ||
      key==="devicesSelect"
    if (changesQueue) invalidateQueue()
    const result=await service[key](call,...args)
    if (changesQueue) invalidateQueue()
    if (key==="queueAppend" || key==="queueNext" || key==="setShuffle" ||
        key==="queueJump" && result?.mode==="started") {
      queueChanged()
      refresh?.()
    } else if (key==="setRepeat" || key==="devicesSelect") refresh?.()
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
  if (has("queue")) extension.queueGet=async limit=>{
    if (!Number.isInteger(limit)||limit<1||limit>50) fail("invalid_params")
    const epoch=++queueEpoch
    const q=await service.queueGet(call,limit)
    if (closed || epoch!==queueEpoch) fail("cancelled")
    const complete=q.complete===true && q.items.length<=limit
    snapshot=complete && q.revision ? {revision:q.revision,length:q.items.length} : null
    return {...q,complete,items:q.items.slice(0,limit)}
  }
  if (has("track.play")) extension.trackPlay=async (...args)=>{
    const [,context,position,following,occurrenceKey]=args
    if (occurrenceKey!=null && (position==null || typeof occurrenceKey!=="string" ||
          !/^[a-zA-Z0-9_-]{1,128}$/.test(occurrenceKey)) ||
        position!=null && (typeof context!=="string" || !context.trim() || !Number.isSafeInteger(position) || position<0) ||
        following!=null && (context!=null || !Array.isArray(following) || following.length>200 ||
          following.some(x=>typeof x!=="string" || !x.trim()))) fail("invalid_params")
    invalidateQueue()
    const result=await service.trackPlay(call,...args)
    if (result?.mode==="started") {
      invalidateQueue()
      if (!["yes","context","no"].includes(result.follows??"no")) fail("internal")
      refresh?.()
      return {mode:"started",follows:result.follows??"no"}
    }
    if (result?.mode==="unavailable") {
      const reason=result.reason??"unavailable"
      if (!["region","subscription","removed","restricted","unavailable","protected","app_exclusive"].includes(reason))
        fail("internal")
      return {mode:"unavailable",reason}
    }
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
      extension[action]=async position=>{
        const moves=action==="next" || action==="previous"
        if (moves) invalidateQueue()
        const result=await service.control(call,action==="yield"?"pause":action,position)
        if (moves) {
          invalidateQueue()
          queueChanged()
        }
        refresh?.()
        return result
      }
  }
  for (const [key,fn] of Object.entries(extension)) {
    if (typeof fn !== "function" || ["listen","shutdown","hello"].includes(key)) continue
    extension[key]=async (...args) => {
      try { return await fn(...args) }
      catch (e) {
        if (["invalid_params","scope_denied","not_found","busy","cancelled",
          "host_denied","unknown_method","rate_limited"].includes(e.code)) fail(e.code,
            e.code==="rate_limited"?{retryAfterMs:e.retryAfterMs}:{})
        fail("internal")
      }
    }
  }
  return extension
}
