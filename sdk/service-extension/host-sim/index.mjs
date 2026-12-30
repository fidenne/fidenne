// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
import {readFileSync,writeFileSync} from "node:fs"
import {setTimeout as wait} from "node:timers/promises"
import assert from "node:assert/strict"
import {AsyncLocalStorage} from "node:async_hooks"
import {start} from "../fake-service/index.mjs"
import {abilityOf,allowed,rules} from "./requests.mjs"
import {personal,requirementNames,requirements,requirementSummary} from "./personal.mjs"
import {CASES,declare,runCase} from "./cases.js"
import custom from "../template/services/yours.js"
if(process.argv.includes("--live")) throw Error("offline simulator only")
const report=console.log.bind(console)
const [, ,command,left,right]=process.argv
const flags=process.argv.slice(2)
const strict=flags.filter(flag=>flag.startsWith("--require"))
let required
if (strict.length) {
  try {
    if (strict.length!==1 || !strict[0].startsWith("--require=") ||
        flags.some(flag=>flag!==strict[0] && flag!=="--json") || !custom.id) throw Error()
    required=requirementNames(strict[0].slice("--require=".length))
  } catch {
    console.error("Use a configured yours.js and --require=full, --require=full.identity or --require=name,name [--json]. See ASK-AI.md.")
    process.exit(2)
  }
}
if (command==="--compare") {
  const [before,after]=[left,right].map(path=>JSON.parse(readFileSync(path,"utf8")))
  const diff={}
  for (const shape of new Set([...Object.keys(before),...Object.keys(after)])) {
    const old=before[shape]??{}, next=after[shape]??{}
    diff[shape]={
      added:Object.keys(next).filter(k=>!Object.hasOwn(old,k)),
      broken:Object.keys(old).filter(k=>old[k]==="pass" && (!Object.hasOwn(next,k)||next[k]==="fail"))
    }
  }
  report(JSON.stringify(diff,null,2))
  process.exit(0)
}
const runs={}
const {create,service}=await import("../template/main.js")
const file=new URL("../template/extension.json",import.meta.url)
const generating=process.argv.includes("--manifest")
if(command==="--requests") {
  let id=0
  globalThis.fidenne={account:"sample",async fetch(url,options){
    const params={parent:id+2,url,...options}
    report(JSON.stringify({type:"request",id:++id,method:"net.fetch",params}))
    return {status:200,body:id===1?'{"entries":[],"offset":0,"limit":3,"total":0}':'{"saved":true}'}
  }}
  const a=create((await import("../template/services/a.js")).default)
  await a.browseChildren("liked")
  await a.librarySave("song1")
  process.exit(0)
}
// Model the host decision without opening a device.
function captureStatus(exclusive) {
  return exclusive?{reason:"app_exclusive",message:"The app has exclusive use of the output. Switch it to shared mode to capture sound."}:null
}
if (custom.id) {
  const path=new URL("../template/services/yours.js",import.meta.url)
  const raw=readFileSync(path)
  const bom=raw.subarray(0,3).equals(Buffer.from([239,187,191]))
  if (generating && (await runCase("app_identity",{service:custom})).some(f=>f.verdict==="fail")) {
    console.error("Check the complete Windows AppID. For manual sound leave identity blank and capture and appLinks empty.")
    process.exit(1)
  }
  if (generating && bom) writeFileSync(path,raw.subarray(3))
  const json=process.argv.includes("--json")
  if (generating) {
    if (!json) report(personal(custom,raw.toString("utf8")))
  } else {
    const rules=JSON.parse(readFileSync(new URL("rules.json",import.meta.url),"utf8"))
    const findings=[]
    const manifest=JSON.parse(readFileSync(file,"utf8").replace(/^\ufeff/,""))
    for (const name of CASES)
      findings.push(...await runCase(name,{service:custom,create,source:raw.toString("utf8"),manifest}))
    const red=findings.some(f=>f.verdict==="fail")
    const results=required?await requirements(required,custom,manifest,findings):null
    const blocked=red || !!results && (results.some(r=>r.status!=="covered_offline") ||
      findings.some(f=>f.verdict==="undecided" ||
        f.verdict==="skipped" && custom.capabilities.includes(f.capability)))
    if (json || results) {
      if (json) report(JSON.stringify({
        findings:findings.map(f=>({...f,...f.verdict==="pass"?{}:rules[f.code]})),
        ...results?{requirements:results,summary:requirementSummary(results),offlineOnly:true,liveVerified:false,blocked}:{}
      },null,2))
      else {
        for (const f of findings) if (["fail","undecided","skipped"].includes(f.verdict))
          report(["CHECK "+f.case,f.verdict,f.code].join(" | "))
        for (const r of results) report(["REQUIRE "+r.name,r.status,r.reason].join(" | "))
        for (const [group,names] of Object.entries(requirementSummary(results)))
          if (names.length) report("SUMMARY "+group+" | "+names.join(", "))
        report("YOURS "+(blocked?"BLOCKED":"OFFLINE COVERAGE ONLY")+" | no live test")
      }
      process.exit(blocked?1:0)
    }
    report(personal(custom,raw.toString("utf8"),findings))
    for (const {case:name,verdict,code,...f} of findings) {
      report(["CHECK "+name,verdict.toUpperCase(),...verdict==="pass"?[]:[code],
        ...Object.entries(f).map(([k,v])=>k+" "+v)].join(" | "))
      if (["fail","undecided"].includes(verdict) || code==="manual_desktop")
        report("  expected: "+rules[code].expected+"\n  repair: "+rules[code].hint)
    }
    report("YOURS "+(red?"FAILED":findings.some(f=>f.verdict==="undecided")?"UNDECIDED, add samples":"PASSED")+" | invented answers, no live test\n")
    if (red) process.exitCode=1
  }
}
const cases=generating?["yours"]:["a","b","c","desktop"]
for (const shape of cases) {
  const base=shape==="yours"?service:(await import("../template/services/"+(shape==="desktop"?"c":shape)+".js")).default
  const s=shape==="desktop"?(await import("../template/services/c.js")).desktop:base
  await run(shape,s)
}

