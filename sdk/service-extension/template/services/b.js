// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: MIT-0
// YOUR SERVICE. Only declared capabilities are installed.
// call(path,{method,headers,body,scope}) returns JSON or null on 204.
// Keep node ids opaque and identical between browseRoot, browseChildren and
// the declared {nodeId} path; never trim or merge an opaque id. Artwork urls
// must use api or an origin in extraOrigins.
// Offline examples use the same page shape that these hooks return.
const song={ref:"s1",title:"Harbor",artist:"Example Artist",album:"Tides"}
const album={kind:"album",id:"al1",title:"Tides"}
const playlist={kind:"playlist",id:"pl1",title:"Favorites"}
const artist={kind:"artist",id:"ar1",title:"Example Artist"}
export default {
  id:"org.example.b", name:"Example B", identity:"Example.HarborPlayer_h1j2k3m4n5p6q!App", auth:"deviceCode",
  capabilities:["browse","search","artwork","link.open"], appLinks:[{identity:"Example.HarborPlayer_h1j2k3m4n5p6q!App",route:"exampleb://track/{id}"}],
  api:"https://b.invalid", token:"https://login.invalid/token", device:"https://login.invalid/code", scopes:"catalog",
  // Every request the hooks below make. Fidenne shows them and lets no other out.
  requests:[
    {for:["browse.children"],method:"GET",url:"/list/{nodeId}?cursor={any}"},
    {for:["search"],method:"GET",url:"/search?q={query}&kinds={any}&cursor={any}"}
  ],
  samples:{
    "/list/liked":{items:[song]},
    "/list/playlists":{items:[playlist]},
    "/list/albums":{items:[album]},
    "/list/al1":{items:[song]},
    "/list/pl1":{items:[song]},
    "/list/ar1":{items:[album]},
    "/search":{items:[song,album,artist,playlist]}
  },
  // Return a list of root folders {id,kind,title,role}.
  async browseRoot(call) {
    return ["liked","playlists","albums"].map(id=>({id,kind:"folder",title:id,role:id}))
  },
  // Return {items,next} with an opaque string cursor or null.
  async browseChildren(call,id,cursor) {
    return call("/list/"+encodeURIComponent(id)+"?cursor="+Number(cursor))
  },
  // Return {items,next} for requested kinds, preserving each continuation.
  async search(call,query,kinds,cursor) {
    return call("/search?q="+encodeURIComponent(query)+"&kinds="+kinds.join(",")+"&cursor="+Number(cursor))
  },
  // Return {url} for a public image of the requested size on api or extraOrigins.
  async artworkGet(call,ref,size) { return {url:this.api+"/cover/"+encodeURIComponent(ref)+"?size="+size} },
  linkOpen(call,ref) { return {uri:"exampleb://track/"+encodeURIComponent(ref)} }
}
