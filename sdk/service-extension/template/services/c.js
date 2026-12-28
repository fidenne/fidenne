// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: MIT-0
// YOUR SERVICE. Only declared capabilities are installed.
// call(path,{method,headers,body,scope}) returns JSON or null on 204.
// Use desktop alone without an API key.
export const desktop={
  id:"org.example.c",name:"Example C",identity:"Example.QuayPlayer_r1s2t3v4w5x6y!App",auth:"none",capabilities:[],appLinks:[]
}
export default {
  ...desktop, auth:"key", capabilities:["search"], api:"https://c.invalid",
  // Every request the hooks below make. Fidenne shows them and lets no other out.
  requests:[{for:["search"],method:"GET",url:"/search?q={query}&kinds={any}&cursor={any}"}],
  async search(call,query,kinds,cursor) {
    return call("/search?q="+encodeURIComponent(query)+"&kinds="+kinds.join(",")+"&cursor="+Number(cursor))
  },
  // Return {url} for a public image of the requested size.
  async artworkGet(call,ref,size) {},
}
