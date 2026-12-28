// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
import test from "node:test"
import assert from "node:assert/strict"
import {execFileSync} from "node:child_process"
import {cpSync,existsSync,mkdtempSync,readFileSync,rmSync,writeFileSync} from "node:fs"
import {join} from "node:path"
import {tmpdir} from "node:os"
import {personal} from "./personal.mjs"
import {HOST_CAPABILITIES} from "./cases.js"
import b from "../template/services/b.js"
import {create} from "../template/main.js"
import {inspect} from "../inspect.mjs"
import {allowed,rules} from "./requests.mjs"

// Synthetic service and route. No Windows session or provider requests.
test("one service can browse, search and open a song in its capture app",async t=>{
  const cwd=mkdtempSync(join(tmpdir(),"service-kit-"))
  t.after(()=>rmSync(cwd,{recursive:true,force:true}))
  for (const dir of ["template","host-sim","fake-service"])
    cpSync(new URL("../"+dir,import.meta.url),join(cwd,dir),{recursive:true})
  const root=join(cwd,"template"), file=join(root,"services/yours.js")
  const body='export {default} from "./b.js"\n'
  writeFileSync(file,"\ufeff"+body)
  const json=join(root,"extension.json")
  writeFileSync(json,"\ufeff"+readFileSync(json,"utf8"))
  inspect(root)
  const block=execFileSync(process.execPath,["host-sim/index.mjs","--manifest"],{cwd,encoding:"utf8"})
  assert.match(block,/^YOURS .*Example B/)
  assert.match(block,/listening \| falls back/)
  assert.match(block,/chosen song \| not possible/)
  for (const k of ["browse","search","artwork"])
    assert(block.includes(k+(k==="browse"?" (library)":"")+" | works"))
  assert.match(block,/link\.open \| not possible \(offline-only: unsupported by current host\)/)
  assert(!block.includes("chosen song | falls back"))
  assert.equal(readFileSync(file,"utf8"),body)
  const {manifest}=inspect(root)
  assert.deepEqual(manifest.capture,[{identity:b.identity}])
  assert.deepEqual(manifest.appLinks,b.appLinks)
  assert.equal(manifest.auth.type,b.auth)
  for (const grant of ["capture","playback","open","read"]) assert(manifest.scopes.includes(grant))
  const ext=create(b)
  assert.equal((await ext.linkOpen("song1")).uri,"exampleb://track/song1")
  assert.equal(typeof ext.search,"function")
  assert.equal(typeof ext.browseChildren,"function")
})

test("missing hooks and uncited requests stay visible",()=>{
  const result=personal({...b,identity:"",search:undefined,endpoints:["/items"],
    documents:{[b.api]:"https://docs.invalid/api"}},"")
  assert.match(result,/search \| not possible \(missing hook\)/)
  assert.match(result,/listening \| not possible/)
  assert.match(result,/chosen song \| not possible/)
  assert.match(result,/unconfirmed endpoints .*\/items/)
  assert(!result.includes(b.api))
  assert.match(result,/unconfirmed scopes \| catalog/)
})

test("host capability, hook and request are required for works",()=>{
  const base={id:"org.example.s",name:"S",api:"https://s.invalid",auth:"none",
    identity:"",appLinks:[],capabilities:["search"],
    requests:[{for:["search"],method:"GET",url:"/find?q={query}"}],
    search:async()=>{}}
  const both=personal({...base,capabilities:["search","repeat"],
    requests:[...base.requests,{for:["repeat.set"],method:"POST",url:"/repeat",body:{value:"{value}"}}],
    setRepeat:async()=>{}},"")
  assert.match(both,/search \| works/)
  assert.match(both,/repeat \| not possible \(offline-only: unsupported by current host\)/)
  const missing=personal({...base,requests:[]},"")
  assert.match(missing,/search \| not possible \(missing request declaration\)/)
  assert.match(missing,/no request declared \| search/)
  const missingHook=personal({...base,search:undefined},"")
  assert.match(missingHook,/search \| not possible \(missing hook\)/)
  const offline=personal({...base,api:"",requests:[]},"")
  assert.match(offline,/search \| not possible \(offline-only: no API origin; missing request declaration\)/)
})

