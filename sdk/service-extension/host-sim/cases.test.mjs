// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
import test from "node:test"
import assert from "node:assert/strict"
import {cpSync,mkdtempSync,mkdirSync,readFileSync,rmSync,writeFileSync} from "node:fs"
import {spawnSync} from "node:child_process"
import {join} from "node:path"
import {tmpdir} from "node:os"
import {pathToFileURL} from "node:url"
import {badRow,badQueue,CASES,HOST_CAPABILITIES,declare,runCase,standin,validRegistrationHint,validRegistrationUrl} from "./cases.js"
import {create} from "../template/main.js"
import {allowed,rules as requestRules} from "./requests.mjs"
import {personal,requirementNames,requirements,requirementSummary} from "./personal.mjs"
import a from "../template/services/a.js"
import b from "../template/services/b.js"
import {desktop} from "../template/services/c.js"

const kit=new URL("..",import.meta.url)
const rules=JSON.parse(readFileSync(new URL("rules.json",import.meta.url)))
const run=(name,service,more={})=>runCase(name,{service,create,manifest:declare(service),...more})
const codes=rows=>rows.filter(r=>r.verdict==="fail").map(r=>r.code)
const song={ref:"s1",title:"One",artist:"Pier",album:""}
// The smallest service with a player. Its lists carry roles.
const good={id:"org.example.d",name:"D",api:"https://d.invalid",auth:"key",identity:a.identity,appLinks:[],
  capabilities:["browse","search","track.play"],kinds:["song","playlist"],
  requests:[
    {for:["browse.children"],method:"GET",url:"/items/{nodeId}"},
    {for:["search"],method:"GET",url:"/find?q={query}&kinds={any}"},
    {for:["track.play"],method:"PUT",url:"/play",body:{songs:["{trackRef}"]}},
    {for:["track.play"],method:"PUT",url:"/play",body:{context:"x:playlist:{contextRef}",ref:"{trackRef}"}},
    {for:["queue.get"],method:"GET",url:"/now?limit={limit}"},
    {for:["queue.get"],method:"GET",url:"/queue?limit={limit}"}
  ],
  browseRoot:async()=>[{id:"liked",role:"liked",kind:"folder",title:"Liked"},{id:"lists",role:"playlists",kind:"folder",title:"Lists"}],
  async browseChildren(call,id) {
    const p=await call("/items/"+encodeURIComponent(id))
    return {items:id==="lists"?[{id:"playlist:"+p.id,kind:"playlist",title:p.name}]:[{...song,ref:String(p.id)}]}
  },
  async search(call,q,kinds) {
    const p=await call("/find?q="+encodeURIComponent(q)+"&kinds="+encodeURIComponent(kinds.join(",")))
    return {items:kinds[0]==="song"?[{...song,ref:p.id}]:[{id:"playlist:"+p.id,kind:"playlist",title:p.name}]}
  },
  async trackPlay(call,ref,context) {
    const body=context==="liked"?{songs:[ref]}:{context:"x:playlist:"+String(context).split(":").pop(),ref}
    await call("/play",{method:"PUT",body:JSON.stringify(body)})
    return {mode:"started"}
  }}

test("the examples of the kit pass every case",async()=>{
  for (const service of [a,b,desktop,good]) for (const name of CASES) {
    const rows=await run(name,service)
    assert(rows.length,name)
    assert.deepEqual(codes(rows),[],service.id+" "+name)
  }
  assert((await run("play_lists",a)).some(r=>r.verdict==="pass" && r.role==="liked"))
})

test("pass-through pages require a sample and reject real array rows",async()=>{
  const checked=await run("open_rows",b)
  assert.deepEqual(checked.map(row=>row.kind).sort(),["album","artist","playlist"])
  assert(checked.every(row=>row.verdict==="pass"))
  const absent=await run("open_rows",{...b,samples:{}})
  assert(absent.length && absent.every(row=>row.verdict==="undecided" && row.code==="needs_sample"))
  const malformed=await run("open_rows",{...b,samples:{...b.samples,"/list/liked":{items:[[]]}}})
  assert(malformed.some(row=>row.verdict==="fail" && row.code==="row_incomplete" &&
    row.field==="items" && row.expected==="object" && row.got==="array"))
})

test("an outgoing request must match the bound operation and values",async()=>{
  const page={id:"pl_demo",items:[{ref:"s1",title:"One",artist:"Pier",album:""}]}
  const lists={
    id:"org.example.ids",name:"Ids",api:"https://ids.invalid",auth:"none",identity:"",appLinks:[],
    capabilities:["browse"],requests:[{for:["browse.children"],method:"GET",url:"/list/{nodeId}"}],
    samples:{"/list/{id}":page},
    browseRoot:async()=>[{id:"pl_demo",role:"playlists",kind:"folder",title:"Lists"},
      {id:"al_demo",role:"albums",kind:"folder",title:"Albums"}]
  }
  // Both opaque ids collapsing to the same plain id is still a different request.
  const stripped={...lists,async browseChildren(call,id){ return call("/list/"+id.replace(/^(pl|al)_/,"")) }}
  const denied=await run("open_rows",stripped)
  assert.deepEqual(codes(denied),["answered_error","answered_error"])
  assert(denied.every(r=>r.got==="host_denied"),JSON.stringify(denied))
  // Matched opaque ids fit the declared row and the sample turns the page.
  const matched={...lists,async browseChildren(call,id){ return call("/list/"+encodeURIComponent(id)) }}
  assert.deepEqual(codes(await run("open_rows",matched)),[])

  const player={
    id:"org.example.play",name:"Play",api:"https://play.invalid",auth:"none",identity:"",appLinks:[],
    capabilities:["browse","track.play"],samples:{"/list/{id}":page,"PUT /play":{started:true}},
    requests:[
      {for:["browse.children"],method:"GET",url:"/list/{nodeId}"},
      {for:["track.play"],method:"PUT",url:"/play",body:{context:"ctx:{contextRef}",ref:"{trackRef}"}}
    ],
    browseRoot:async()=>[{id:"pl_demo",role:"playlists",kind:"folder",title:"Lists"}],
    async browseChildren(call,id){ return call("/list/"+encodeURIComponent(id)) }
  }
  const wrongPlay={...player,async trackPlay(call,ref,context) {
    await call("/play",{method:"PUT",body:JSON.stringify({context:"ctx:"+context.replace(/^pl_/,""),
      ref:ref.replace(/^tr_/,"")})})
    return {mode:"started"}
  }}
  const wrong=await run("play_lists",wrongPlay)
  assert.deepEqual(codes(wrong),["answered_error"])
  assert.equal(wrong[0].got,"host_denied")
  // Even a script that catches the refusal cannot turn a denied request into a pass.
  const swallowed={...player,async trackPlay(call,ref) {
    try { await call("/play",{method:"PUT",body:JSON.stringify({ref:ref.replace(/^tr_/,"")})}) } catch {}
    return {mode:"started"}
  }}
  assert.deepEqual(codes(await run("play_lists",swallowed)),["answered_error"])
  const matchedPlay={...player,async trackPlay(call,ref,context) {
    await call("/play",{method:"PUT",body:JSON.stringify({context:"ctx:"+context,ref})})
    return {mode:"started"}
  }}
  assert.deepEqual(codes(await run("play_lists",matchedPlay)),[])
})

test("outgoing addresses keep the protocol host, port and api origin checks",async()=>{
  const page={items:[{ref:"s1",title:"One",artist:"Pier",album:""}]}
  const make=api=>({
    id:"org.example.host",name:"Host",api,auth:"none",identity:"",appLinks:[],
    capabilities:["browse"],requests:[{for:["browse.children"],method:"GET",url:"/list/{nodeId}"}],
    samples:{"/list/{id}":page},
    browseRoot:async()=>[{id:"liked",role:"liked",kind:"folder",title:"Liked"}],
    async browseChildren(call,id){ return call("/list/"+encodeURIComponent(id)) }
  })
  for (const api of ["https://a.example","https://a.example:8443"])
    assert.deepEqual(codes(await run("open_rows",make(api))),[],api)
  for (const api of ["https://localhost","https://a.local","https://a.arpa","https://a.example.123",
    "https://a.0x1f","https://a.example:0","https://a.example:443","https://a.example:0443",
    "https://a.example:65536","https://a.example:99999","https://A.example","https://a_b.example"])
    assert(codes(await run("open_rows",make(api))).length>0,api)
  const secondary={
    ...make("https://api.invalid"),extraOrigins:["https://cdn.invalid"],
    requests:[{for:["browse.children"],method:"GET",url:"https://cdn.invalid/list/{nodeId}"}],
    samples:{"https://cdn.invalid/list/{id}":page},
    async browseChildren(call,id){ return call("https://cdn.invalid/list/"+encodeURIComponent(id)) }
  }
  const denied=await run("open_rows",secondary)
  assert.deepEqual(codes(denied),["answered_error"])
  assert.equal(denied[0].got,"host_denied")
})

