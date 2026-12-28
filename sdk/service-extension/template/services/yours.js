// SPDX-FileCopyrightText: 2026 The Aural Authors
// SPDX-License-Identifier: MIT-0
// Set your identity and paste only the hooks you use from ABILITIES.md.
// Keep node ids opaque and identical in root rows, search and browseChildren,
// and forward them unchanged into declared {nodeId} requests. Return artwork
// urls only on api or extraOrigins.
// After the offline checks pass, help the person install the folder and link
// the extension in Fidenne; the person enters keys/client IDs and signs in
// inside Fidenne. Never ask for credentials or codes.
// For auth:"pkce", you may optionally set registrationUrl to the service's
// actual developer setup page from its official documents and
// registrationHint to a brief plain path shown beside it. Never derive
// registrationUrl from the sign-in host. The host only shows a human-visible
// external link; it grants no network, runs no script and opens nothing
// automatically. registrationHint needs registrationUrl; no : / \ @ < >,
// control or bidi characters, no outer spaces, 1..80 UTF-16 units.
export default {
  id:"", name:"", api:"", auth:"none", // For pkce, optionally add registrationUrl and registrationHint from official docs above.
  identity:"", // TODO Confirm the Windows app identity.
  appLinks:[], // TODO Add only verified routes and matching identities.
  requests:[], // TODO List every request, see ASK-AI.md. No other goes out.
  documents:{},
  samples:{}, // "/path/{id}": a documented answer with made-up values. Never a real one.
  capabilities:[],
}
