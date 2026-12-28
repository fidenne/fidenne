// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: Apache-2.0
import {lstatSync,readFileSync,writeFileSync,renameSync} from "node:fs"
import {join} from "node:path"

const [folder,flag,...extra]=process.argv.slice(2)
if (!folder || (flag!==undefined && flag!=="--apply") || extra.length)
  throw Error("Usage: node update.mjs TEMPLATE [--apply]")
const target=join(folder,"main.js")
if (!lstatSync(target).isFile() || !lstatSync(join(folder,"services/yours.js")).isFile())
  throw Error("Expected a template with regular files")
const bytes=readFileSync(new URL("./template/main.js",import.meta.url))
if (bytes.equals(readFileSync(target))) console.log("Already current")
else {
  console.log("Replace",target)
  if (flag) {
    writeFileSync(target+".new",bytes,{flag:"wx"})
    renameSync(target+".new",target)
  }
}