test("PKCE registration url and hint keep the manifest rules",async()=>{
  const base="https://a.example/"
  const longest=base+"a".repeat(512-base.length)
  assert.equal(longest.length,512)
  for (const url of ["https://a.example","https://a.example/","https://a.example/setup",
    "https://a.example/setup/","https://a.example/Dev_App-2/copy",
    "https://sub.a.example/a_b-c/d",longest])
    assert.equal(validRegistrationUrl(url),true,url)
  for (const url of ["",null,7,{},[],"http://a.example","HTTPS://a.example"," https://a.example",
    "https://a.example ","https://A.example","https://a.Example","https://a.example.",
    "https://a..example","https://a_b.example","https://a.example:443","https://a.example:8443",
    "https://user@a.example","https://a.example/path?x=1","https://a.example/path#frag",
    "https://a.example/path%20x","https://a.example/a.b","https://a.example/./x",
    "https://a.example/../x","https://a.example//x","https://a.example/x//",
    "https://a.example\\x","https://a.example/a b","https://a.example/a\nb",
    "https://a.example/a=b","https://a.example/a+b","https://a.example/a~b",
    "https://a.example/a:b","https://a.example/a@b","https://a.example/a<b",
    "https://localhost","https://a.local","https://a.localhost","https://a.internal",
    "https://a.lan","https://a.home","https://a.arpa","https://127.0.0.1",
    "https://a.123","https://a.0x1f","https://xn--bcher-kva.example","https://a.xn--p1ai",
    base+"a".repeat(513-base.length)])
    assert.equal(validRegistrationUrl(url),false,String(url))
  for (const hint of ["a","Create an app and copy its client ID","Use the setup page.",
    "A  B","Café setup","a".repeat(80),"😀".repeat(40)])
    assert.equal(validRegistrationHint(hint),true,hint)
  for (const hint of ["", " ", "a".repeat(81), "😀".repeat(41), " a","a ","\u00a0a",
    "a\nb","a\x7fb","a\u0085b","a\u202eb","a\u2066b","a\u200fb","a\ufeffb",
    "a:b","a/b","a\\b","a@b","a<b","a>b","a Fidenne b",null,3,{},[]])
    assert.equal(validRegistrationHint(hint),false,String(hint))

  const pkce={...good,auth:"pkce",authorize:"https://login.invalid/authorize",
    token:"https://login.invalid/token",scopes:"read",
    registrationUrl:"https://developer.invalid/setup/app_1/",
    registrationHint:"Create an app and copy the client ID"}
  const manifest=declare(pkce)
  assert.equal(manifest.auth.registrationUrl,pkce.registrationUrl)
  assert.equal(manifest.auth.registrationHint,pkce.registrationHint)
  assert.deepEqual(manifest.auth.origins,["https://d.invalid"])
  assert(!manifest.network.some(n=>n.origin==="https://developer.invalid"))
  assert.deepEqual(codes(await run("declaration",pkce)),[])
  const tampered={...manifest,auth:{...manifest.auth,registrationUrl:"https://DEVELOPER.invalid/setup"}}
  const differs=await run("declaration",pkce,{manifest:tampered})
  assert.deepEqual(codes(differs),["declaration_differs"])
  assert.equal(differs[0].field,"auth")

  const withoutHint={...pkce}; delete withoutHint.registrationHint
  assert.equal("registrationHint" in declare(withoutHint).auth,false)
  const plain={...pkce}; delete plain.registrationUrl; delete plain.registrationHint
  assert.equal("registrationUrl" in declare(plain).auth,false)
  assert.equal("registrationHint" in declare(plain).auth,false)
  assert.equal("registrationUrl" in declare(good).auth,false)
  assert.equal("registrationUrl" in declare({...good,registrationUrl:undefined}).auth,false)

  for (const [field,change] of [
    ["registrationUrl",{registrationUrl:"https://a.example:443/setup"}],
    ["registrationUrl",{registrationHint:undefined,registrationUrl:"https://a.example/a.b"}],
    ["registrationHint",{registrationHint:"See https://a.example"}],
    ["registrationUrl",{registrationUrl:"https://a.example",auth:"none"}],
    ["registrationUrl",{registrationUrl:"https://a.example",auth:"key"}],
    ["registrationHint",{registrationUrl:undefined,registrationHint:"Setup",auth:"deviceCode"}]
  ]) {
    const bad={...pkce,...change}
    assert.throws(()=>declare(bad),error=>error.field===field,field)
    const rows=await runCase("declaration",{service:bad,create,manifest:{}})
    assert.deepEqual(codes(rows),["service_settings"],field)
    assert.equal(rows[0].field,field)
  }
  const noUrl={...pkce,registrationHint:"Create an app"}; delete noUrl.registrationUrl
  assert.throws(()=>declare(noUrl),error=>error.field==="registrationHint")
  const noUrlRows=await runCase("declaration",{service:noUrl,create,manifest:{}})
  assert.deepEqual(codes(noUrlRows),["service_settings"])
  assert.equal(noUrlRows[0].field,"registrationHint")
  // A script-supplied error field outside the registration allowlist falls back to api.
  const spoofed={...good}
  Object.defineProperty(spoofed,"api",{get(){ throw Object.assign(new Error("private"),{field:"secret field"}) }})
  const spoofedRows=await runCase("declaration",{service:spoofed,create,manifest:{}})
  assert.deepEqual(codes(spoofedRows),["service_settings"])
  assert.equal(spoofedRows[0].field,"api")
})

test("a list with a role used as a playlist address is refused",async()=>{
  const bad={...good,async trackPlay(call,ref,context) {
    await call("/play",{method:"PUT",body:JSON.stringify({context:"x:playlist:"+context.split(":").pop(),ref})})
    return {mode:"started"}
  }}
  const rows=await run("play_lists",bad)
  assert.deepEqual(codes(rows),["list_is_no_address"])
  assert.equal(rows[0].role,"liked")
  // The documents may name such an address.
  assert.deepEqual(codes(await run("play_lists",{...bad,documents:{"x:playlist:liked":"https://docs.example/liked"}})),[])
  for (const [answer,got] of [[{mode:"unavailable"},"unavailable"],[undefined,"other"],[{mode:"started"},"no_request"]])
    assert.equal((await run("play_lists",{...good,trackPlay:async()=>answer}))[0].got,got)
})

test("every kind of row is opened, artists too",async()=>{
  const bad={...good,kinds:undefined,async search(call,q,kinds) {
    const p=await call("/find?q="+encodeURIComponent(q)+"&kinds="+encodeURIComponent(kinds.join(",")))
    return {items:[kinds[0]==="song"?song:{id:kinds[0]+":"+p.id,kind:kinds[0],title:p.name}]}
  },async browseChildren(call,id,cursor) {
    if (id.startsWith("artist:")) throw {code:"not_found"}
    return good.browseChildren(call,id,cursor)
  }}
  const row=(await run("open_rows",bad)).find(r=>r.verdict==="fail")
  assert.deepEqual([row.code,row.kind,row.got],["row_not_opened","artist","not_found"])
})

test("invented answers end undecided, a sample decides",async()=>{
  const strict={...good,browseRoot:async()=>[{id:"liked",role:"liked",kind:"folder",title:"Liked"}],async browseChildren(call,id) {
    const p=await call("/items/"+id)
    if (p.type!=="list") throw {code:"invalid_params"}
    return {items:p.rows.map(r=>({ref:r.key,title:r.name,artist:"",album:""}))}
  }}
  assert((await run("open_rows",strict)).some(r=>r.verdict==="undecided" && r.code==="needs_sample" && !codes([r]).length))
  const samples={"/items/{id}":{type:"list",rows:[{key:"k1",name:"One"}]}}
  assert((await run("play_lists",{...strict,samples})).every(r=>r.verdict==="pass"))
  samples["/items/{id}"].rows[0].name=7
  const row=(await run("open_rows",{...strict,samples})).find(r=>r.verdict==="fail")
  assert.deepEqual([row.code,row.field,row.expected,row.got],["row_incomplete","title","string","integer"])
})

