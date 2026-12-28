# Live session chat

The package implements `session-chat@2` on the owned private-leader launch
already used by session wake. The original Grok TUI, the native leader and one
persistent native ACP client share the same native conversations. The packaged
`grok_session_bridge` owns those processes for the terminal lifetime; the
packaged adapter exposes the SDK chat channel. No second model conversation is
created for the chat view.

This implementation requires independent review and the focused package/native
Linux gate before its initial qualification can be claimed. The tests below are
part of the package, and their presence is not an executed test result.

## Supported launch and native evidence

Use an interactive native Grok executable exposing `--leader-socket`, native
ACP protocol 1, `agentInstanceId`, the resident roster and session-info methods,
and the event/input methods described below. The investigated stock Linux
x86_64 executable reported **1.0.106 (f5c6f2a85b5a)**. Its initialization,
resident metadata, input, queue acknowledgement, assistant chunks and completion
were observed with a controlled loopback model service. That earlier no-leader
observation is narrower than the owned-leader package test added here.

The source evidence is upstream
[`2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8`](https://github.com/xai-org/grok-build/tree/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8),
also recorded under `session_chat` in
[`upstream_contract.json`](../package/provenance/upstream_contract.json).
This snapshot records evidence, not an upper version bound. Runtime replies are
structurally validated and missing interfaces produce explicit unavailability.

The launch permits `--model`/`-m`, `--effort`/`--reasoning-effort`,
`--always-approve`, `--resume`/`-r` and `--session-id`/`-s`. An initial prompt
prepared by `interactive-initial-prompt@1` is forwarded unchanged. Original
profile/account, cwd, managed hooks, model choice and meaningful arguments remain
part of the original launch. Unknown flags and native options whose leader
semantics differ retain the ordinary launch with chat unavailable. The bridge
does not enable experimental settings, MCP Apps, or broader permissions.

Chat and wake offers are independent. When both are offered, their preparation
bindings name the same authenticated private endpoint and the same original
native processes. A chat-only offer also works. A prepared binding does not
claim that a native conversation already exists.

## Selection, retention and termination

`list` uses unscoped `_x.ai/sessions/list` and offers only resident, live,
local-origin actors from that private leader. Saved dormant sessions and remote
inventory are excluded. Pages use a bounded roster snapshot. The user selects
one candidate ID explicitly; there is no automatic first-candidate selection.

`open` rechecks that exact resident actor and sends `_x.ai/session/info`. In the
native leader this subscribes the persistent ACP client to that actor. It does
not issue `session/new`, `session/load` or `session/resume`. The returned chat
stream is permanently bound to the selected native ID, launch token, native
process instance and host subscription ID.

The supported topology matters. The original TUI's ordinary conversation/tab
close unregisters its active-session file. It does not call native actor close.
The leader evicts an actor after its last subscriber leaves; the owned ACP
client remains subscribed while this launch is alive. Therefore `/new` or
switching the terminal's active conversation does not silently retarget an
existing chat stream or require a cold resume. The bridge exits and settles its
owned processes when the original TUI or leader exits. Native removal, control
loss, replayed initialization, changed process identity or an exhausted bound
ends chat authority explicitly. It never reconnects to restore a selected actor.

These facts follow from the native
[leader router](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-shell/src/leader/server.rs)
and
[TUI lifecycle](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-pager/src/app/dispatch/session/lifecycle.rs).
An unrelated additional ACP client issuing close/resume against the private
leader is outside this launch topology. A probe of that different topology does
not establish an impossibility for this integration.

Closing the chat view closes only that SDK stream. The terminal and its actor
remain alive. A fresh subscription can select the same resident actor and
replay events retained by the adapter. A closed subscription ID cannot reopen,
and an ID reused with another target or conversation is rejected. Operation
receipts admitted under a closed subscription retain their original meaning.

The adapter keeps the first successful list or open connection until its
event reader exits. This also covers the interval before the first event read.
An unsuccessful first request leaves no event queue for that caller. When the
reader disconnects, the bridge releases queued events and retires chat for
that launch. The original terminal and native wake continue independently.

## Native events and history coverage

The ACP connection supplies `session/update`, `_x.ai/session/update`, native
queue notifications, prompt completion and pending/resolved interaction events.
The adapter reads the event queue in pages through short held private requests.
An idle event read produces no native RPC. Host observation uses
`Session_chat_channel`'s acknowledged pages, one outstanding page and 60-second
held observe contract. There is no transcript polling, terminal scraping,
repeated history export or native history sampling.

History coverage is **retained window**, starting when this adapter subscribes.
The source does not offer a qualifying initial full-history snapshot in this
route; `session/load` would perform an attach/cold-load and change native client
configuration. The adapter retains its captured event window across chat view
toggles, whole and for as long as the terminal session lives.

Native event IDs deduplicate streamed chunks. Contiguous text chunks within one
native turn/content kind preserve one ordered block, including intact Markdown,
code and Mermaid source. Native prompt IDs bind turns and user echo; tool-call
IDs bind tool activity/results. Native completion supplies completion state.
Tool values remain structured, with larger values in immutable resource bytes.
Native media is registered as opaque resources; a URI in native metadata grants
no arbitrary file or network read authority.

### Native history editing limit

The retained window is the captured live event sequence. It is not a mirror of
Grok's current edited history. Explicit terminal rewind is outside this chat
qualification: upstream `handle_rewind` persists `RewindMarker` through
`persist_xai_update_only`, and the extension replies to its initiating caller;
it does not publish that marker to the subscribed live observer. See
[rewind handling](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-shell/src/session/acp_session_impl/rewind.rs)
and the
[rewind extension](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-shell/src/extensions/rewind.rs).
Likewise, a no-output cancel reports native cancellation without identifying
its internal rewind distinction to the observer. Chat preserves that cancelled
event rather than claiming it was removed from model history. Ordinary native
turn cancellation and pending-request withdrawal remain represented.

Complete rewind/reset parity needs a native live history-revision/reset event
or a supported event-triggered read-only snapshot. It must not be implemented
by transcript polling or a cold load. Keep explicit rewind/history editing in
the original terminal; this remains a specific parity gap in the implementation.

## Input and native interactions

| Feature | Native operation and result |
|---|---|
| Human text | `session/prompt` on the selected actor, with a correlated native `promptId` and `verbatim:true` |
| Image input | ACP image content, enabled only when initialization advertises image input |
| File input | ACP embedded-resource content, enabled only when initialization advertises embedded context; bytes come from the host's native file selection |
| Permission | Exact `session/request_permission` request ID and native option ID; cancellation is a native cancelled outcome |
| Native question | `_x.ai/ask_user_question`; typed single/multiple choices map back to native question text and option labels |
| Plan | `_x.ai/exit_plan_mode`; approve, abandon or cancel through its reverse response |
| MCP form | `_x.ai/mcp/elicit` native requested schema, including the shared scalar-root wrapper |
| MCP URL elicitation | Native URL plus accept/cancel response; the URL is display/navigation data, not resource-read authority |
| Resource output | Embedded native image/audio/file bytes and large structured tool/request data, read through bounded opaque references |

Permission, question, plan and elicitation authority requires a matching native
pending-interaction guard and reverse RPC. Resolution withdraws that exact
request; a late reverse RPC after withdrawal cannot revive it. Integer and
string JSON-RPC IDs remain distinct. New request IDs distinguish successive waits
using the same tool-call ID. Responses never become ordinary prompt text.

Text admission is confirmed by Grok's queue event or successful prompt result,
not by writing IPC bytes and not by model completion. Native reverse responses
have no winner acknowledgement: a response dispatched to ACP returns
**uncertain** even if a later native event shows that the request disappeared.
A competing terminal response can win. The SDK ledger and native receipt ledger
prevent the same operation from dispatching twice; conflicting operation-ID
reuse is rejected. An uncertain response is never retried under a fresh ID.

The SDK serializes the first nonblocking private write against subscription
retirement. The bridge then checks the selected stream and native pending
request immediately before native dispatch. Each operation and late result
retains its original stream/operation identity. Source loss after dispatch is
uncertain, and neither a queued write nor a disappearing request is relabelled
as successful completion.

Immediately before handing a prompt or answer to the native writer, the
bridge checks for caller departure. A cancelled or expired request observed
at that point leaves no pending line. Once committed, the bridge finishes
the line even if the caller leaves before its receipt. A native failure or
stall still ends control. The writer needs a successful send on POSIX or a
completed piece of up to 64 KiB on Windows within each 250 ms wait.

The four-second submission deadline includes writing time. On Windows the
bridge continues checking admission during a write. POSIX finishes the write
and processes any buffered acknowledgement before checking admission again.
A long write can therefore return uncertain even if the line later reaches
Grok. Later events still appear in chat and cannot revise a settled receipt.

The adapter and bridge ship together. Empty records before a private reply
indicate completed native writes. During a multi-piece chat write the bridge
also signals movement on the admitted reader's original connection. A chat
exchange discards old indications before waiting and uses new ones to renew
its six-second idle wait, including while another caller has the request
slot. These one-way signals carry no content and require no acknowledgement.
The bridge still observes reader departure independently of any request.

Question free-text/annotation controls and plan interview/chat controls stay in
the original TUI; chat exposes the native listed-choice and plan-decision paths.
Audio composer input is unavailable. MCP Apps/widgets and `app_action` are
unavailable in this supported launch; the control initialization does not opt in
to the native experimental App route. No generic App capability is inferred
from the shared renderer.

## Bounds and ownership

The existing private Unix socket / Windows named-pipe endpoint retains its
launch token, same-user checks, private permissions and original process
custody. No new TCP listener or Node sidecar is installed. Alongside the retained
reader connection, the bridge serves one private request at a time per launch.
SDK channels multiplex host observes. The short held event read yields to native
lifecycle hook delivery and mutations.

Other operations can still report busy or unavailable if they cannot obtain
the adapter's I/O lock during a drain. A locally closed view stays closed
even if the bridge could not receive its close request. Independent wake
requests have their own waits. A written notification without a receipt
remains uncertain.

The private endpoint reads each message in pieces. Grok's
[stdio client](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-pager-bin/src/main.rs#L1192-L1208)
strips the line terminator. The
[leader protocol](https://github.com/xai-org/grok-build/blob/2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8/crates/codegen/xai-grok-shell/src/leader/protocol.rs#L104-L135)
allows up to 64 MiB for the JSON frame including the escaped ACP payload.
Sending a larger frame loses the connection. The bridge refuses an oversized
prompt or answer with `payload_too_large` before writing it. A refused answer
leaves the question open. Wake and chat consume the same parsed native lines,
including large media and tool events. On POSIX a ready native socket wakes
the bridge immediately between read batches. The adapter reads selected
attachments as regular files through the shared file reader.

The bridge pages events in groups of up to 64 frames or 8 MiB. A longer frame
travels alone. The adapter retains the events across views and publishes only
the rows changed by each event. The SDK mutation ledger and the native launch's
receipt ledger continue to govern operation replay.

## Qualification and example

In Logonomic, launch a supported Grok command in a terminal, open the shared chat
view, refresh the live conversation picker, and explicitly choose the resident
conversation. Send a human message in chat. Use the original terminal's `/new`
command and confirm that chat still names the selected earlier conversation.
Close/reopen chat and choose that resident conversation again to see retained
native events. Respond to native questions through the typed controls. If chat
reports source loss, start a new supported launch. An ordinary view close can
reselect a currently live conversation under a fresh stream.

The focused package tests cover the following paths.

- `grok_wake_traffic_tests` checks a large native update before a wake write
  and before the queue acknowledgement, then inspects the session again.
- `grok_delivery_tests` runs the packaged adapter and bridge against a local
  peer with two views, paced and stalled reads, timely and late submission
  confirmations and SDK cancellation after the first native read. It cancels
  a pending submit on Windows and a pending form response on POSIX.
- `grok_chat_tests`: native-protocol/projection fixtures for resident selection,
  event replay/idle behavior, admission/deduplication, request withdrawal,
  uncertainty, intact long Markdown, completion, structured resources and
  cancellation. These fixtures do not execute stock Grok.
- `grok_wake_package_tests`: the SDK Host_simulator starts the actual installed
  package, negotiates its sidecar/hello, and checks shared wake/chat preparation,
  chat-only preparation, resume preparation and unavailable absent runtime.
- `grok_chat_stock_runtime_tests`: Linux stock executable plus actual packaged
  adapter and session bridge; an original TUI under a PTY and a local model
  service exercise selection, native streaming/input, terminal `/new` retention,
  native question response, withdrawal/stale action, image/file input, opaque
  image resources, view reopening, observe cancellation and native process exit.
  It records version, binary SHA-256, adapter/model frames and a receipt.

The stock test uses `GROK_STOCK_RUNTIME_EXECUTABLE` or an installed `grok`. On
GitHub Actions, absence selects xAI's official current stable artifact and
records its exact identity. Outside CI, an absent executable returns CTest skip
77 explicitly. Download or runtime failures on the selected Linux CI gate fail
the gate; they are not converted into fixture passes.

Initial local owned-leader execution was blocked by `AF_UNIX` socket creation
returning `EPERM`, including a minimal bind in both workspace and `/tmp`. The
prepared remote gate is the existing private Logonomic
`logonomic-provider-preflight.yml`, `provider=grok`, `platform=linux-x86_64`,
`tests=''`. Empty tests runs provider-prefixed checks and the actual package
export/validation/staging path. Independent review and reviewed publication
precede dispatch. No duplicate local package build was substituted.

No actual Logonomic application/renderer run, authenticated external model,
stock permission/form/URL callback, native App, Windows or macOS qualification
is claimed by the initial source checkpoint. Those are distinct from protocol
fixtures and from the prepared Linux native/package test.