if (command==="--save") writeFileSync(left,JSON.stringify(runs,null,2)+"\n",{flag:"wx"})

function negotiate(adapter,minor) {
  const answer=adapter.hello({protocol:1,minor})
  const selected=answer.minor===undefined?0:answer.minor
  assert.equal(answer.protocol,1)
  assert(Number.isSafeInteger(selected) && selected>=0 && selected<=minor)
  return {...answer,minor:selected}
}

async function run(shape,s) {
  const adapter=create(s)
  assert.equal(negotiate(adapter,2).minor,0)
  assert.throws(()=>adapter.hello({protocol:1,minor:-1}))
  assert.equal(adapter.hello({protocol:1}).minor,0)
  assert.deepEqual(adapter.hello({protocol:1,minor:1,knownCapabilities:[]}).capabilities,[])
  assert.throws(()=>adapter.hello({protocol:2}))
  const hello=negotiate(adapter,0)
  const status=runs[shape]=Object.fromEntries(hello.capabilities.map(k=>[k,"untested"]))
  const ability={browseRoot:"browse",browseChildren:"browse",artworkGet:"artwork",
    queueGet:"queue",
    trackPlay:"track.play",trackResolve:"resolve",queueAppend:"queue.append",
    queueNext:"queue.next",queueJump:"queue.jump",setShuffle:"shuffle",setRepeat:"repeat",
    devicesList:"devices.list",devicesSelect:"devices.select",librarySave:"library.save",
    libraryRemove:"library.remove",linkOpen:"link.open",storageClear:"storage.clear"}
  // Each hook runs under the host request it answers, as in the app.
  const parent=new AsyncLocalStorage()
  const wire={browseRoot:["browse.root"],browseChildren:["browse.children","nodeId","cursor","kind"],
    search:["search","query","kinds","cursor"],queueGet:["queue.get","limit"],artworkGet:["artwork.get","artRef","size"],
    trackPlay:["track.play","trackRef","contextRef","position","following","occurrenceKey"],trackResolve:["track.resolve","trackRef"],
    queueAppend:["queue.append","trackRef"],queueNext:["queue.next","trackRef"],queueJump:["queue.jump","revision","position"],
    setShuffle:["shuffle.set","value"],setRepeat:["repeat.set","value"],devicesList:["devices.list"],
    devicesSelect:["devices.select","id"],librarySave:["library.save","trackRef"],libraryRemove:["library.remove","trackRef"],
    linkOpen:["link.open","ref"],listen:["source.listen","active"],seek:["transport.seek","positionMs"],yield:["source.yield"]}
  let touched=new Set()
  const ext=new Proxy(adapter,{get(target,key) {
    const fn=target[key]
    if (typeof fn!=="function" || key==="shutdown") return fn
    return (...args)=>{
      const cap=ability[key]??(key==="search"?"search":"source")
      if (Object.hasOwn(status,cap)) { touched.delete(cap); touched.add(cap) }
      const [operation,...names]=wire[key]??["transport."+key]
      return parent.run({operation,changed:false,given:Object.fromEntries(names.map((n,i)=>[n,args[i]]).filter(([,v])=>v!=null))},()=>fn(...args))
    }
  }})
  const has=k=>hello.capabilities.includes(k)
  const expected=declare(s,hello.capabilities,abilityOf)
  const origins=expected.network.map(n=>n.origin)
  const login=[s.authorize,s.token,s.device].filter(Boolean).map(x=>new URL(x).origin)
  rules(expected.requests,expected.scopes,origins.filter(x=>!login.includes(x)))
  if (generating) {
    assert(s.id && s.name && ["key","deviceCode","pkce","none"].includes(s.auth))
    const output=JSON.stringify(expected,null,2)+"\n"
    if (!custom.id) {
      // Only the untouched starter may generate A. Never replace a user's file.
      try {
        assert.deepEqual(custom,{id:"",name:"",api:"",auth:"none",identity:"",
          appLinks:[],requests:[],documents:{},samples:{},capabilities:[]})
        assert.deepEqual(JSON.parse(readFileSync(file,"utf8").replace(/^\ufeff/,"")),JSON.parse(output))
      } catch (error) {
        if (error.code==="ENOENT") writeFileSync(file,output,{flag:"wx"})
        else throw Error("Set a service id in template/services/yours.js before generating a manifest.")
      }
      return
    }
    writeFileSync(file,output)
    return
  }
  report(shape.toUpperCase()+" ("+s.auth+")")
  report("area | parity")
  for (const [area,key,fallback] of [
    ["library","browse",false],["search","search",false],["listening","source",s.identity],
    ["queue","queue",false],["account","account",s.auth!=="none"]
  ]) report(area+" | "+(has(key)?"works":fallback?"falls back":"not possible"))
  let fake,manifest,calls=0,retries=0,deadline=0
  const storage=new Map(), events=[], changes=[]
  let handle
  function checked(raw) {
    const u=new URL(raw)
    if (!raw.startsWith(u.origin+"/") || /[\\\s#]/.test(raw) ||
        !manifest.network.some(n=>n.origin===u.origin))
      throw Object.assign(new Error(),{code:"host_denied"})
    return u
  }
  async function request(raw,{method,headers={},body,account}={}) {
    const url=checked(raw)
    assert(["GET","PUT","POST","DELETE"].includes(method))
    assert(Object.keys(headers).every(k=>["content-type","accept"].includes(k)))
    const under=parent.getStore(), change=!["GET","HEAD"].includes(method)
    if (!under || change && under.changed ||
        !allowed(manifest.requests,under.operation,under.given,{method,url:raw,headers,body}))
      throw Object.assign(new Error("not a declared request"),{code:"host_denied"})
    under.changed||=change
    assert(handle && account===handle && manifest.auth.origins.includes(url.origin))
    calls++
    const r=await fake.request(raw,{method,body,headers:{...headers,authorization:"Bearer fixture"}})
    assert(r.status<300 || r.status>=400)
    const bytes=Buffer.from(await r.arrayBuffer())
    assert(bytes.length<=4194304)
    const responseHeaders={"content-type":r.headers.get("content-type")}
    const retry=r.headers.get("retry-after")
    if (r.status===429 && retry && /^[0-9]{1,5}$/.test(retry) && Number(retry)<=3600)
      responseHeaders["retry-after"]=retry
    return {status:r.status,headers:responseHeaders,body:bytes.toString()}
  }
  globalThis.fidenne={
    get account(){return handle},
    fetch:request,
    storage:{get:async key=>storage.get(key),set:async (key,value)=>{
      const copy=new Map(storage).set(key,value)
      assert(copy.size<=256 && Buffer.byteLength(key)<=128 && Buffer.byteLength(value)<=65536)
      assert([...copy].reduce((n,[k,v])=>n+Buffer.byteLength(k)+Buffer.byteLength(v),0)<=1048576)
      storage.set(key,value)
    }},
    state:{publish:x=>events.push(x)},queue:{changed:(...args)=>changes.push([Date.now(),args.length])}
  }
  let point="manifest"
  async function check(name,fn) {
    point=name
    touched=new Set()
    let result
    try {
      result=await fn()
      for (const cap of touched) status[cap]="pass"
    } catch (error) {
      const last=[...touched].at(-1)
      if (last) status[last]="fail"
      throw error
    }
    report("PASS "+name)
    return result
  }
  async function call(fn,...args) {
    for (;;) {
      if (deadline>Date.now()) await wait(deadline-Date.now()+1)
      try { return await fn(...args) }
      catch(e) {
        if (e.code!=="rate_limited" || !Number.isFinite(e.retryAfterMs) || ++retries>8) throw e
        deadline=Date.now()+e.retryAfterMs
        if (e.retryAfterMs>60000) throw e
      }
    }
  }
  async function pages(fn,...args) {
    let cursor=null, result=[]
    for (let i=0;i<8;i++) {
      const p=await call(fn,...args,cursor)
      assert(Array.isArray(p.items) && p.items.length<=200)
      for (const x of p.items) assert(x.title && (x.ref||x.id))
      result.push(...p.items)
      if (!p.next) break
      assert.notEqual(p.next,cursor)
      cursor=p.next
    }
    return result
  }
  async function sample(empty=false) {
    const n=events.length
    ext.listen(true)
    try {
      for (let i=0;i<300 && events.length===n;i++) await wait(50)
      const state=events[n]
      if (empty) return assert.equal(state.available,false)
      assert(state?.available && state.track.ref && Number.isFinite(state.positionMs))
      return state
    } finally {ext.listen(false)}
  }
  try {
    fake=await start(shape)
    await check("manifest",()=>{
      manifest=expected
      if (shape==="a" && service===s) assert.deepEqual(JSON.parse(readFileSync(file)),expected)
      assert(!ext.signIn && !ext.signOut && !fidenne.credentials)
      assert(s.id && s.name)
      for (const origin of origins) assert.equal(new URL(origin).origin,origin)
      for (const [key,fn] of Object.entries({resolve:"trackResolve",source:"listen",browse:"browseChildren",search:"search",
        artwork:"artworkGet",queue:"queueGet","track.play":"trackPlay"})) {
        assert.equal(typeof ext[fn]==="function",has(key))
        report(key+" "+(has(key)?"extension":key==="source"&&s.identity?"from the app through Windows":"not possible"))
      }
    })
    await check("host list",()=>assert.rejects(request("https://denied.invalid/"),{code:"host_denied"}))
    if (shape==="desktop") await check("exclusive output",()=>{
      assert.equal(captureStatus(false),null)
      assert.equal(captureStatus(true).reason,"app_exclusive")
      report(captureStatus(true).message)
    })
    const press=(fn,pressed,...args)=>{
      if (!pressed) throw Error("press required")
      return fn(...args)
    }
    if (s.auth!=="none") await check("explicit login",async ()=>{
      const login=()=>{handle="fixture-account"}
      assert.throws(()=>press(login,false))
      await assert.rejects(ext.search("Pier",["song"]),{code:"scope_denied"})
      press(login,true)
      if(has("account")) touched.add("account")
      await assert.rejects(request(s.api+":8443/path"),{code:"host_denied"})
      await assert.rejects(request(s.api+"/path",{method:"GET",headers:{cookie:"bad"},account:handle}))
      await assert.rejects(fidenne.storage.set("x","x".repeat(65537)))
      assert.equal(storage.size,0)
    })
    if(shape==="a") await check("broker boundaries",async ()=>{
      await assert.rejects(create({...s,trackPlay:()=>({mode:"open",uri:s.api+"/song"})}).trackPlay("x"),{code:"host_denied"})
      // Playback cannot pick a different device after a failed start.
      await assert.rejects(request(s.api+"/me/saved?limit=3&offset=0",{method:"GET",account:handle}),{code:"host_denied"})
      const under=(operation,given,path,options)=>parent.run({operation,given,changed:false},
        ()=>request(s.api+path,{account:handle,...options}))
      for (const [path,options] of [["/remove",{method:"POST",body:'{"ref":"song1"}'}],["/save?id=song1",{method:"GET"}]])
        await assert.rejects(under("transport.pause",{},path,options),{code:"host_denied"})
      await assert.rejects(under("library.save",{trackRef:"song1"},"/save",{method:"POST",body:'{"ref":"song2"}'}),{code:"host_denied"})
      const attempts=[]
      await assert.rejects(s.trackPlay(async path=>{
        attempts.push(path)
        throw {code:"busy",detail:"no active player"}
      },"song1"),{code:"busy"})
      assert.deepEqual(attempts,["/start"])
      const unsafe=create({...s,artworkGet:()=>({url:s.api+":8443/image"})})
      await assert.rejects(unsafe.artworkGet("x",50),{code:"host_denied"})
      const resolve=create({...s,capabilities:["resolve"],trackResolve:()=>({mode:"locator",url:s.api+"/x"})})
      assert.equal((await resolve.trackResolve("x")).mode,"unavailable")
    })
    if(shape==="b") await check("verified route",async ()=>{
      assert.equal((await press(ext.linkOpen,true,"abc")).uri,"exampleb://track/abc")
      await assert.rejects(ext.linkOpen("../escape"),{code:"host_denied"})
    })
    let list,song
    if (has("browse")) {
      const children=id=>pages(ext.browseChildren,id)
      await check("login and liked",async ()=>{
        assert.equal((await ext.browseRoot()).length,3)
        const liked=await children("liked")
        assert.equal(liked.length,6)
      })
      list=await check("playlists and albums",async ()=>{
        const lists=await children("playlists")
        assert.equal(lists.length,3)
        const albums=await children("albums")
        assert(albums[0] && lists[0])
        assert((await children(albums[0].id)).length)
        return lists[0]
      })
      song=await check("playlist paging",async ()=>{
        const tracks=await children(list.id)
        assert(tracks.some(x=>x.playable===false && x.reason==="unavailable"))
        if (shape==="a") {
          const keys=rows=>rows.filter(x=>x.ref==="song1").map(x=>x.occurrenceKey)
          assert.equal(new Set(keys(tracks)).size,2)
          assert.deepEqual(keys(await children(list.id)),keys(tracks))
        }
        const track=tracks.filter(t=>t.playable!==false)[1]
        assert(track?.ref)
        return track
      })
    }
    if (shape==="b") await check("format",()=>assert.deepEqual(song.format,{bits:24,sampleRateHz:192000,codec:"FLAC"}))
    if (shape==="a") await check("mixed paging and removed songs",async ()=>{
      assert.equal((await pages(ext.search,"Pier",["song","playlist"])).length,15)
      assert.equal(song.ref,"song1")
      assert.equal(song.artist,"Pier artist 1, Pier artist 2")
      await assert.rejects(ext.browseChildren("liked","https://denied.invalid/"),{code:"host_denied"})
      await sample(true)
    })
    if (has("search")) for (const kind of s.kinds||["song","album","artist","playlist"]) await check("search "+kind,async ()=>{
      const hits=await pages(ext.search,"Pier",[kind])
      if (kind==="song" && !song) song=hits[0]
      assert(hits.length && hits.every(x=>kind==="song"?x.ref:x.kind===kind))
    })
    if (has("artwork")) await check("large cover",async ()=>{
      const art=await call(ext.artworkGet,song?.artRef,1200)
      checked(art.url)
      assert(manifest.auth.origins.includes(new URL(art.url).origin))
      const image=await fake.request(art.url,{method:"GET"})
      assert.equal(image.headers.get("content-type"),"image/png")
      const picture=Buffer.from(await image.arrayBuffer())
      assert(picture.length<=524288 && picture.subarray(0,8).toString("hex")==="89504e470d0a1a0a")
      const width=picture.readUInt32BE(16),height=picture.readUInt32BE(20)
      assert(width && height && width<=4096 && height<=4096 && width*height<=4194304)
      assert(!picture.includes("acTL"))
    })
    if (has("track.play")) await check("context playback",async ()=>{
      assert(song?.ref)
      const answer=await call(ext.trackPlay,song?.ref,list?.id)
      assert.equal(answer.mode,"started")
      if (shape==="b") assert.fail()
      if (!has("source")) return
      const state=await sample()
      assert(state.playing && state.track.ref===(song?.ref))
    })
    if (has("queue")) await check("queue",async ()=>{
      await assert.rejects(ext.queueGet(51),{code:"invalid_params"})
      const q=await call(ext.queueGet,2)
      assert(q.items.length>0 && q.items.length<=2 && q.items[0].ref)
      assert.equal(q.source,list.title)
    })
    if (has("source")) {
      await check("next and previous",async ()=>{
        const before=(await sample()).track.ref
        await call(ext.next)
        assert.notEqual((await sample()).track.ref,before)
        await call(ext.previous)
        assert.equal((await sample()).track.ref,before)
      })
      await check("pause and seek",async ()=>{
        await call(ext.pause)
        await call(ext.seek,10000)
        const state=await sample()
        assert(!state.playing && Math.abs(state.positionMs-10000)<1500)
      })
      {
        await check("retry-after",()=>assert(retries>0))
        await check("poll cadence",async ()=>{
          async function interval(playing) {
            const n=events.length
            ext.listen(true)
            try {
              for (let i=0;i<150 && events.length<n+2;i++) await wait(50)
              assert.equal(events[n].playing,playing)
              return events[n+1].at-events[n].at
            } finally {ext.listen(false)}
          }
          const paused=await interval(false)
          await call(ext.play)
          const playing=await interval(true)
          assert(playing>=950 && paused>=4950 && playing<paused)
          await call(ext.yield)
        })
    }
    if (has("queue")) await check("events",()=>{
      assert(changes.length && changes.every(([t,n],i)=>!n && (!i||t-changes[i-1][0]>=1000)))
    })
    }
    if (shape==="a") await check("optional actions", async ()=>{
      const root=(await ext.browseRoot())[0]
      assert.equal(root.role,"liked")
      assert(song.occurrenceKey && song.isrc && song.explicit===false && list.subtitle && list.revision)
      const hit=(await pages(ext.search,"Pier",["song"]))[2]
      await ext.trackPlay(hit.ref)
      const before=await sample()
      await wait(60)
      const after=await sample()
      assert(after.track.title===hit.title && after.positionMs>before.positionMs)
      const rows=await pages(ext.browseChildren,list.id)
      // The service has a deleted entry at raw position 1.
      assert.equal(rows[1].contextPosition,2)
      assert.equal(rows.at(-1).contextPosition,rows.length)
      assert.equal((await ext.trackPlay(song.ref,list.id,rows.at(-1).contextPosition,undefined,rows.at(-1).occurrenceKey)).follows,"context")
      assert.equal((await ext.queueGet(50)).items.length,0)
      assert.equal((await ext.trackPlay(song.ref,list.id,rows[1].contextPosition,undefined,rows[1].occurrenceKey)).follows,"context")
      assert.equal((await ext.queueGet(50)).currentRef,song.ref)
      // Liked has no address. Only the host can supply songs to follow the press.
      const liked=await pages(ext.browseChildren,"liked")
      const tail=liked.slice(2).filter(x=>x.playable!==false).map(x=>x.ref)
      assert.equal((await ext.trackPlay(liked[1].ref,"liked",1)).follows,"no")
      assert.equal((await ext.queueGet(50)).items.length,0)
      assert.equal((await ext.trackPlay(liked[1].ref,undefined,undefined,tail)).follows,"yes")
      assert.deepEqual((await ext.queueGet(50)).items.map(x=>x.ref),tail)
      assert.equal((await ext.trackPlay(song.ref,undefined,undefined,["song2","song4"])).follows,"yes")
      await ext.queueAppend("song5")
      await ext.queueNext("song0")
      const partial=await ext.queueGet(1)
      assert.equal(partial.complete,false)
      assert.equal((await ext.queueJump(partial.revision,0)).mode,"unavailable")
      const stale=await ext.queueGet(50)
      // Transport invalidates the cached snapshot before a jump.
      await ext.next()
      await ext.previous()
      assert.equal((await ext.queueJump(stale.revision,0)).mode,"unavailable")
      const q=await ext.queueGet(50)
      assert(q.complete && q.revision)
      assert.deepEqual(q.items.map(x=>x.ref),["song0","song2","song4","song5"])
      assert.equal((await ext.queueJump(q.revision,1)).mode,"started")
      assert.equal((await ext.queueJump(q.revision,1)).mode,"unavailable")
      assert.deepEqual((await ext.queueGet(50)).items.map(x=>x.ref),["song4","song5"])
      await assert.rejects(ext.setRepeat("unknown"),{code:"invalid_params"})
      await ext.setShuffle(true)
      await ext.setRepeat("one")
      const state=await sample()
      assert.equal(state.shuffle,true)
      assert.equal(state.repeat,"one")
      const devices=await ext.devicesList()
      assert.equal(devices.current,"thisComputer")
      const target=devices.items.find(x=>x.id==="room")
      await ext.devicesSelect(target.id)
      const localCandidate=devices=>devices.current==="thisComputer"
      assert(!localCandidate(await ext.devicesList()))
      assert(!localCandidate({current:"unknown"}))
      assert.throws(()=>press(ext.linkOpen,false,song.ref))
      const link=await press(ext.linkOpen,true,song.ref)
      function navigation(result,pressed) {
        if (!pressed || result.mode) throw Error("invalid navigation")
        if (result.uri.startsWith("https://")) checked(result.uri)
        else throw Error("unverified target")
        return {playing:false}
      }
      assert.throws(()=>navigation(link,false))
      assert.throws(()=>navigation({uri:"https://denied.invalid/"},true))
      assert.equal(navigation(link,true).playing,false)
      assert(!link.mode)
      await assert.rejects(create({...s,linkOpen:()=>({uri:s.api+".bad/x"})}).linkOpen("x"),{code:"host_denied"})
      assert.equal((await ext.librarySave("song8")).saved,true)
      assert((await pages(ext.browseChildren,"liked")).some(x=>x.ref==="song8"))
      assert.equal((await ext.libraryRemove("song8")).saved,false)
      handle=undefined
      await assert.rejects(ext.queueGet(1),{code:"scope_denied"})
      await fidenne.storage.set("key","value")
      storage.clear()
      await ext.storageClear()
      assert(!storage.size)
    })
    await check("idle",async ()=>{
      const n=calls
      if (has("source")) await wait(5100)
      if (shape==="desktop") assert.equal(n,0)
      assert.equal(calls,n)
    })
  } catch (e) {
    report("CHECK_FAILED")
    report("FAIL "+point)
    process.exitCode=1
  } finally {
    ext.shutdown()
    fake?.server?.close()
  }
}