test("identity, names, links, declaration and hints",async()=>{
  const id=async (identity,more)=>codes(await run("app_identity",{...good,identity,...more}))
  // Blank identity with no capture or app link is manual desktop mode.
  for (const identity of ["", "   "]) {
    const manual={...desktop,identity,appLinks:[]}
    const rows=await run("app_identity",manual)
    assert.deepEqual(codes(rows),[])
    assert(rows.some(r=>r.verdict==="hint" && r.code==="manual_desktop"))
    assert.deepEqual(codes(await run("app_identity",{...desktop,identity:"",appLinks:[],capture:[]})),[])
  const manifest=declare(manual)
    assert.deepEqual(manifest.capture,[])
    assert(!manifest.scopes.includes("capture"))
  }
  // Remote control with blank identity and no links/capture is still manual.
  const manualRemote={...good,identity:"",appLinks:[]}
  const remoteRows=await run("app_identity",manualRemote)
  assert.deepEqual(codes(remoteRows),[])
  assert(remoteRows.some(r=>r.code==="manual_desktop"))
  assert(!declare(manualRemote).scopes.includes("capture"))
  // A declared automatic capture or app link without identity still fails.
  assert.deepEqual(await id("",{appLinks:[{identity:"",route:"pier://track/{id}"}]}),["identity_missing"])
  assert.deepEqual(await id("",{appLinks:[{identity:a.identity,route:"pier://track/{id}"}]}),["identity_missing"])
  assert.deepEqual(await id("   ",{appLinks:[{identity:a.identity,route:"pier://track/{id}"}]}),["identity_missing"])
  const captured=await runCase("app_identity",{service:{...desktop,identity:"",appLinks:[]},create,
    manifest:{...declare({...desktop,identity:"",appLinks:[]}),capture:[{identity:a.identity}]}})
  assert.deepEqual(codes(captured),["identity_missing"])
  for (const appLinks of [[{identity:a.identity,route:"pier://track/{id}"}],"bad",{},null,[null]]) {
    const rows=await runCase("app_identity",{service:{...desktop,identity:"",appLinks:[]},create,
      manifest:{...declare({...desktop,identity:"",appLinks:[]}),appLinks}})
    assert.deepEqual(codes(rows),["identity_missing"],JSON.stringify(appLinks))
  }
  assert.deepEqual(await id("",{appLinks:[],capture:[{identity:a.identity}]}),["identity_missing"])
  // Invalid app links stay blocked.
  assert.deepEqual(await id(a.identity,{appLinks:[{identity:a.identity}]}),["route_form"])
  assert.deepEqual(await id("",{appLinks:[],capture:"bad"}),["identity_missing"])
  const badCapture=await runCase("app_identity",{service:{...desktop,identity:"",appLinks:[]},create,
    manifest:{...declare({...desktop,identity:"",appLinks:[]}),capture:"bad"}})
  assert.deepEqual(codes(badCapture),["identity_missing"])
  assert.deepEqual(await id(a.identity,{appLinks:[{identity:a.identity,route:"not-a-route"}]}),["route_form"])
  assert.deepEqual(await id(a.identity,{appLinks:{identity:a.identity,route:"x://y/{id}"}}),["route_form"])
  assert.deepEqual(await id("",{appLinks:{identity:a.identity,route:"x://y/{id}"}}),["identity_missing"])
  // Incomplete or invalid nonempty identities still fail.
  for (const part of ["Example.Pier","Example.Pier_a1b2c3d4e5f6g","Pier!App"]) assert.deepEqual(await id(part),["identity_incomplete"])
  assert.deepEqual(await id(7),["identity_incomplete"])
  // A flag cannot turn a plain name into a packaged AppID.
  for (const part of ["com.example.pier","Example.Player","my-app_2"])
    assert.deepEqual(await id(part,{unpackaged:true}),["identity_incomplete"])
  assert.deepEqual(await id("Example.Pier_A1B2C3D4E5F6G!App"),[])
  for (const badId of ["player.exe","Player.EXE","C:\\Program Files\\Example\\player.exe",
    "C:\\Program Files\\Example\\player","C:/Apps/player","../player","not an id",
    "Example.Pier_a1b2c3d4e5f6g","Example.Pier!App"])
    assert.deepEqual(await id(badId,{unpackaged:true}),["identity_incomplete"],badId)
  assert.deepEqual(await id(a.identity,{appLinks:[{identity:"other",route:"x://y/{id}"}]}),["identity_differs"])
  const source="// URL.parse(\nconst x='Buffer.from('\nnew URL(link)\ncall.fetch(1)"
  assert.deepEqual((await run("runner_names",good,{source})).map(r=>r.field),["URL"])
  assert.equal(typeof URL,"function")
  const link={...good,capabilities:["link.open"],appLinks:[{identity:a.identity,route:"pier://track/{id}"}]}
  assert.deepEqual(codes(await run("links",{...link,linkOpen:()=>({uri:"pier:track:1"})})),["link_not_in_routes"])
  assert.deepEqual(codes(await run("links",{...link,appLinks:[{route:"pier:track/{id}"}]})),["route_form"])
  assert.deepEqual((await run("declaration",good,{manifest:{...declare(good),scopes:[]}})).map(r=>r.field),["scopes"])
  const hints=await run("more_abilities",{...good,capabilities:["browse"],setShuffle(){}})
  assert(hints.some(r=>r.code==="ability_not_declared" && r.capability==="shuffle"))
  assert(hints.every(r=>r.verdict!=="fail"))
})

test("usual hints skip unsupported host abilities and documented unsupported notes",async()=>{
  assert.deepEqual(HOST_CAPABILITIES,["browse","search","source","account","artwork","queue",
    "track.play","shuffle","queue.append","library.save","library.remove","devices.list","devices.select"])
  const usualOf=rows=>rows.filter(r=>r.code==="ability_usual").map(r=>r.capability).sort()
  const host={...good,capabilities:["track.play"],appLinks:[]}
  assert.deepEqual(usualOf(await run("more_abilities",host)),["devices.list","devices.select","queue","queue.append","shuffle"])
  const noted=await run("more_abilities",{...host,unsupported:{
    queue:"https://docs.example/queue",shuffle:"https://docs.example/player",
    "queue.next":"https://docs.example/next","not-a-capability":"https://docs.example/x"}})
  assert.deepEqual(usualOf(noted),["devices.list","devices.select","queue.append"])
  assert(noted.every(r=>r.verdict!=="fail"))
  for (const bad of ["http://docs.example/queue","docs.example/queue","https://","https://docs.example/a b",
    "",7,null,{}])
    for (const rows of [await run("more_abilities",{...host,unsupported:{queue:bad}}),
      await run("more_abilities",{...host,unsupported:bad}),await run("more_abilities",{...host,unsupported:[bad]})]) {
      assert(usualOf(rows).includes("queue"))
      assert(rows.every(r=>r.verdict!=="fail"))
    }
  const notDeclared=await run("more_abilities",{...good,capabilities:["browse"],setShuffle(){},
    unsupported:{shuffle:"https://docs.example/player"}})
  assert(notDeclared.some(r=>r.code==="ability_not_declared" && r.capability==="shuffle"))
  const library=await run("more_abilities",{...good,capabilities:["library.save"]})
  assert.deepEqual(usualOf(library),["library.remove"])
  assert.deepEqual(usualOf(await run("more_abilities",{...good,capabilities:["library.save"],
    unsupported:{"library.remove":"https://docs.example/library"}})),[])
  // Declaring an ability the host does not carry is a neutral skipped row.
  for (const capability of ["repeat","link.open","queue.next"]) {
    const rows=await run("more_abilities",{...good,capabilities:[capability]})
    assert(rows.some(r=>r.verdict==="skipped" && r.code==="host_unsupported" && r.capability===capability))
    assert(!rows.some(r=>r.verdict==="pass" && r.capability===capability))
    assert(rows.every(r=>r.verdict!=="fail"))
  }
  const route={...good,capabilities:["link.open"],
    appLinks:[{identity:a.identity,route:"pier://track/{id}"}],linkOpen:()=>({uri:"pier://track/abc123"})}
  assert.deepEqual((await run("links",route)).map(r=>[r.verdict,r.code]),
    [["skipped","host_unsupported"]])
})

test("queue results are checked on samples and on an empty synthesized queue",async()=>{
  const track={ref:"s1",title:"One",artist:"Pier",album:"Album"}
  const queueService=sample=>({...good,capabilities:["queue"],samples:{"/now":sample},
    async queueGet(call,limit) {
      const q=await call("/now?limit="+limit)
      return {items:q.queue.map(x=>({...x})),complete:true,
        ...(q.revision==null?{}:{revision:q.revision}),
        ...(q.source==null?{}:{source:q.source})}
    }})
  const normal={currently_playing:{...track,ref:"now"},queue:[track,{...track,ref:"s2",title:"Two"}],
    revision:"rev-1",source:"Liked"}
  assert.deepEqual(codes(await run("queue_result",queueService(normal))),[])
  const empty={currently_playing:null,queue:[]}
  assert.deepEqual(codes(await run("queue_result",queueService(empty))),[])
  for (const revision of ["","   "," \t "]) {
    const rows=await run("queue_result",queueService({...empty,revision}))
    assert.deepEqual(codes(rows),["queue_invalid"])
    assert.deepEqual([rows[0].field,rows[0].expected,rows[0].got],["revision","string","empty"])
  }
  const secret="SECRET4711"
  const multiline=await run("queue_result",queueService({...empty,revision:"r1\n"+secret}))
  assert.deepEqual(codes(multiline),["queue_invalid"])
  assert.deepEqual([multiline[0].field,multiline[0].got],["revision","other"])
  assert(!JSON.stringify(multiline).includes(secret))
  for (const revision of [undefined,null,"rev-1","rev with spaces"]) {
    const svc={...good,capabilities:["queue"],queueGet:async()=>({items:[],complete:true,revision})}
    assert.deepEqual(codes(await run("queue_result",svc)),[])
  }
  assert.deepEqual(codes(await run("queue_result",{...good,capabilities:["queue"]})),["hook_missing"])
  assert.deepEqual((await run("queue_result",good)).map(r=>[r.verdict,r.code]),[["skipped","not_declared"]])

  const ok=async answer=>{
    const rows=await run("queue_result",{...good,capabilities:["queue"],queueGet:async()=>answer})
    return [codes(rows),rows.find(r=>r.verdict==="fail")]
  }
  // Unrelated shapes and extra fields do not fail a valid result.
  for (const answer of [
    {items:[]},
    {items:[],complete:null},
    {items:[track],complete:false,revision:"r1",source:"ctx",extra:"ignored",
      currently_playing:null,queue:[]},
    {items:[{...track,explicit:false,isrc:null,occurrenceKey:"occ",artRef:"",
      format:{sampleRateHz:44100,bits:16,codec:"FLAC",extra:1},durationMs:180000,playable:true,
      subtitle:"ignored",extra:"unrelated"}]},
    {items:[{...track,playable:false,reason:"unavailable"}]}
  ]) assert.deepEqual((await ok(answer))[0],[])
  const bad=async (answer,expectedField,expectedGot,expected="")=>{
    const [gotCodes,row]=await ok(answer)
    assert.deepEqual(gotCodes,["queue_invalid"],JSON.stringify(answer))
    assert.equal(row.field,expectedField)
    if (expected) assert.equal(row.expected,expected)
    if (expectedGot!==undefined) assert.equal(row.got,expectedGot)
    assert(!JSON.stringify(row).includes(secret))
  }
  await bad(null,"result", "null", "object")
  await bad([],"result","array","object")
  await bad({items:[],complete:"yes"},"complete","string","boolean")
  await bad({items:[],revision:4},"revision","integer","string")
  await bad({items:[],source:5},"source","integer","string")
  await bad({items:[],source:"x".repeat(4097)},"source","other","string")
  await bad({items:"x"},"items","string","array")
  await bad({items:Array.from({length:51},()=>track)},"items","other","array")
  await bad({items:[null]},"items","null","object")
  await bad({items:[{...track,title:5}]},"title","integer","string")
  await bad({items:[{...track,ref:undefined}]},"ref","missing","string")
  await bad({items:[{...track,isrc:"  "}]},"isrc","empty","string")
  await bad({items:[{...track,occurrenceKey:"r\n"+secret}]},"occurrenceKey","other","string")
  await bad({items:[{...track,explicit:null}]},"explicit","null","boolean")
  await bad({items:[{...track,format:null}]},"format","null","object")
  await bad({items:[{...track,format:{bits:0}}]},"format","other","integer")
  await bad({items:[{...track,format:{codec:"  "}}]},"format","empty","string")
  await bad({items:[{...track,durationMs:-1}]},"durationMs","other","integer")
  await bad({items:[{...track,artRef:7}]},"artRef","integer","string")
  await bad({items:[{...track,playable:"no"}]},"playable","string","boolean")
  await bad({items:[{...track,playable:false}]},"reason","missing","string")
  await bad({items:[{...track,playable:false,reason:secret}]},"reason","other","string")
  await bad({items:[{...track,playable:true,reason:"unavailable"}]},"reason","string","missing")
})