test("the manifest generator and static inventory carry optional PKCE registration fields",t=>{
  const cwd=mkdtempSync(join(tmpdir(),"service-registration-"))
  t.after(()=>rmSync(cwd,{recursive:true,force:true}))
  for (const dir of ["template","host-sim","fake-service"])
    cpSync(new URL("../"+dir,import.meta.url),join(cwd,dir),{recursive:true})
  const root=join(cwd,"template"), json=join(root,"extension.json")
  writeFileSync(join(root,"services/yours.js"),
    'import a from "./a.js"\nexport default {...a,id:"org.example.reg",registrationUrl:"https://developer.invalid/setup/app_1/",registrationHint:"Create an app and copy the client ID"}\n')
  execFileSync(process.execPath,["host-sim/index.mjs","--manifest"],{cwd,encoding:"utf8"})
  const generated=JSON.parse(readFileSync(json,"utf8"))
  assert.equal(generated.auth.registrationUrl,"https://developer.invalid/setup/app_1/")
  assert.equal(generated.auth.registrationHint,"Create an app and copy the client ID")
  assert(!generated.auth.origins.includes("https://developer.invalid"))
  assert(!generated.network.some(n=>n.origin==="https://developer.invalid"))
  assert.equal(inspect(root).manifest.auth.registrationUrl,generated.auth.registrationUrl)
  for (const patch of [
    {registrationUrl:"https://a.example:443/setup"},
    {registrationUrl:"https://a.example/a.b"},
    {registrationHint:"See https://a.example"},
    {registrationHint:"\u202eFake"},
    {type:"deviceCode",registrationUrl:"https://a.example/setup"},
    {type:"key"}
  ]) {
    const auth={...generated.auth,...patch}
    if (patch.type==="key") auth.registrationHint="Hint"
    writeFileSync(json,JSON.stringify({...generated,auth}))
    assert.throws(()=>inspect(root),undefined,JSON.stringify(patch))
  }
  const urlOnly={...generated.auth}
  delete urlOnly.registrationHint
  writeFileSync(json,JSON.stringify({...generated,auth:urlOnly}))
  const parsed=inspect(root).manifest.auth
  assert.equal(parsed.registrationUrl,generated.auth.registrationUrl)
  assert.equal("registrationHint" in parsed,false)
  const hintOnly={...generated.auth}
  delete hintOnly.registrationUrl
  writeFileSync(json,JSON.stringify({...generated,auth:hintOnly}))
  assert.throws(()=>inspect(root))
})

test("listening and chosen song do not claim works without dependencies",()=>{
  const identity="Example.Player_a1b2c3d4e5f6g!App"
  const player={id:"org.example.t",name:"T",api:"https://t.invalid",auth:"none",identity,
    capabilities:["source","track.play","link.open"],
    appLinks:[{identity,route:"examplet://track/{id}"}],
    requests:[{for:["source.listen"],method:"GET",url:"/state"},
      {for:["transport.pause"],method:"POST",url:"/pause",body:{}},
      {for:["track.play"],method:"POST",url:"/play",body:{ref:"{trackRef}"}}],
    state:async()=>{},control:async()=>{},trackPlay:async()=>({mode:"started"}),
    linkOpen:()=>({uri:"examplet://track/1"})}
  const out=personal(player,"")
  assert.match(out,/source \| works/)
  assert.match(out,/track\.play \| works/)
  assert.match(out,/link\.open \| not possible \(offline-only: unsupported by current host\)/)
  assert.match(out,/listening \| works/)
  assert.match(out,/chosen song \| works/)
  const noIdentity=personal({...player,identity:"",appLinks:[]},"")
  assert.match(noIdentity,/listening \| falls back \(manual sound target in Other Apps\)/)
  assert.match(noIdentity,/chosen song \| works/)
  for (const bad of [
    {...player,identity:"",appLinks:[],capture:[{identity}]},
    {...player,identity:"",appLinks:[],capture:"bad"},
    {...player,identity:"",appLinks:[],capture:{}},
    {...player,identity:"",appLinks:"bad"},
    {...player,identity:"",appLinks:{}},
    {...player,identity:42,appLinks:[]},
    {...player,identity:false,appLinks:[]},
    {...player,identity:{},appLinks:[]}
  ]) assert.match(personal(bad,""),/listening \| not possible/)
  for (const good of [
    {...player,identity:undefined,appLinks:[]},
    {...player,identity:null,appLinks:undefined,capture:[]}
  ]) assert.match(personal(good,""),/listening \| falls back \(manual sound target in Other Apps\)/)
  const appFailed=personal({...player,identity:"",appLinks:[]},"",
    [{case:"app_identity",verdict:"fail",code:"identity_incomplete"}])
  assert.match(appFailed,/listening \| not possible/)
  assert(!appFailed.includes("manual sound target in Other Apps"))
  const appFailedDesktop=personal(player,"",
    [{case:"app_identity",verdict:"fail",code:"identity_incomplete"}])
  assert.match(appFailedDesktop,/listening \| not possible/)
  assert(!appFailedDesktop.includes("Windows media controls and capture"))
  for (const identity of ["Example.Player","Example.Player_a1b2c3d4e5f6g",
    "C:\\Apps\\Player.exe","/usr/bin/player","./player.exe"])
    assert.match(personal({...player,identity,appLinks:[]},""),/listening \| not possible/)
  assert.match(personal({...player,identity:"com.example.player",unpackaged:true,appLinks:[]},""),
    /listening \| not possible/)
  assert.match(personal({...player,identity:"My Unpackaged Player",unpackaged:true,appLinks:[]},""),
    /listening \| not possible/)
  assert.match(personal({...player,identity:"Example.Player_a1b2c3d4e5f6g",unpackaged:true,appLinks:[]},""),
    /listening \| not possible/)
  assert.match(personal({...player,identity:"C:\\Apps\\Player.exe",unpackaged:true,appLinks:[]},""),
    /listening \| not possible/)
  const noRequest=personal({...player,requests:player.requests.slice(0,2)},"")
  assert.match(noRequest,/track\.play \| not possible \(missing request declaration\)/)
  assert.match(noRequest,/listening \| works/)
  assert.match(noRequest,/chosen song \| not possible \(no track\.play or verified app route configured\)/)
})

