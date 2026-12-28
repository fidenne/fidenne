// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
// Static inventory only. No package imports or module resolution.
import {createHash} from "node:crypto"
import {lstatSync,opendirSync,readFileSync} from "node:fs"
import {join} from "node:path"
import {rules} from "./host-sim/requests.mjs"
import {validRegistrationHint,validRegistrationUrl} from "./host-sim/cases.js"

// JSON.parse validates syntax but collapses keys. Scan original string tokens
// as well so a second spelling of the same key cannot hide a declaration.
function declaration(data) {
  const source=new TextDecoder("utf-8",{fatal:true}).decode(data)
  const value=JSON.parse(source)
  const stack=[]
  for (const token of source.matchAll(/"(?:\\.|[^"\\])*"|[{}\[\]]/g)) {
    const t=token[0]
    if (t==="{" || t==="[") stack.push(new Set())
    else if (t==="}" || t==="]") stack.pop()
    else if (/^\s*:/.test(source.slice(token.index+t.length))) {
      const key=JSON.parse(t), keys=stack.at(-1)
      if (keys.has(key)) throw Error()
      keys.add(key)
    }
    if (stack.length>32) throw Error()
  }
  const fields=new Set(["protocol","kind","id","name","version","publisher",
    "entry","minApp","scopes","network","requests","settings","capture","appLinks",
    "auth","notice","contentPolicy"])
  const scopes=new Set(["read","playback","library","queue","device","open",
    "artwork","settings","storage","capture"])
  if (Object.keys(value).some(k=>!fields.has(k)) || !Array.isArray(value.scopes) ||
      !value.scopes.every(k=>scopes.has(k))) throw Error()
  return value
}

export function inspect(root) {
  const files=new Map()
  let total=0,count=0
  function visit(path,name) {
    const stat=lstatSync(path)
    if (stat.isSymbolicLink() || ++count>66) throw Error()
    if (stat.isDirectory()) {
      if (name && name!=="services") throw Error()
      const dir=opendirSync(path)
      try {
        for(let item; (item=dir.readSync());)
          visit(join(path,item.name),name?name+"/"+item.name:item.name)
      } finally {dir.closeSync()}
      return
    }
    if (files.size>=64 || !stat.isFile() || stat.nlink!==1 || files.has(name) ||
        (!/^(?:services\/)?[a-z0-9_-]{1,64}\.js$/.test(name) &&
         !["extension.json","extension.json.license"].includes(name)) ||
        /(^|\/)(con|prn|aux|nul|com\d|lpt\d)\./.test(name) ||
        stat.size>(name==="extension.json"?16384:1048576) ||
        (total+=stat.size)>4194304) throw Error()
    files.set(name,readFileSync(path))
  }
  visit(root,"")
  const manifest=declaration(files.get("extension.json"))
  if (manifest.protocol!==1 || manifest.kind!=="script" || !files.has(manifest.entry) ||
      !manifest.entry.endsWith(".js") || manifest.entry.includes("/") ||
      typeof manifest.id!=="string" || manifest.id.endsWith(".") || !/^[a-z0-9_-][a-z0-9_.-]{0,63}$/.test(manifest.id) ||
      /fidenne/i.test(manifest.id) || !Array.isArray(manifest.scopes)) throw Error()
  for(const label of [manifest.name,manifest.publisher??"unknown",manifest.notice??"none",
      ...(manifest.network??[]).map(n=>n.purpose),
      ...(manifest.settings??[]).map(n=>n.label),
      ...(manifest.capture??[]).map(n=>n.identity),
      ...(manifest.appLinks??[]).map(n=>n.identity)]) {
    if(typeof label!=="string" || !label.trim() || label!==label.trim() || label.length>80 ||
        /[\p{Cc}\p{Cf}]|fidenne/iu.test(label)) throw Error()
  }
  const origins=(manifest.network??[]).map(({origin})=>{
    const u=new URL(origin)
    if (origin!==u.origin || u.protocol!=="https:" ||
        !/^(?:[a-z0-9-]+\.)+[a-z][a-z0-9-]*$/.test(u.hostname) ||
        /\.(local|localhost|lan|arpa|home|internal)$/.test(u.hostname)) throw Error()
    return origin
  })
  if (manifest.auth) {
    const a=manifest.auth
    if (!["pkce","deviceCode","key"].includes(a.type) ||
        !Array.isArray(a.origins) || !a.origins.length || !a.origins.every(x=>origins.includes(x))) throw Error()
    const registrationUrl=a.registrationUrl, registrationHint=a.registrationHint
    if (a.type!=="pkce") {
      if (registrationUrl!==undefined || registrationHint!==undefined) throw Error()
    } else {
      if (registrationUrl!==undefined && !validRegistrationUrl(registrationUrl)) throw Error()
      if (registrationHint!==undefined &&
          (registrationUrl===undefined || !validRegistrationHint(registrationHint))) throw Error()
    }
    if (a.type!=="key") for(const address of [a.tokenUrl,a.type==="pkce"?a.authorizeUrl:a.deviceUrl]){
      const u=new URL(address)
      if (a.origins.includes(u.origin) || !address.startsWith(u.origin+"/") || !origins.includes(u.origin)) throw Error()
    }
  }
  const a=manifest.auth, login=[a?.tokenUrl,a?.authorizeUrl,a?.deviceUrl].filter(Boolean).map(x=>new URL(x).origin)
  rules(manifest.requests??[],manifest.scopes,origins.filter(x=>!login.includes(x)))
  const hash=createHash("sha256")
  for(const name of [...files.keys()].sort()){
    const data=files.get(name)
    hash.update(name+"\0"+data.length+"\0").update(data)
  }
  return {manifest,files:[...files.keys()],sha256:hash.digest("hex"),signature:"unchecked"}
}
if(import.meta.main) {
  try {
    console.log(JSON.stringify(inspect(process.argv[2]),null,2)
      .replace(/[^\x20-\x7e\n]/g,c=>"\\u"+c.charCodeAt(0).toString(16).padStart(4,"0")))
  } catch {console.error("Inspection refused"); process.exitCode=1}
}