test("queue_result replays an empty queue from one normal sample",async()=>{
  const sample={currently_playing:{id:"now"},queue:[{id:"a"}]}
  const seen=[]
  const service={...good,capabilities:["queue"],samples:{"/queue":sample},
    async queueGet(call,limit) {
      const q=await call("/queue?limit="+limit)
      seen.push([q.currently_playing?.id,q.queue.length])
      const ids=q.queue.map(x=>x.id)
      return {items:[],complete:true,revision:ids.join("-")}
    }}
  const rows=await run("queue_result",service)
  assert.deepEqual(codes(rows),["queue_invalid"])
  assert.deepEqual([rows[0].field,rows[0].expected,rows[0].got],["revision","string","empty"])
  assert.deepEqual(seen,[["now",1],["now",0]])
  assert.deepEqual(sample,{currently_playing:{id:"now"},queue:[{id:"a"}]})
  assert.equal(service.samples["/queue"],sample)
  const absent={...service,async queueGet(call,limit) {
    const q=await call("/queue?limit="+limit)
    const ids=[q.currently_playing?.id,...(q.queue??[]).map(x=>x.id)].filter(Boolean)
    return {items:[],complete:true,...(ids.length?{revision:ids.join("-")}:{})}
  }}
  assert.deepEqual(codes(await run("queue_result",absent)),[])
})

test("queue_result distinguishes an empty tail from an unknown current track",async()=>{
  const seen=[]
  const service={...good,capabilities:["queue"],
    samples:{"/queue":{currently_playing:{id:"A"},queue:[song]}},
    async queueGet(call,limit) {
      const q=await call("/queue?limit="+limit)
      if (!q.currently_playing) throw {code:"not_found"}
      seen.push(q.queue.length)
      return {currentRef:q.currently_playing.id,items:q.queue}
    }}
  assert.deepEqual((await run("queue_result",service)).map(r=>r.verdict),["pass"])
  assert.deepEqual(seen,[1,0])
  const unknown={...service,samples:{"/queue":{currently_playing:null,queue:[]}}}
  const rows=await run("queue_result",unknown)
  assert.deepEqual(rows.map(r=>[r.verdict,r.code,r.got]),[["fail","answered_error","not_found"]])
})

test("a declaration compares nested request bodies with ordered arrays",async()=>{
  const service={...good,requests:[{for:["track.play"],method:"PUT",url:"/start",
    body:{context:{uri:"a:1"},tracks:["a","b"]}}]}
  const manifest=declare(service), first=manifest.requests[0]
  const check=requests=>run("declaration",service,{manifest:{...manifest,requests}})
  const withBody=body=>({...first,body})
  assert.deepEqual(codes(await check([withBody({context:{uri:"a:1"},tracks:["a","b"]})])),[])
  assert.deepEqual(codes(await check([withBody({tracks:["a","b"],context:{uri:"a:1"}})])),[])
  for (const body of [{context:{uri:"a:2"},tracks:["a","b"]},
    {context:{uri:"a:1",extra:true},tracks:["a","b"]},{context:{uri:"a:1"},tracks:["b","a"]}]) {
    const rows=await check([withBody(body)])
    assert.deepEqual(codes(rows),["declaration_differs"])
    assert.equal(rows[0].field,"requests")
  }
  for (const change of [{method:"POST"},{url:service.api+"/other"}])
    assert.deepEqual(codes(await check([{...first,...change}])),["declaration_differs"])
})

for (const [label,expected,actual,match=false] of [
  ["reordered keys",[{a:1,b:2}],[{b:2,a:1}],true],
  ["changed value",[{a:1}],[{a:2}]],
  ["missing key",[{a:null}],[{}]],
  ["undefined key",[{a:undefined}],[{}]],
  ["boolean",[true],[false]],
  ["number versus string",[1],["1"]],
  ["identical invalid values",[NaN],[NaN]],
  ...[undefined,NaN,Infinity,-Infinity,()=>{},Symbol()].map(v=>[`null versus ${String(v)}`,[null],[v]])
]) test(`request body array: ${label}`,async()=>{
  const service={...good,requests:[{for:["track.play"],method:"PUT",url:"/start",body:{items:expected}}]}
  const manifest=declare(service)
  manifest.requests[0].body={items:actual}
  const rows=await run("declaration",service,{manifest})
  assert.deepEqual(codes(rows),match?[]:["declaration_differs"])
  if (!match) assert.equal(rows[0].field,"requests")
})