test("source, browse and other requests need their matching declarations",()=>{
  const base={id:"org.example.c",name:"C",api:"https://c.invalid",auth:"none",
    identity:"",appLinks:[],capabilities:["source"],
    state:async()=>{},control:async()=>{}}
  const transportOnly=personal({...base,requests:[
    {for:["transport.play"],method:"POST",url:"/play",body:{}}]},"")
  assert.match(transportOnly,/source \| not possible \(missing request declaration\)/)
  assert.match(transportOnly,/no request declared \| source/)
  assert.match(transportOnly,/listening \| not possible/)
  const listenOnly=personal({...base,requests:[
    {for:["source.listen"],method:"GET",url:"/state"}]},"")
  assert.match(listenOnly,/source \| not possible \(missing request declaration\)/)
  const both=personal({...base,requests:[
    {for:["source.listen"],method:"GET",url:"/state"},
    {for:["transport.play"],method:"POST",url:"/play",body:{}}]},"")
  assert.match(both,/source \| works/)
  assert.match(both,/listening \| falls back \(manual sound target in Other Apps\)/)
  const browse={...base,capabilities:["browse"],state:undefined,control:undefined,
    browseRoot:async()=>[],browseChildren:async()=>[]}
  const rootOnly=personal({...browse,requests:[
    {for:["browse.root"],method:"GET",url:"/roots"}]},"")
  assert.match(rootOnly,/browse \(library\) \| not possible \(missing request declaration\)/)
  const children=personal({...browse,requests:[
    {for:["browse.children"],method:"GET",url:"/children/{nodeId}"}]},"")
  assert.match(children,/browse \(library\) \| works/)
  const queue={...base,capabilities:["queue"],state:undefined,control:undefined,
    queueGet:async()=>{}}
  const jumpOnly=personal({...queue,requests:[
    {for:["queue.jump"],method:"POST",url:"/jump",body:{revision:"{revision}",position:"{position}"}}]},"")
  assert.match(jumpOnly,/queue \| not possible \(missing request declaration\)/)
  const direct=personal({...queue,requests:[
    {for:["queue.get"],method:"GET",url:"/queue?limit={limit}"}]},"")
  assert.match(direct,/queue \| works/)
})

test("HOST_CAPABILITIES matches the Dart host _supported",()=>{
  assert.ok(Array.isArray(HOST_CAPABILITIES),"cases.js exports HOST_CAPABILITIES")
  assert.equal(new Set(HOST_CAPABILITIES).size,HOST_CAPABILITIES.length)
  const dart=new URL("../../../apps/flutter/fidenne_ext_host/lib/install.dart",import.meta.url)
  if (!existsSync(dart)) return
  const source=readFileSync(dart,"utf8")
  const block=/_supported\s*=\s*\{([\s\S]*?)\}/.exec(source)
  assert.ok(block,"install.dart declares _supported")
  const dartCaps=[...block[1].matchAll(/'([^']+)'/g)].map(m=>m[1])
  assert.deepEqual([...HOST_CAPABILITIES].sort(),dartCaps.sort())
})

test("a failed or undecided queue_result finding stops queue from reporting works",()=>{
  const base={id:"org.example.q",name:"Q",api:"https://q.invalid",auth:"none",
    identity:"",appLinks:[],capabilities:["queue"],
    requests:[{for:["queue.get"],method:"GET",url:"/queue?limit={limit}"}],
    queueGet:async()=>{}}
  assert.match(personal(base,""),/queue \| works/)
  const failed=personal(base,"",[{case:"queue_result",verdict:"fail",code:"queue_result_missing"}])
  assert.match(failed,/queue \| not possible \(queue_result fail: queue_result_missing\)/)
  const undecided=personal(base,"",[{case:"queue_result",verdict:"undecided",code:"queue_result_unknown"}])
  assert.match(undecided,/queue \| not possible \(queue_result undecided: queue_result_unknown\)/)
})

test("a request goes out only as declared, as the app decides it",()=>{
  const scopes=["read","playback","library","queue"]
  for (const line of readFileSync(new URL("requests.jsonl",import.meta.url),"utf8").trim().split("\n")) {
    const c=JSON.parse(line)
    const load=()=>rules([c.rule],scopes,["https://a.example"])
    if (c.refused) assert.throws(load,undefined,line)
    else assert.equal(allowed(load(),c.operation,c.given,c.request),c.fits,line)
  }
})
