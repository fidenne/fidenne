# FIDENNE Core licensing

The **FIDENNE Core server as a whole**, including its source distribution
and covered executable forms, is licensed under the
[GNU General Public License, version 3 only](LICENSE) (GPL-3.0-only).
The same text is available in [LICENSES/GPL-3.0-only.txt](LICENSES/GPL-3.0-only.txt).
This includes the server-only source files listed below, the daemon,
the scan worker and the server administration tools.

## Source boundaries

| Scope | Terms |
| --- | --- |
| Project server sources and headers in `src/core/`, `src/daemon/`, `src/worker/`, `src/library/` and `src/cli/` | GPL-3.0-only, including new server-only contributions. |
| Client library and bridge in `clientlib/`, reference client in `client/`, SDK and shared project code in `src/common/`, `src/net/` and `src/platform/` | [Apache License, Version 2.0](LICENSES/Apache-2.0.txt). |
| Third-party code, implementation wrappers and dependencies | Each component keeps its own terms and attributions. See [third-party notices](THIRD_PARTY_NOTICES.md) and the component files. |
| Other files | Tools, tests and documentation retain their existing terms. Separately distributed products have their own licenses. |

On 2026-12-31 the project changed the license identifiers of its
server-only sources and headers from Apache-2.0 to GPL-3.0-only for
this distribution. Earlier Apache-2.0 grants remain in effect for
copies previously provided under those terms. Existing copyrights
and third-party notices are preserved.

## Selling and distributing the server

You may sell copies of the server and charge for support. Recipients
retain their rights to modify and redistribute covered work under GPLv3.
A sale does not remove the distribution obligations in
[GPLv3 sections 4 through 6 and 10](LICENSE).


Retain [NOTICE](NOTICE), the Apache license, GPL text, this scope guide,
component licenses and required attributions. Identify modified files
and relevant dates. When distributing a covered server binary, provide
the corresponding source under GPLv3 section 6, including the necessary
build and installation scripts. This project plans to offer matching
source alongside each server download.

The proprietary application is outside this source distribution. It
communicates with a separate server through the protocol. The server
license grants no rights to the application. See [CONTRIBUTING.md](CONTRIBUTING.md)
for the integration boundary and review process.