test("a finding holds fixed words only and every code is explained",async()=>{
  const secret="My private playlist 4711"
  const leak={...good,browseRoot:async()=>[{id:secret,role:secret,kind:secret,title:secret}],
    async browseChildren() { throw Object.assign(new Error(secret),{code:secret,name:secret}) },
    async search() { throw secret },state() { throw new Error(secret) },control() { throw null },capabilities:["browse","search","track.play","source"]}
  for (const name of CASES) for (const row of await run(name,leak)) {
    assert(!JSON.stringify(row).includes("4711"))
    assert(Object.hasOwn(rules,row.code),row.code)
  }
  const text=readFileSync(new URL("cases.js",import.meta.url),"utf8")
  for (const [,code] of text.matchAll(/\["(?:fail|hint|undecided|skipped)","(\w+)",\{/g)) assert(Object.hasOwn(rules,code),code)
  for (const [code,r] of Object.entries(rules)) assert(/^[a-z][a-z_]{0,31}$/.test(code) && typeof r.hint==="string")
  assert.equal(JSON.stringify({x:standin()}).includes("id"),true)
  assert.deepEqual(await run("constructor",good),[])
})

test("the entry for the runner carries findings as rows",async t=>{
  const dir=mkdtempSync(join(tmpdir(),"service-cases-"))
  t.after(()=>rmSync(dir,{recursive:true,force:true}))
  mkdirSync(join(dir,"services"))
  for (const [from,to] of [["host-sim/runner-entry.js","main.js"],["host-sim/cases.js","cases.js"],
    ["template/main.js","adapter.js"],["template/services/a.js","services/a.js"]]) cpSync(new URL(from,kit),join(dir,to))
  writeFileSync(join(dir,"package.json"),'{"type":"module"}')
  writeFileSync(join(dir,"services/yours.js"),'export {default} from "./a.js"\n')
  writeFileSync(join(dir,"submission.js"),"export const manifest="+JSON.stringify(declare(a))+"\nexport const samples={},source=\"\"\n")
  const entry=(await import(pathToFileURL(join(dir,"main.js")))).default
  assert.deepEqual(entry.hello({protocol:1}).capabilities,["search"])
  for (const name of CASES) {
    const {items}=await entry.search(name,["song"])
    assert(items.length && items.every(x=>JSON.parse(x.ref).case===name && x.title===name))
  }
  assert.deepEqual((await entry.search("nothing")).items,[])
})

test("the command prints one machine readable report",t=>{
  const cwd=mkdtempSync(join(tmpdir(),"service-json-"))
  t.after(()=>rmSync(cwd,{recursive:true,force:true}))
  for (const dir of ["template","host-sim","fake-service"]) cpSync(new URL(dir,kit),join(cwd,dir),{recursive:true})
  const own=join(cwd,"template/services/yours.js")
  writeFileSync(own,'import a from "./a.js"\nexport default {...a,trackPlay:undefined}\n')
  const out=spawnSync(process.execPath,["host-sim/index.mjs","--json"],{cwd,encoding:"utf8"})
  assert.equal(out.status,1)
  const row=JSON.parse(out.stdout).findings.find(f=>f.code==="hook_missing")
  assert.equal(row.capability,"track.play")
  assert(row.hint && row.rule && row.expected)
})

test("opt-in CLI checks the author's roles, preserves default JSON and rejects omissions",t=>{
  const cwd=mkdtempSync(join(tmpdir(),"service-required-"))
  t.after(()=>rmSync(cwd,{recursive:true,force:true}))
  for (const dir of ["template","host-sim","fake-service"])
    cpSync(new URL(dir,kit),join(cwd,dir),{recursive:true})
  const cli=(...args)=>spawnSync(process.execPath,["host-sim/index.mjs","--json",...args],{cwd,encoding:"utf8"})
  assert.equal(cli("--require=full").status,2) // empty template must never check example A
  const service={id:"org.example.required",name:"Required",auth:"none",api:"https://songs.invalid",
    version:"1.0.8",publisher:"Independent Author",
    capabilities:["browse"],requests:[{for:["browse.children"],method:"GET",url:"/items/{nodeId}"}],
    samples:{"/items/x":{items:[song]}}}
  writeFileSync(join(cwd,"template/services/yours.js"),
    'export default {...'+JSON.stringify(service)+',browseRoot(){return [{id:"x",kind:"folder",role:"liked",title:"Liked"}]},'+
    'browseChildren(call,id){return call("/items/"+id)}}\n')
  const generated=cli("--manifest")
  assert.equal(generated.status,0,generated.stderr)
  const manifest=JSON.parse(readFileSync(join(cwd,"template/extension.json"),"utf8"))
  for (const key of ["id","name","version","publisher"]) assert.equal(manifest[key],service[key])
  assert.deepEqual(manifest.scopes,["read"])
  assert.deepEqual(manifest.requests,[{...service.requests[0],url:service.api+"/items/{nodeId}"}])
  assert.deepEqual(Object.keys(JSON.parse(cli().stdout)),["findings"])
  const ok=cli("--require=browse.liked,manual.sound")
  assert.equal(ok.status,0,ok.stdout)
  assert.equal(JSON.parse(ok.stdout).liveVerified,false)
  assert.equal(JSON.parse(ok.stdout).blocked,false)
  assert(JSON.parse(ok.stdout).findings.some(f=>f.capability==="link.open" && f.verdict==="skipped"))
  const requested=JSON.parse(cli("--require=link.open").stdout)
  assert.equal(requested.blocked,true)
  assert.equal(requested.requirements[0].status,"unsupported")
  const missing=cli("--require=full")
  assert.equal(missing.status,1)
  const result=JSON.parse(missing.stdout)
  assert.equal(result.blocked,true)
  assert.deepEqual(result.requirements.map(r=>r.name),requirementNames("full"))
  assert.equal(result.requirements.find(r=>r.name==="browse.albums").reason,"missing_root_role")
  assert.equal(result.requirements.find(r=>r.name==="queue").status,"missing")
  assert(!missing.stdout.includes("Pier"))
  for (const args of [["--require="],["--require=unknown"],["--require=queue,"],["--require=queue,queue"],
    ["--require=queue","--manifest"],["--require=queue","--require=search"]])
    assert.equal(cli(...args).status,2,args.join(" "))
})

const strict=async (s,names)=>requirements(requirementNames(names),s,declare(s),await run("app_identity",s))
test("an album or top artist needs its own opened sample, and song search cannot cover artists",async()=>{
  const service={id:"org.example.shelves",name:"Shelves",auth:"none",api:"https://songs.invalid",
    capabilities:["browse","search"],requests:[
      {for:["browse.children"],method:"GET",url:"/items/{nodeId}"},
      {for:["search"],method:"GET",url:"/find?q={query}"}],
    browseRoot:()=>["top","albums"].map(id=>({id,role:id,kind:"folder",title:id})),
    browseChildren:(call,id)=>call("/items/"+id),search:(call,q)=>call("/find?q="+q),
    samples:{"/items/top":{items:[song,{id:"artist",title:"Artist",kind:"artist"}]},
      "/items/albums":{items:[{id:"album",title:"Album",kind:"album"}]},
      "/items/artist":{items:[song]},"/find":{items:[song]}}}
  const results=await strict(service,"browse.top.song,browse.top.artist,browse.albums,search.song,search.artist")
  assert.deepEqual(results.map(r=>r.status),["covered_offline","covered_offline","pending","covered_offline","pending"])
  assert.equal(results[2].reason,"needs_sample")
  assert.equal((await strict({...service,auth:"key"},"account"))[0].status,"unsupported")
})

test("required changes need an actual sample-backed request and use the returned song ref",async()=>{
  const service={id:"org.example.writes",name:"Writes",auth:"none",api:"https://songs.invalid",
    capabilities:["search","library.save","library.remove","queue.append","queue"],
    requests:[{for:["search"],method:"GET",url:"/find?q={query}"},
      {for:["library.save"],method:"POST",url:"/save",body:{ref:"{trackRef}"}},
      {for:["queue.get"],method:"GET",url:"/queue"}],
    search:(call,q)=>call("/find?q="+q),
    librarySave:(call,ref)=>call("/save",{method:"POST",body:JSON.stringify({ref})}),
    queueAppend:()=>({}),queueGet:call=>call("/queue"),
    samples:{"/find":{items:[song]},"POST /save":{saved:true},"/queue":{items:[]}},
    unsupported:{"library.remove":"https://docs.example/library"}}
  const rows=await strict(service,"library.save,library.remove,queue.append,queue,queue.next")
  assert.deepEqual(rows.map(r=>r.status),["covered_offline","unsupported","missing","pending","unsupported"])
  const denied={...service,librarySave:call=>service.librarySave(call,"wrong")}
  assert.equal((await strict(denied,"library.save"))[0].reason,"request_denied")
  assert.equal((await strict({...service,librarySave:undefined},"library.save"))[0].reason,"missing_hook")
})

test("device selection requires both hooks, a distinct choice and a bound change",async()=>{
  const service={id:"org.example.devices",name:"Devices",auth:"none",api:"https://songs.invalid",
    capabilities:["devices.list","devices.select"],requests:[
      {for:["devices.list"],method:"GET",url:"/devices"},
      {for:["devices.select"],method:"POST",url:"/select",body:{id:"{id}"}}],
    devicesList:call=>call("/devices"),
    devicesSelect:(call,id)=>call("/select",{method:"POST",body:JSON.stringify({id})}),
    samples:{"/devices":{current:"unknown",items:[{name:"Player",id:"dev"}]},"POST /select":{}}}
  assert.deepEqual((await strict(service,"devices.list,devices.select")).map(r=>r.status),
    ["covered_offline","covered_offline"])
  const half={...service,capabilities:["devices.list"]}
  assert.match(personal(half,""),/requires the device pair/)
  assert.equal((await strict(half,"devices.list"))[0].reason,"device_pair")
  const restricted={current:"elsewhere",currentId:null,restrictedActive:true}
  const {items}=service.samples["/devices"]
  for (const patch of [{current:"unknown"},{current:"thisComputer"},{currentId:"dev"},
      {currentId:undefined},{restrictedActive:false},{restrictedActive:"true"},{restrictedActive:undefined}]) {
    service.samples["/devices"]={items,...restricted,...patch}
    assert.equal((await strict(service,"devices.select"))[0].reason,"invalid_devices")
  }
  service.samples["/devices"]={items,...restricted}
  assert.deepEqual((await strict(service,"devices.list,devices.select")).map(r=>r.status),
    ["covered_offline","covered_offline"])
  service.samples["/devices"]={current:"unknown",items}
  service.samples["/devices"].items.push({name:"PLAYER",id:"dev2"})
  assert.equal((await strict(service,"devices.select"))[0].reason,"invalid_devices")
})

test("full offline checklist covers the requested kinds and actions independently",async()=>{
  const track={...song,artRef:"art_one"}
  const node=kind=>({kind,id:kind,title:kind})
  const items=[track,...["playlist","album","artist"].map(node)]
  const state={available:true,track,playing:true,positionMs:0,at:1,durationMs:2000,
    canNext:true,canPrevious:true,canSeek:true}
  const writes={
    "track.play":{ref:"{trackRef}"},"queue.append":{ref:"{trackRef}"},
    "library.save":{ref:"{trackRef}"},"library.remove":{ref:"{trackRef}"},
    "devices.select":{id:"{id}"},"shuffle.set":{value:"{value}"},
    "transport.play":{},"transport.pause":{},"transport.seek":{positionMs:"{positionMs}"},
    "transport.next":{},"transport.previous":{}
  }
  const send=(call,key,data)=>call("/"+key,{method:"POST",body:JSON.stringify(data)})
  const service={id:"org.example.full",name:"Full",auth:"pkce",api:"https://songs.invalid",
    authorize:"https://login.invalid/start",token:"https://login.invalid/token",scopes:"read",
    capabilities:[...HOST_CAPABILITIES],requests:[
      {for:["browse.children"],method:"GET",url:"/items/{nodeId}"},
      {for:["search"],method:"GET",url:"/find?q={query}"},
      {for:["source.listen"],method:"GET",url:"/state"},
      {for:["queue.get"],method:"GET",url:"/queue"},
      {for:["devices.list"],method:"GET",url:"/devices"},
      ...Object.entries(writes).map(([op,body])=>({for:[op],method:"POST",url:"/"+op,body}))],
    samples:{
      "/items/{nodeId}":{items},"/find":{items},"/state":state,"/queue":{items:[track]},
      "/devices":{current:"unknown",items:[{id:"d1",name:"Speaker"}]},
      ...Object.fromEntries(Object.keys(writes).map(op=>["POST /"+op,{}])),
      "POST /track.play":{mode:"started"},"POST /library.save":{saved:true},"POST /library.remove":{saved:false}},
    browseRoot:()=>["liked","playlists","albums","recent","top","recommended"].map(id=>({id,role:id,kind:"folder",title:id})),
    browseChildren:(call,id)=>call("/items/"+id),search:(call,q)=>call("/find?q="+q),
    artworkGet:(_,ref,size)=>size===128?{url:"https://songs.invalid/"+ref}:null,
    state:call=>call("/state"),queueGet:call=>call("/queue"),
    control:(call,action,positionMs)=>send(call,"transport."+action,{positionMs}),
    trackPlay:(call,ref)=>send(call,"track.play",{ref}),queueAppend:(call,ref)=>send(call,"queue.append",{ref}),
    librarySave:(call,ref)=>send(call,"library.save",{ref}),libraryRemove:(call,ref)=>send(call,"library.remove",{ref}),
    setShuffle:(call,value)=>send(call,"shuffle.set",{value}),
    devicesList:call=>call("/devices"),devicesSelect:(call,id)=>send(call,"devices.select",{id})}
  const all=await strict(service,"full")
  assert.equal(all.length,28)
  assert.equal(new Set(all.map(r=>r.name)).size,28)
  const desktopRows=await strict({...service,identity:a.identity},"full.identity")
  assert.deepEqual(desktopRows.slice(0,-1),all.slice(0,-1))
  assert.deepEqual(desktopRows.at(-1),{name:"desktop.identity",status:"covered_offline",reason:"configuration_only"})
  assert.equal((await strict(service,"desktop.identity"))[0].status,"missing")
  const oldRoots={...service,browseRoot:()=>service.browseRoot().slice(0,-1)}
  assert.equal((await strict(oldRoots,"browse.recommended"))[0].reason,"missing_root_role")
  const scoped={...service,search:async(call,q)=>{
    try { await call("/find?q="+q,{scope:"absent"}) } catch {}
    return {items}
  }}
  assert.equal((await strict(scoped,"search.song"))[0].reason,"scope_denied")
  assert.equal((await strict({...scoped,scopes:"read absent"},"search.song"))[0].status,"covered_offline")
  for (const url of ["https://songs.invalid","https://songs.invalid/cover#","https://songs.invalid/a b"]) {
    assert.equal((await strict({...service,artworkGet:()=>({url})},"artwork"))[0].reason,"invalid_artwork")
  }
  const ask=new URL("ASK-AI.md",kit)
  const documented=readFileSync(ask,"utf8").split(/\r?\n/).find(line=>line.startsWith("account,browse.liked,"))
  assert.equal(documented,all.map(row=>row.name).join(","))
  assert.deepEqual(all.filter(row=>row.status!=="covered_offline"),[])
  assert.equal((await strict({...service,control:()=>{}},"transport.pause"))[0].reason,"no_change")
  assert.equal((await strict({...service,identity:a.identity},"manual.sound"))[0].reason,"manual_mode")
  const badArt={...service,artworkGet:()=>({url:"https://unknown.invalid/cover"})}
  assert.equal((await strict(badArt,"artwork"))[0].reason,"invalid_artwork")
})

test("Pier preserves opaque request ids and handles missing artwork dimensions",async()=>{
  const paths=[]
  const url="https://pier.invalid/cover/s1"
  const song=images=>({media:{type:"song",uri:"a:s1",name:"Sample",artists:[],images}})
  const result=await a.browseChildren(async path=>{
    paths.push(path)
    return {offset:0,limit:3,entries:[song([]),song([null,{url,width:null}]),song([{url},{url:url+"b",width:64}])]}
  },"album:part:1",null)
  assert.equal(paths[0],"/contents/album%3Apart%3A1?limit=3&offset=0")
  assert.equal("artRef" in result.items[0],false)
  assert.deepEqual(await a.artworkGet(null,result.items[1].artRef,128),{url})
  assert.deepEqual(await a.artworkGet(null,result.items[2].artRef,128),{url:url+"b"})
  await a.trackPlay(async (_,options)=>{
    assert.equal(JSON.parse(options.body).context_uri,"a:album:part:1")
  },"s1","album:part:1")
})

test("indexed playback binds both context and exact numeric position",()=>{
  const api="https://songs.invalid", url=api+"/play"
  const rule={for:["track.play"],method:"PUT",url,
    body:{context_uri:"x:album:{contextRef}",offset:{position:"{position}"}}}
  const list=requestRules([rule],["playback"],[api])
  for (const body of [{offset:rule.body.offset},{context_uri:rule.body.context_uri}])
    assert.throws(()=>requestRules([{...rule,body}],["playback"],[api]))
  const fits=(position,sent=position,id="a")=>allowed(list,"track.play",{trackRef:"s",contextRef:"a",position},
    {method:"PUT",url,body:JSON.stringify({context_uri:"x:album:"+id,offset:{position:sent}})})
  assert(fits(0) && fits(Number.MAX_SAFE_INTEGER))
  assert(!fits(0,1) && !fits(0,"0") && !fits(0,0,"b"))
  for (const n of [-1,0.2,Number.MAX_SAFE_INTEGER+1,"0",null]) assert(!fits(n))
})

test("optional provider notes remain strict blockers, separate from missing",async()=>{
  const names=["browse.recommended","transport.toggle"]
  const service={...good,auth:"none",unsupported:Object.fromEntries(names.map(k=>[k,"https://docs.invalid/policy"]))}
  const rows=await strict(service,names.join(","))
  assert.deepEqual(rows.map(r=>r.status),["unsupported","unsupported"])
  const summary=requirementSummary([...rows,{name:"account",status:"missing"}])
  assert.deepEqual(summary.optional,names)
  assert.deepEqual(summary.serviceNotes,names)
  assert.deepEqual(summary.missing,["account"])
  assert(requirementNames("full").includes(names[0]) && !requirementNames("full").includes(names[1]))
})

test("empty page continues and first album reopens by kind after 257 rows",async()=>{
  const albums=Array.from({length:257},(_,i)=>({kind:"album",id:"a"+i,title:"Album "+i}))
  const service={id:"org.example.pages",name:"Pages",auth:"none",api:"https://songs.invalid",
    capabilities:["browse"],requests:[{for:["browse.children"],method:"GET",url:"/items/{nodeId}"},
      {for:["browse.children"],method:"GET",url:"/more/{cursor}"}],
    browseRoot:()=>[{id:"albums",role:"albums",kind:"folder",title:"Albums"}],
    async browseChildren(call,id,cursor,kind) {
      if (cursor) return call("/more/"+cursor)
      const raw=await call("/items/"+id)
      if (id==="albums") return raw
      if (kind!=="album") throw Error()
      return {items:raw.items.map(t=>({ref:t.id,title:t.name,artist:t.artists[0].name,album:"Album 0"}))}
    },
    samples:{"/items/albums":{items:[],next:"two"},"/more/two":{items:albums},
      "/items/a0":{items:[{type:"track",id:"t",name:"Song",artists:[{name:"Artist"}],track_number:1}]}}}
  assert.equal((await strict(service,"browse.albums"))[0].status,"covered_offline")
  const opened=await run("open_rows",service)
  assert(opened.some(r=>r.verdict==="pass" && r.kind==="album"))
  service.samples["/more/two"]={items:[],next:"two"}
  assert.equal((await strict(service,"browse.albums"))[0].reason,"invalid_page")
})

test("active transport debounces reads, append coalesces, shutdown cancels timers",async t=>{
  const timers=new Map(), events=[]
  let now=0, id=0
  t.mock.method(Date,"now",()=>now)
  t.mock.method(globalThis,"setTimeout",(fn,ms)=>{ timers.set(++id,{fn,ms}); return id })
  t.mock.method(globalThis,"clearTimeout",key=>timers.delete(key))
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  globalThis.fidenne={state:{publish:()=>events.push("state")},queue:{changed:()=>events.push("queue")}}
  const ext=create({capabilities:["source","queue","queue.append"],state:()=>({playing:false}),
    control:(_,action)=>{ if (action==="toggle") throw {code:"unknown_method"} },
    queueAppend:(_,ref)=>{ if (!ref) throw {code:"invalid_params"} }})
  ext.hello({protocol:1,grantedScopes:["read"]})
  ext.listen(true)
  await Promise.resolve()
  await assert.rejects(ext.toggle(),{code:"unknown_method"})
  assert.equal([...timers.values()][0].ms,250)
  const subscription=id
  await ext.play()
  await ext.pause()
  assert.deepEqual([...timers.values()].map(x=>x.ms),[250])
  assert.equal(id,subscription,"controls must not create or replace subscription timers")
  const poll=timers.get(id)
  timers.delete(id)
  now+=250
  await poll.fn()
  ext.listen(false)
  await ext.play()
  await assert.rejects(ext.queueAppend(null),{code:"invalid_params"})
  assert.deepEqual(events,["state","state"])
  await ext.queueAppend("one")
  await ext.queueAppend("two")
  assert.deepEqual(events,["state","state","queue"])
  assert.deepEqual([...timers.values()].map(x=>x.ms),[1000])
  ext.shutdown()
  assert.equal(timers.size,0)
})

test("Retry-After seconds bound the shared request cooldown",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  t.mock.method(Date,"now",()=>100)
  for (const [value,ms] of [["0",1000],["7",7000],["3601",3600000],["1e3",1000],[undefined,1000]]) {
    let count=0
    globalThis.fidenne={fetch:()=>{ count++; return {status:429,headers:{"retry-after":value}} }}
    const ext=create({auth:"none",api:"https://songs.invalid",capabilities:["browse"],browseRoot:call=>call("/root")})
    for (let i=0;i<2;i++) await assert.rejects(ext.browseRoot(),{code:"rate_limited",retryAfterMs:ms})
    assert.equal(count,1)
  }
})

test("queue next and shuffle both signal changes and refresh through the original subscription",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  let now=0, timer, reads=0, changes=0
  t.mock.method(Date,"now",()=>now)
  t.mock.method(globalThis,"setTimeout",(fn,ms)=>timer={fn,ms})
  t.mock.method(globalThis,"clearTimeout",()=>{})
  globalThis.fidenne={state:{publish:()=>reads++},queue:{changed:()=>changes++}}
  const ext=create({capabilities:["source","queue","queue.next","shuffle"],
    state:()=>({playing:false}),queueNext:()=>{},setShuffle:()=>{}})
  ext.hello({protocol:1,grantedScopes:["read"]})
  ext.listen(true)
  await Promise.resolve()
  for (const act of [()=>ext.queueNext("s"),()=>ext.setShuffle(true)]) {
    now+=1000
    const tick=timer
    await act()
    assert.equal(timer,tick)
    assert.equal(timer.ms,250)
    await timer.fn()
  }
  assert.equal(reads,3)
  assert.equal(changes,2)
  ext.shutdown()
})

