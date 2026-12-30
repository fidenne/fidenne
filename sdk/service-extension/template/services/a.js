// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: MIT-0
// YOUR SERVICE
// Node ids are opaque and stay identical from browseRoot, browseChildren and
// search into the declared {nodeId} request. A prefix is allowed only when the
// declared request spells it out, as "a:{trackRef}" below; never trim or merge
// ids on the way out. Artwork urls must use api or an origin in extraOrigins.
const id = value => value.replace(/^a:/,"")
const address = value => "a:"+value
// Return a node or a normalized song with opaque artwork choices.
function item(x) {
  if (x.type!=="song") return {id:id(x.uri),kind:x.type,title:x.name,subtitle:"Pier artist 1",revision:"0"}
  const images=Array.isArray(x.images)?x.images.filter(i=>typeof i?.url==="string" && i.url.startsWith("https://")):[]
  return {ref:id(x.uri),title:x.name,artist:x.artists.map(a=>a.name).join(", "),
    explicit:false,isrc:x.isrc,occurrenceKey:x.occurrenceKey,album:x.record,...(images.length?{artRef:JSON.stringify(images)}:{}),durationMs:x.length,
    ...(x.blocked?{playable:false,reason:"unavailable"}:{})}
}
// Return a page, counting deleted entries in the upstream offset.
function page(p,indexed=false) {
  const end=p.offset+p.limit
  const items=[]
  for (const [index,{media}] of p.entries.entries()) {
    if (!media) continue
    const row=item(media)
    if (indexed && media.type==="song" && typeof row.occurrenceKey==="string" &&
        /^[A-Za-z0-9_-]{1,128}$/.test(row.occurrenceKey)) row.contextPosition=p.offset+index
    items.push(row)
  }
  return {revision:p.revision,items,
    next:p.next || (end<p.total?String(end):null)}
}
const post=(call,path,data)=>call("/"+path,{method:"POST",body:JSON.stringify(data)})
export default {
  name:"Example A", id:"org.example.a", identity:"Example.PierPlayer_a1b2c3d4e5f6g!App",
  auth:"pkce", capabilities:["source","browse","search","artwork","queue","track.play","account","queue.append","queue.next","queue.jump","shuffle","repeat","devices.list","devices.select","link.open","library.save","library.remove","storage.clear"], appLinks:[],
  authorize:"https://login.invalid/authorize", token:"https://login.invalid/token",
  api:"https://pier.invalid",
  scopes:"library catalog player.read player.write queue",
  // Every request the hooks below make. Fidenne shows them and lets no other out.
  requests:[
    ...["/me/saved","/collection/records","/me/lists","/contents/{nodeId}"].map(path=>
      ({for:["browse.children"],method:"GET",url:path+"?limit=3&offset={any}"})),
    {for:["search"],method:"GET",url:"/find?q={query}&limit=3&offsets={any}"},
    {for:["queue.get"],method:"GET",url:"/queue?limit={limit}"},
    {for:["source.listen"],method:"GET",url:"/state"},
    ...["play","pause","toggle","next","previous"].map(x=>
      ({for:["transport."+x,...x==="pause"?["source.yield"]:[]],method:"POST",url:"/"+x,body:{}})),
    {for:["transport.seek"],method:"POST",url:"/seek",body:{positionMs:"{positionMs}"}},
    // A song in its list, before the songs after it, or alone.
    ...[{position:"{position}",context_uri:"a:{contextRef}"},{context_uri:"a:{contextRef}"},
    ].map(x=>({for:["track.play"],method:"PUT",url:"/start",body:{...x,offset:{uri:"a:{trackRef}"}}})),
    ...[["a:{trackRef}","a:{following}"],["a:{trackRef}"]].map(tracks=>
      ({for:["track.play"],method:"PUT",url:"/start",body:{tracks}})),
    {for:["queue.append"],method:"POST",url:"/append",body:{ref:"{trackRef}"}},
    {for:["queue.next"],method:"POST",url:"/insert",body:{ref:"{trackRef}"}},
    {for:["queue.jump"],method:"POST",url:"/jump",body:{revision:"{revision}",position:"{position}"}},
    {for:["shuffle.set"],method:"POST",url:"/shuffle",body:{value:"{value}"}},
    {for:["repeat.set"],method:"POST",url:"/repeat",body:{value:"{value}"}},
    {for:["devices.list"],method:"GET",url:"/devices"},
    {for:["devices.select"],method:"POST",url:"/select",body:{id:"{id}"}},
    {for:["library.save"],method:"POST",url:"/save",body:{ref:"{trackRef}"}},
    {for:["library.remove"],method:"POST",url:"/remove",body:{ref:"{trackRef}"}}
  ],
  // The answers the documents show, with made-up values. The offline check uses them.
  samples:{
    "/me/saved":{revision:"0",offset:0,limit:3,next:null,entries:[{media:{type:"song",uri:"a:s1",name:"Sample",
      artists:[{name:"Artist"}],images:[{width:240,url:"https://pier.invalid/cover/s1"}],record:"Album",length:180000}}]}
  },
  // Return a list of root folders {id,kind,title}.
  async browseRoot() {
    return ["liked","playlists","albums"].map(id=>({id,role:id,kind:"folder",title:id}))
  },
  // Return {items,next} with an opaque string cursor or null.
  async browseChildren(call,key,cursor) {
    const path=({liked:"/me/saved",albums:"/collection/records",playlists:"/me/lists"})[key]
      || "/contents/"+encodeURIComponent(key)
    return page(await call(cursor && cursor.startsWith("https:")?cursor:
      path+"?limit=3&offset="+Number(cursor||0),{scope:"library"}),path.startsWith("/contents/"))
  },
  // Return {items,next} for requested kinds, preserving each continuation.
  async search(call,query,kinds,cursor) {
    const offsets=cursor?JSON.parse(cursor):Object.fromEntries(kinds.map(k=>[k,0]))
    const groups=await call("/find?q="+encodeURIComponent(query)+"&limit=3&offsets="+
      encodeURIComponent(JSON.stringify(offsets)),{scope:"catalog"})
    const items=[], next={}
    for (const kind of Object.keys(offsets)) {
      const p=page(groups[kind])
      items.push(...p.items)
      if (p.next) next[kind]=Number(p.next)
    }
    return {items,next:Object.keys(next).length?JSON.stringify(next):null}
  },
  // Return {url} for a public image of the requested size on api or extraOrigins.
  async artworkGet(call,ref,size) {
    const choices=JSON.parse(ref)
    const images=choices.filter(i=>Number.isFinite(i.width) && i.width>0).sort((a,b)=>a.width-b.width)
    return {url:(images.find(i=>i.width>=size)||images[images.length-1]||choices[0]).url}
  },
  // Return {items,source} with at most limit songs.
  async queueGet(call,limit) {
    const q=await call("/queue?limit="+limit,{scope:"queue"})
    return {items:q.upcoming.map(item),currentRef:q.current? id(q.current.uri):null,source:q.collection,complete:q.complete,revision:q.revision}
  },
  // Return state with track and optional format, or {available:false,playing:false,at:Date.now()}.
  async state(call) {
    const x=await call("/state",{scope:"player.read"})
    if (!x) return {available:false,playing:false,at:Date.now(),positionMs:0,durationMs:0,
      canSeek:false,canNext:false,canPrevious:false}
    return {shuffle:x.shuffle,repeat:x.repeat,available:true,playing:x.active,positionMs:x.offset,at:Date.now(),
      durationMs:x.current.length,track:item(x.current),canSeek:true,canNext:true,canPrevious:true}
  },
  // Return nothing after play/pause/toggle/next/previous/seek.
  async control(call,action,positionMs) {
    await call("/"+action,{scope:"player.write",method:"POST",body:JSON.stringify({positionMs})})
  },
  queueAppend:(call,ref)=>post(call,"append",{ref}),
  queueNext:(call,ref)=>post(call,"insert",{ref}),
  queueJump:(call,revision,position)=>post(call,"jump",{revision,position}),
  setShuffle:(call,value)=>post(call,"shuffle",{value}),
  setRepeat:(call,value)=>post(call,"repeat",{value}),
  devicesList:call=>call("/devices"),
  devicesSelect:(call,id)=>post(call,"select",{id}),
  librarySave:(call,ref)=>post(call,"save",{ref}),
  libraryRemove:(call,ref)=>post(call,"remove",{ref}),
  linkOpen(call,ref){return {uri:this.api+"/item/"+encodeURIComponent(ref)}},
  async trackPlay(call,ref,context,position,following) {
    // Liked has no service address. Send only the pressed song unless the host supplied following songs.
    if (context==="liked") context=undefined
    const options={method:"PUT",scope:"player.write",headers:{"content-type":"application/json"},
      body:JSON.stringify(context?{position,context_uri:address(context),offset:{uri:address(ref)}}:
        {tracks:[ref,...following||[]].map(address)})}
    await call("/start",options)
    return {mode:"started",follows:following?"yes":context?"context":"no"}
  }
}
