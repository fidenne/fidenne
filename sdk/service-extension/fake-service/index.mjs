// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: MIT-0
const nodes=(type,count)=>Array.from({length:count},(_,i)=>({
  type,id:type+i,name:"Pier "+type+" "+(i+1)
}))
const playlists=nodes("playlist",3), albums=nodes("album",2), artists=nodes("artist",2)
const songs=nodes("song",12).map((x,i)=>({...x,artists,images:[240,1200,1600].map(width=>({width,url:"https://pier.invalid/cover/"+x.id+"?size="+width})),
  isrc:"XXABC26"+String(i).padStart(5,"0"),record:albums[i%2].name,length:180000,blocked:i===3}))
const baseLibrary={liked:songs.slice(0,6),playlists,albums}
for (const [i,p] of playlists.entries()) baseLibrary[p.id]=songs.slice(i,i+7)
// Duplicate the same recording with a separate upstream row identity.
baseLibrary.playlist0.push({...songs[1],rowId:"second-copy"})
for (const [i,a] of [...albums,...artists].entries())
  baseLibrary[a.id]=songs.filter((_,j)=>j%2===i%2)
const wire=({id,...x})=>({...x,uri:"a:"+id})
const catalog=[...songs,...albums,...artists,...playlists]

export async function start(shape="a") {
  let started=false
  const stats={requests:0}
  let context="liked",index=0,active=false,offset=0,last=Date.now()
  let order, revision=0, shuffle=false, repeat="off", device="desk", likedRevision=0
  const library={...baseLibrary,liked:[...baseLibrary.liked]}
  function contextRows(key) {
    const rows=library[key].slice()
    if (key.startsWith("playlist") && key!=="playlists") rows.splice(1,0,null)
    return rows
  }
  async function handle(req,res){
    const {pathname:path,searchParams:q}=new URL(req.url,"http://127.0.0.1")
    const send=(status,value,headers={})=>{
      res.writeHead(status,{"Content-Type":"application/json",...headers})
      res.end(typeof value==="string"?value:JSON.stringify(value))
    }
    let body=""
    for await (const part of req) body+=part
    if (path.startsWith("/cover/")) {
      res.writeHead(200,{"Content-Type":"image/png"})
      return res.end(Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=","base64"))
    }
    if (req.headers.authorization!=="Bearer fixture") return send(401,{})
    stats.requests++
    const matches=x=>x.name.toLowerCase().includes((q.get("q")||"").toLowerCase())
    if (shape!=="a") {
      const list=path==="/search"?catalog.filter(x=>matches(x)&&q.get("kinds").split(",").includes(x.type)):
        shape==="b" && path.startsWith("/list/") && library[path.slice(6)]
      if (!Array.isArray(list)) return send(404,{})
      const i=Number(q.get("cursor"))
      const items=list.slice(i,i+3).map(x=>x.type==="song"?
        {ref:x.id,title:x.name,artist:x.artists[0].name,album:x.record,durationMs:x.length,
          ...(shape==="b"?{artRef:x.id,format:{bits:24,sampleRateHz:192000,codec:"FLAC"}}:{}),
          ...(x.blocked?{playable:false,reason:"unavailable"}:{})}:
        {id:x.id,kind:x.type,title:x.name})
      return send(200,{items,next:i+3<list.length?String(i+3):null})
    }
    if (stats.requests===10) return send(429,{},{"Retry-After":"1"})
    const key=({"/me/saved":"liked","/collection/records":"albums","/me/lists":"playlists"})[path]
      || (path.startsWith("/contents/") && path.slice(10))
    const limit=Number(q.get("limit"))
    function page(list,offset) {
      return {offset,limit,total:list.length,entries:list.slice(offset,offset+limit).map(x=>({media:x&&wire(x)}))}
    }
    if (key) {
      if (!Array.isArray(library[key])) return send(404,{})
      const list=contextRows(key)
      const data=page(list,Number(q.get("offset")))
      for (const entry of data.entries) if (entry.media) {
        entry.media.occurrenceKey=key+"_"+(entry.media.rowId||entry.media.uri.slice(2))
      }
      if (key==="liked") {
        const end=data.offset+limit
        data.next=end<list.length?"https://pier.invalid"+path+"?limit="+limit+"&offset="+end:null
        delete data.total
      }
      data.revision=String(key==="liked"?likedRevision:0)
      return send(200,data)
    }
    if (path==="/find") {
      const groups={}
      for (const [kind,i] of Object.entries(JSON.parse(q.get("offsets"))))
        groups[kind]=page(catalog.filter(x=>matches(x)&&x.type===kind),i)
      return send(200,groups)
    }
    let p
    try { p=JSON.parse(body||"{}") } catch { return send(400,{}) }
    const sequence=()=>order || library[context].filter(x=>!x.blocked)
    const step=d=>{revision++; index=(index+d+sequence().length)%sequence().length; offset=0}
    const now=Date.now()
    if (active) offset+=now-last
    last=now
    if (offset>=sequence()[index].length) step(1)
    switch(path) {
      case "/devices": return send(200,{items:[{id:"desk",name:"Desk"},{id:"room",name:"Room"}],
        currentId:device,current:device==="desk"?"thisComputer":"elsewhere"})
      case "/select":
        if (!["desk","room"].includes(p.id)) return send(404,{})
        device=p.id; break
      case "/shuffle": shuffle=p.value; revision++; break
      case "/repeat": repeat=p.value; revision++; break
      case "/save": case "/remove": {
        const song=songs.find(x=>x.id===p.ref)
        if (!song) return send(404,{})
        library.liked=library.liked.filter(x=>x!==song)
        if (path==="/save") library.liked.push(song)
        likedRevision++
        return send(200,{saved:library.liked.includes(song)})
      }
      case "/append": case "/insert": {
        const song=songs.find(x=>x.id===p.ref&&!x.blocked)
        if (!song || !order) return send(404,{})
        order.splice(path==="/append"?order.length:index+1,0,song)
        revision++; break
      }
      case "/jump":
        if (!order || p.revision!==String(revision) || !Number.isInteger(p.position) ||
            p.position<0 || index+1+p.position>=order.length) return send(200,{mode:"unavailable"})
        step(p.position+1); active=true
        return send(200,{mode:"started"})
      case "/state": return started?send(200,{active,offset,shuffle,repeat,current:wire(sequence()[index])}):send(204,"")
      case "/queue": return send(200,{revision:String(revision),complete:sequence().length-index-1<=limit,collection:catalog.find(x=>x.id===context)?.name||"Liked",
        current:started?wire(sequence()[index]):null,upcoming:sequence().slice(index+1,index+1+Number(q.get("limit"))).map(wire)})
      case "/start": {
        if (req.method!=="PUT" || !p.context_uri?.startsWith("a:") && !Array.isArray(p.tracks)) return send(400,{})
        if (q.has("player")) return send(400,{})
        if (p.tracks) {
          const picked=p.tracks.map(uri=>songs.find(x=>"a:"+x.id===uri&&!x.blocked))
          if (!picked.length || picked.includes(undefined)) return send(404,{})
          order=picked; revision++; started=true; index=0; active=true; offset=0; break
        }
        // Only what the service itself lists has an address. "liked" is none.
        const id=p.context_uri.slice(2)
        if (!catalog.some(x=>x.id===id && x.type!=="song")) return send(404,{})
        const rows=contextRows(id)
        const playable=rows.filter(x=>x && !x.blocked)
        const selected=p.position==null?playable.find(x=>"a:"+x.id===p.offset?.uri):rows[p.position]
        if (!selected || selected.type!=="song" || "a:"+selected.id!==p.offset.uri) return send(404,{})
        const i=playable.indexOf(selected)
        if (i<0) return send(404,{})
        order=playable
        revision++
        started=true; context=id; index=i; active=true; offset=0; break
      }
      case "/pause": active=false; break
      case "/play": active=true; break
      case "/toggle": active=!active; break
      case "/seek":
        if (!Number.isInteger(p.positionMs)||p.positionMs<0||p.positionMs>=180000) return send(400,{})
        offset=p.positionMs; break
      case "/next": step(1); break
      case "/previous": step(-1); break
      default: return send(404,{})
    }
    send(204,"")
  }
  return {stats,origin:"https://fixture.invalid",async request(url,options){
    const req={url,method:options.method,headers:Object.fromEntries(new Headers(options.headers)),
      async *[Symbol.asyncIterator](){yield options.body||""}}
    let status,headers,result
    await handle(req,{writeHead(n,h){status=n;headers=h},end(body){
      result=new Response(body||null,{status,headers})
    }})
    return result
  }}
}