test("overlapping 429s cannot shorten the cooldown or exceed the runner timer limit",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  const replies=[]
  let now=0,timer
  t.mock.method(Date,"now",()=>now)
  t.mock.method(globalThis,"setTimeout",(fn,ms)=>timer={fn,ms})
  t.mock.method(globalThis,"clearTimeout",()=>{})
  globalThis.fidenne={fetch:()=>new Promise(resolve=>replies.push(resolve)),state:{publish:()=>{}}}
  const ext=create({auth:"none",api:"https://songs.invalid",capabilities:["browse","source"],
    browseRoot:call=>call("/root"),state:call=>call("/state")})
  const first=ext.browseRoot(), second=ext.browseRoot()
  replies[1]({status:429,headers:{"retry-after":"3600"}})
  await assert.rejects(second,{code:"rate_limited",retryAfterMs:3600000})
  now=1000
  replies[0]({status:429,headers:{"retry-after":"0"}})
  await assert.rejects(first,{code:"rate_limited",retryAfterMs:3599000})
  ext.listen(true)
  while (now<3600000) {
    assert(timer.ms>0 && timer.ms<=60000)
    assert.equal(replies.length,2)
    now+=timer.ms
    assert(now<=3600000)
    const tick=timer.fn()
    if (now===3600000) replies[2]({status:200,body:'{"playing":false}'})
    await tick
  }
  assert.equal(now,3600000)
  assert.equal(replies.length,3)
  ext.shutdown()
})

