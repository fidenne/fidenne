// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
// Entry for the cases inside Fidenne's isolated runner. Fidenne supplies every
// file here except services/yours.js: adapter.js is template/main.js, and
// submission.js holds the declaration, the samples and the text of the script.
// One search request per case, one row per finding. Fidenne trusts none of it.
import {create} from "./adapter.js"
import service from "./services/yours.js"
import {CASES,runCase} from "./cases.js"
import {manifest,samples,source} from "./submission.js"
export default {
  hello({protocol}) { return {protocol,minor:0,capabilities:["search"]} },
  async search(name) {
    if (!CASES.includes(name)) return {items:[]}
    const rows=await runCase(name,{service:{...service,samples:{...service.samples,...samples}},create,manifest,source})
    return {items:rows.map((row,i)=>({ref:JSON.stringify(row),title:name,artist:"",album:"",occurrenceKey:String(i)}))}
  },
  shutdown() {}
}
