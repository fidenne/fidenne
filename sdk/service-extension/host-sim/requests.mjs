// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
// The rule of docs/dev/EXT-CONTRACT.md, "Declared requests", as the app applies
// it: rules() refuses a declaration, allowed() compares one request.
// requests.jsonl holds the cases both sides must answer alike.
export {allowed} from "./cases.js"

// operation: [ability, scope, values of the request, needed by a change]
const table={
  "browse.root":["browse","read"],"browse.children":["browse","read","nodeId cursor"],
  search:["search","read","query cursor"],"source.listen":["source","read"],
  "track.resolve":["resolve","read","trackRef"],"queue.get":["queue","read","limit"],
  "artwork.get":["artwork","artwork","artRef size"],"devices.list":["devices.list","read"],
  "link.open":["link.open","open","ref"],
  "track.play":["track.play","playback","trackRef contextRef position following","trackRef"],
  "transport.seek":["source","playback","positionMs","positionMs"],
  "queue.jump":["queue.jump","queue","revision position","revision position"],
  "shuffle.set":["shuffle","playback","value","value"],"repeat.set":["repeat","playback","value","value"],
  "devices.select":["devices.select","device","id","id"]
}
for (const k of ["transport.play","transport.pause","transport.toggle","transport.next",
  "transport.previous","source.yield"]) table[k]=["source","playback","",""]
for (const k of ["queue.append","queue.next","library.save","library.remove"])
  table[k]=[k,k.split(".")[0],"trackRef","trackRef"]
const words=x=>x?.split(" ").filter(Boolean)??[]
export const abilityOf=operation=>table[operation]?.[0]

const marks=/\{([A-Za-z]+)\}/g
const reads=["GET","HEAD"]
const check=ok=>{ if (!ok) throw Error("request not allowed in a declaration") }
const cut=url=>{ const i=url.indexOf("?"); return i<0?[url]:[url.slice(0,i),url.slice(i+1)] }
function used(text) {
  const all=[...text.matchAll(marks)]
  check(all.length<=1 && !/[{}]/.test(text.replace(marks,"")))
  return all[0]?.[1]
}

export function rules(list,scopes,scriptOrigins) {
  check(Array.isArray(list) && list.length<=64)
  check(list.filter(r=>r?.for?.includes?.("source.listen")).length<=1)
  for (const r of list) {
    check(r && typeof r==="object" && Object.keys(r).every(k=>["for","method","url","body"].includes(k)))
    check(Array.isArray(r.for) && r.for.length && r.for.every(o=>Object.hasOwn(table,o) && scopes.includes(table[o][1])))
    check(["GET","HEAD","POST","PUT","PATCH","DELETE"].includes(r.method) && typeof r.url==="string")
    const change=!reads.includes(r.method), names=new Set()
    const use=(name,splat=false)=>{
      if (!name) return
      check((name==="following")===splat)
      if (name==="any") check(!change)
      else if (name==="repeatState") {
        check(change && r.for.length===1 && r.for[0]==="repeat.set")
        names.add("value")
      }
      else names.add(name)
    }
    const sample=r.url.replace(marks,"x"), u=new URL(sample)
    check(u.href===sample && scriptOrigins.includes(u.origin) && r.url.startsWith(u.origin+"/") && !/[#\\\s]/.test(sample))
    const [path,query]=cut(r.url), parts=path.slice(u.origin.length+1).split("/")
    parts.forEach((part,i)=>{
      const name=used(part), text=part.replace(marks,"x")
      use(name)
      check(name!=="any" || part==="{any}")
      check(/^[A-Za-z0-9._~@:-]+$/.test(text) && !/^\.+$/.test(text) || !text && i===parts.length-1)
    })
    if (query!==undefined) {
      const keys=new Set()
      for (const part of query.split("&")) {
        const at=part.indexOf("="), key=part.slice(0,at), text=part.slice(at+1), name=used(text)
        check(at>0 && /^[A-Za-z0-9._~$-]+$/.test(key) && !keys.has(key))
        keys.add(key)
        use(name)
        check((name!=="any" || text==="{any}") && !text.includes(";"))
      }
    }
    const body=v=>{
      if (Array.isArray(v)) for (const x of v) {
        if (typeof x==="string") { const name=used(x); use(name,name==="following") } else body(x)
      } else if (v && typeof v==="object") {
        check(Object.keys(v).every(k=>!used(k)))
        Object.values(v).forEach(body)
      } else if (typeof v==="string") use(used(v))
    }
    if (Object.hasOwn(r,"body")) { check(change); body(r.body) }
    for (const o of r.for) {
      const [,,can,must]=table[o]
      const indexed=o==="track.play" && names.has("contextRef") && names.has("position")
      check(!change || indexed || must!==undefined && words(must).every(n=>names.has(n)))
      check([...names].every(n=>words(can).includes(n)))
    }
    check(!r.for.includes("source.listen") || !change && !r.url.includes("{"))
  }
  return list
}