test("shuffle and append succeed without queue notifications when queue or read was not negotiated",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  let events=0
  globalThis.fidenne={queue:{changed:()=>{ events++; throw {code:"unknown_method"} }}}
  const capabilities=["shuffle","queue.append","queue"]
  for (const hello of [{knownCapabilities:["shuffle","queue.append"],grantedScopes:["read"]},
      {knownCapabilities:capabilities,grantedScopes:["playback","queue"]}]) {
    const ext=create({capabilities,setShuffle:()=>"shuffled",queueAppend:()=>"appended"})
    ext.hello({protocol:1,...hello})
    assert.equal(await ext.setShuffle(true),"shuffled")
    assert.equal(await ext.queueAppend("one"),"appended")
    ext.shutdown()
  }
  assert.equal(events,0)
})

test("indexed rows keep raw positions across holes and bind only valid occurrence keys",async()=>{
  const media={type:"song",uri:"a:s1",name:"Song",artists:[],record:"Album",occurrenceKey:"copy_1"}
  const page=await a.browseChildren(()=>({offset:3,limit:3,total:6,
    entries:[{media},{media:null},{media:{...media,occurrenceKey:"copy_2"}}]}),"list","3")
  assert.deepEqual(page.items.map(x=>x.contextPosition),[3,5])
  assert.equal(badRow(page.items[1]),undefined)
  const node={id:"p",kind:"playlist",title:"List"}
  assert.equal(badRow({...node,count:0}),undefined)
  for (const invalid of [null,-1,1.2,"3",Number.MAX_SAFE_INTEGER+1]) {
    assert.equal(badRow({...song,contextPosition:invalid}).field,"contextPosition")
    assert.equal(badRow({...node,count:invalid}).field,"count")
  }
  assert.equal(badQueue({items:[],currentRef:null}),undefined)
  assert.equal(badQueue({items:[],currentRef:" "}).field,"currentRef")
  const calls=[]
  const ext=create({capabilities:["track.play"],trackPlay:(_, ...args)=>{
    calls.push(args)
    return {mode:"started",follows:"context"}
  }})
  assert.equal(badRow({...song,contextPosition:5}).field,"occurrenceKey")
  for (const key of ["bad key","a".repeat(129),7]) {
    assert.equal(badRow({...song,contextPosition:5,occurrenceKey:key}).field,"occurrenceKey")
    await assert.rejects(ext.trackPlay("s1","list",5,undefined,key),{code:"invalid_params"})
  }
  await assert.rejects(ext.trackPlay("s1","list",undefined,undefined,"copy_2"),{code:"invalid_params"})
  await ext.trackPlay("s1","list",5,undefined,"copy_2")
  assert.deepEqual(calls,[["s1","list",5,undefined,"copy_2"]])
})

test("superseded queue reads cannot restore a jump after a newer read, append or skip",async()=>{
  const replies=[], jumps=[]
  const ext=create({capabilities:["source","queue","queue.jump","queue.append"],
    queueGet:()=>new Promise(resolve=>replies.push(revision=>resolve({revision,items:[song],complete:true}))),
    queueJump:(_,revision)=>{ jumps.push(revision); return {mode:"started"} },
    control:()=>{},queueAppend:()=>{}})
  const older=ext.queueGet(50), newer=ext.queueGet(50)
  replies[1]("new")
  await newer
  replies[0]("old")
  await assert.rejects(older,{code:"cancelled"})
  assert.equal((await ext.queueJump("old",0)).mode,"unavailable")
  assert.equal((await ext.queueJump("new",0)).mode,"started")
  for (const advance of [()=>ext.queueAppend("s1"),()=>ext.next(),()=>ext.listen(false),()=>ext.shutdown()]) {
    const stale=ext.queueGet(50)
    await advance()
    replies.at(-1)("old")
    await assert.rejects(stale,{code:"cancelled"})
  }
  assert.deepEqual(jumps,["new"])
})

test("a late pre-command poll or previous subscription cannot publish stale playback",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  const reads=[], events=[], timers=[]
  t.mock.method(globalThis,"setTimeout",(fn,ms)=>timers.push({fn,ms}))
  t.mock.method(globalThis,"clearTimeout",()=>{})
  globalThis.fidenne={state:{publish:x=>events.push(x)}}
  const ext=create({capabilities:["source"],control:()=>{},
    state:()=>new Promise(resolve=>reads.push(resolve))})
  ext.listen(true)
  await ext.pause()
  reads[0]({playing:true})
  await Promise.resolve()
  assert.equal(timers.length,1)
  assert.equal(timers[0].ms,250)
  const pending=timers[0].fn()
  ext.listen(false)
  ext.listen(true)
  reads[2]({playing:false})
  reads[1]({playing:true})
  await pending
  assert.deepEqual(events,[{playing:false}])
  assert.equal(timers.length,2)
  ext.shutdown()
})

