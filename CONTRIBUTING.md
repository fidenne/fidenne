# Contributing to FIDENNE Core

Read [the license scope](LICENSING.md) before opening a pull request.
Submit only changes you are authorized to contribute. Identify the
affected component, origin, applicable license, modifications and tests.
Preserve all copyright, attribution and third-party notices. Flag any
uncertain rights for review before inclusion.

## Server changes

The server as a whole and its server-only code use [GPL-3.0-only](LICENSE).
This applies to the project sources and headers in `src/core/`,
`src/daemon/`, `src/worker/`, `src/library/` and `src/cli/`.
Use this identifier in the appropriate comment syntax for original
server-only contributions.

    SPDX-License-Identifier: GPL-3.0-only

Keep server changes in the public server project. Preserve the original
terms of shared and third-party code. If a change crosses a license
boundary, identify the affected parts and request review before merging.

## Client, SDK and shared changes

Submit new project code for these components under [Apache-2.0](LICENSES/Apache-2.0.txt). Use
SPDX-License-Identifier: Apache-2.0 for new original files. Split changes
that touch both sides into independently reviewable patches. A protocol
change should include a description of compatibility and a test for
each affected side.

For example, an app can use clientlib/include/fidenne_core_client.h
through fidenne_core_client, or use the fidenne_core_bridge runtime.
The client connects to the separately running server using fidenne-core.1
and fidenne-stream.1. The reference client uses fid_net and fid_common.
Keep server-only source, private headers and linked server targets out
of the app, client, bridge, SDK and shared code. Check transitive build
dependencies as well as direct imports. Request review if the boundary
changes. This example grants no licensing exception.

Use synthetic test data. Exclude personal files, credentials, private
logs and unpublished application source from patches and issue reports.