test("same-ref skips retire a delayed queue and coalesce notifications only after success",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  let now=0,changes=0,resolveQueue,refuse=true
  const timers=[]
  t.mock.method(Date,"now",()=>now)
  t.mock.method(globalThis,"setTimeout",(fn,ms)=>timers.push({fn,ms}))
  t.mock.method(globalThis,"clearTimeout",()=>{})
  globalThis.fidenne={state:{publish:x=>assert.equal(x.track.ref,"A")},queue:{changed:()=>changes++}}
  const service={capabilities:["source","queue"],state:()=>({track:{ref:"A"},playing:true}),
    control:()=>{ if (refuse) throw {code:"busy"} },
    queueGet:()=>new Promise(resolve=>{ resolveQueue=resolve })}
  const ext=create(service)
  ext.hello({protocol:1,grantedScopes:["read"]})
  ext.listen(true)
  await Promise.resolve()
  assert.equal(changes,1)
  now=1000
  await assert.rejects(ext.next(),{code:"busy"})
  assert.equal(changes,1)
  refuse=false
  const stale=ext.queueGet(50)
  await ext.next()
  resolveQueue({currentRef:"A",items:[song]})
  await assert.rejects(stale,{code:"cancelled"})
  await timers[0].fn()
  assert.equal(changes,2)
  await ext.previous()
  await ext.next()
  assert.equal(changes,2)
  const deferred=timers.filter(x=>x.ms===1000)
  assert.equal(deferred.length,1)
  now+=1000
  deferred[0].fn()
  assert.equal(changes,3)
  ext.shutdown()
  const denied=create(service)
  denied.hello({protocol:1,grantedScopes:["playback"]})
  await denied.next()
  assert.equal(changes,3)
  denied.shutdown()
})

test("an implemented queueGet reports unknown_method and hides unregistered faults",async()=>{
  for (const code of ["unknown_method","unregistered_fixture"]) {
    let calls=0
    const rows=await run("queue_result",{...good,capabilities:["queue"],
      queueGet(){ calls++; throw {code,message:"fixture detail"} }})
    assert.equal(calls,1)
    assert.deepEqual(rows,[code==="unknown_method"
      ? {case:"queue_result",verdict:"fail",code:"answered_error",method:"queue.get",got:"unknown_method"}
      : {case:"queue_result",verdict:"fail",code:"threw",method:"queue.get",thrown:"Error"}])
  }
})

test("linkOpen reports unknown_method and hides unregistered faults",async()=>{
  for (const code of ["unknown_method","unregistered_fixture"]) {
    let calls=0
    const rows=await run("links",{...good,capabilities:["link.open"],
      appLinks:[{identity:a.identity,route:"pier://track/{id}"}],
      linkOpen(){ calls++; throw {code,message:"fixture detail"} }})
    assert.equal(calls,1)
    assert.deepEqual(rows,[{case:"links",verdict:"fail",code:"answered_error",method:"link.open",
      got:code==="unknown_method"?"unknown_method":"internal"}])
  }
})

test("fresh service metadata survives generation and rejects drift",async()=>{
  const fresh={...good,id:"local.fresh.library",name:"Fresh Music",version:"2.3.4",publisher:"Music Lab"}
  const manifest=declare(fresh)
  assert.deepEqual(codes(await run("declaration",fresh)),[])
  for (const [field,value] of Object.entries({id:"org.example.a",name:"Example A",version:"1.0.0",publisher:"Example"})) {
    assert.equal(manifest[field],fresh[field])
    const rows=await run("declaration",fresh,{manifest:{...manifest,[field]:value}})
    assert.deepEqual(codes(rows),["declaration_differs"])
    assert.equal(rows[0].field,field)
  }
  for (const [field,values] of Object.entries({
    id:["","bad id","Bad.Id",".x","x.","fidenne.fake","a".repeat(65)],
    name:["","Bad\nName","Fidenne"],publisher:[null," ","a".repeat(81),"Lab\u202e"," Fidenne"],
    version:[null,1,"1.2","1.2.3.4","1.0.-1","1.0.0-beta","1.0.9007199254740992"]
  })) for (const value of values) {
    const service={...fresh,[field]:value}
    assert.throws(()=>declare(service),error=>error.field===field)
    const rows=await runCase("declaration",{service,manifest})
    assert.deepEqual(rows,[{case:"declaration",verdict:"fail",code:"declaration_differs",field}])
  }
  const legacy=declare(good)
  assert.equal(legacy.version,"1.0.0")
  assert.equal(legacy.publisher,"Example")
  const manual={...legacy,version:"1.0.7",publisher:"Music Lab"}
  assert.deepEqual(codes(await run("declaration",good,{manifest:manual})),[])
  for (const change of [{version:"x"},{publisher:"Invalid\nLabel"}])
    assert.deepEqual(codes(await run("declaration",good,{manifest:{...manual,...change}})),["declaration_differs"])
})

test("version length matches the host for generated and manual manifests",async()=>{
  const version="0".repeat(4092)+".0.1"
  const manifest=declare({...good,version})
  assert.deepEqual(codes(await run("declaration",good,{manifest})),[])
  const tooLong="0"+version
  assert.throws(()=>declare({...good,version:tooLong}),e=>e.field==="version")
  assert.deepEqual(codes(await run("declaration",good,{manifest:{...manifest,version:tooLong}})),
    ["declaration_differs"])
})

test("empty service id preserves existing manifests and supports the starter example",t=>{
  const cwd=mkdtempSync(join(tmpdir(),"service-starter-"))
  t.after(()=>rmSync(cwd,{recursive:true,force:true}))
  for (const dir of ["template","host-sim","fake-service"])
    cpSync(new URL(dir,kit),join(cwd,dir),{recursive:true})
  const generate=()=>spawnSync(process.execPath,["host-sim/index.mjs","--manifest"],{cwd,encoding:"utf8"})
  const file=join(cwd,"template/extension.json")
  rmSync(file)
  assert.equal(generate().status,0)
  assert.equal(JSON.parse(readFileSync(file,"utf8")).id,"org.example.a")
  assert.equal(generate().status,0)
  const original=JSON.stringify({...declare(good),publisher:"My Label"})
  writeFileSync(file,original)
  assert.equal(generate().status,1)
  assert.equal(readFileSync(file,"utf8"),original)
  writeFileSync(join(cwd,"template/services/yours.js"),'export default {id:"",name:"My Music"}')
  assert.equal(generate().status,1)
  assert.equal(readFileSync(file,"utf8"),original)
})

test("playback refusals expose only known local reasons",async t=>{
  const old=globalThis.fidenne, requests=[]
  t.after(()=>{ globalThis.fidenne=old })
  let reply, local, optIn=true, recover=true
  globalThis.fidenne={fetch(url,options){ requests.push({url,options}); return reply }}
  const service={auth:"none",api:"https://songs.invalid",capabilities:["track.play"],
    async trackPlay(call) {
      try {
        await call("/start",{method:"PUT",readNotFoundReason:optIn})
      } catch (error) {
        local={...error}
        if (!recover || !error.reason) throw error
        return {mode:"unavailable",reason:error.reason==="PREMIUM_REQUIRED"?"subscription":"unavailable"}
      }
      return {mode:"started"}
    }}
  const ext=create(service)
  const failure=(status,reason,embedded=status)=>({status,body:JSON.stringify({
    error:{status:embedded,reason,message:"private fixture detail"}})})
  for (const [status,reason,code,expected] of [
    [403,"PREMIUM_REQUIRED","scope_denied","subscription"],
    [404,"NO_ACTIVE_DEVICE","not_found","unavailable"],
    [404,"DEVICE_NOT_FOUND","not_found","unavailable"]]) {
    reply=failure(status,reason)
    assert.deepEqual(await ext.trackPlay("one"),{mode:"unavailable",reason:expected})
    assert.deepEqual(local,{code,reason})
    recover=false
    await assert.rejects(ext.trackPlay("one"),e=>e.code===code && e.message===code && !("reason" in e))
    recover=true
  }
  reply={status:404,body:'{"error":{"reason":"NO_ACTIVE_DEVICE"}}'}
  assert.deepEqual(await ext.trackPlay("one"),{mode:"unavailable",reason:"unavailable"})
  for (const response of [failure(403,"NO_ACTIVE_DEVICE"),failure(404,"PREMIUM_REQUIRED"),
    failure(404,"DEVICE_NOT_FOUND",403),failure(403,"PREMIUM_REQUIRED","403"),
    failure(404,"OTHER_REASON"),{status:404,body:"malformed"}]) {
    reply=response
    const code=response.status===403?"scope_denied":"not_found"
    await assert.rejects(ext.trackPlay("one"),{code})
    assert.deepEqual(local,{code})
  }
  reply=failure(404,"DEVICE_NOT_FOUND")
  for (optIn of [false,"true"]) {
    await assert.rejects(ext.trackPlay("one"),{code:"not_found"})
    assert.deepEqual(local,{code:"not_found"})
  }
  assert(requests.every(({url,options})=>url===service.api+"/start" && options.method==="PUT" &&
    !("readNotFoundReason" in options)))
  const bad=create({...service,trackPlay:()=>({mode:"unavailable",reason:"private fixture detail"})})
  await assert.rejects(bad.trackPlay("one"),{code:"internal"})
})

test("queue notifications require a negotiated read grant",async t=>{
  const old=globalThis.fidenne
  t.after(()=>{ globalThis.fidenne=old })
  let changes=0
  globalThis.fidenne={queue:{changed(){changes++}}}
  const service={capabilities:["queue","queue.append"],queueAppend(){}}
  for (const [grantedScopes,knownCapabilities,expected] of [
    [null,undefined,0],["read",undefined,0],[{},undefined,0],[[],undefined,0],
    [["read"],"queue.append",0],[["read"],null,0],[["read"],{},0],
    [["read"],["queue.append"],0],[["read"],["queue","queue.append"],1],[undefined,undefined,1]]) {
    const ext=create(service)
    ext.hello({protocol:1,grantedScopes,knownCapabilities})
    changes=0
    await ext.queueAppend("one")
    assert.equal(changes,expected)
    ext.shutdown()
  }
})
