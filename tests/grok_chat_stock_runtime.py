#!/usr/bin/env python3
"""Linux stock Grok + shipped adapter/session bridge, with a local model service.

This is not Logonomic's actual application/renderer check. The package gate also
runs the SDK Host_simulator test, which validates custody and sidecar negotiation.
No protocol process substitutes for Grok in this test.
"""

import argparse
import base64
import fcntl
import gzip
import hashlib
import json
import os
from pathlib import Path
import platform
import pty
import queue
import re
import shutil
import signal
import struct
import subprocess
import sys
import termios
import threading
import time
import urllib.request
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def nonce():
    return uuid.uuid4().hex


def stock_runtime(directory):
    selected = os.environ.get("GROK_STOCK_RUNTIME_EXECUTABLE") or shutil.which("grok")
    if selected:
        return Path(selected).resolve(), "installed"
    if os.environ.get("GITHUB_ACTIONS") != "true":
        print("SKIP: stock Grok is absent; set GROK_STOCK_RUNTIME_EXECUTABLE. No native runtime check ran.")
        raise SystemExit(77)
    # Same stable pointer and artifact naming as xAI's supported installer.
    base = "https://storage.googleapis.com/grok-build-public-artifacts/cli"
    with urllib.request.urlopen(base + "/stable", timeout=30) as response:
        version = response.read(256).decode().strip()
    require(re.fullmatch(r"\d+\.\d+\.\d+(?:-[A-Za-z0-9._]+)?", version), "invalid xAI stable pointer")
    machine = {"x86_64": "x86_64", "aarch64": "aarch64"}.get(platform.machine())
    require(machine is not None, "unsupported native test architecture")
    url = f"{base}/grok-{version}-linux-{machine}.gz"
    archive = directory / "grok.gz"
    total = 0
    with urllib.request.urlopen(url, timeout=60) as response, archive.open("wb") as output:
        while block := response.read(1024 * 1024):
            total += len(block)
            require(total <= 256 * 1024 * 1024, "native archive exceeds bound")
            output.write(block)
    binary = directory / "grok"
    total = 0
    with gzip.open(archive, "rb") as source, binary.open("wb") as output:
        while block := source.read(1024 * 1024):
            total += len(block)
            require(total <= 512 * 1024 * 1024, "native executable exceeds bound")
            output.write(block)
    binary.chmod(0o700)
    archive.unlink()
    return binary, url


class Adapter:
    def __init__(self, package, directory):
        self.log = (directory / "adapter-frames.jsonl").open("w")
        self.errors_path = directory / "adapter-stderr.txt"
        self.errors = self.errors_path.open("w")
        self.process = subprocess.Popen([str(package / "adapter/grok_adapter")], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=self.errors, text=True)
        self.frames = queue.Queue()
        self.pending = {}
        self.next_id = 0

        def read():
            for line in self.process.stdout:
                require(len(line) <= 4 * 1024 * 1024, "oversized adapter frame")
                value = json.loads(line)
                self.log.write(json.dumps(value) + "\n")
                self.log.flush()
                self.frames.put(value)
            self.frames.put({"type": "eof"})

        self.reader = threading.Thread(target=read, daemon=True)
        self.reader.start()
        self.send({"type": "hello", "core_protocol_generations": [1], "package_id": "logonomic.cli.grok",
                   "generation_digest": "a" * 64, "generation_nonce": nonce(),
                   "limits": {"max_frame_bytes": 4194304, "max_json_depth": 32,
                              "max_in_flight_requests": 64, "max_progress_frames_per_request": 9223372036854775807},
                   "host": {"product": "grok-stock-package-test", "version": "1"}})
        require(self.frames.get(timeout=10)["type"] == "hello", "packaged adapter hello missing")
        capabilities = self.frames.get(timeout=10)
        require({"capability_id": "session-chat", "version": 2} in capabilities.get("capabilities", []),
                "packaged adapter did not negotiate session-chat@2")
        sidecar = json.loads((package / "capabilities/session-chat@2.json").read_text())
        require(sidecar["version"] == 2 and sidecar["capability_id"] == "session-chat", "chat sidecar mismatch")

    def send(self, value):
        self.process.stdin.write(json.dumps(value, separators=(",", ":")) + "\n")
        self.process.stdin.flush()

    def begin(self, operation, payload, capability="session-chat", version=2, deadline=65000):
        self.next_id += 1
        identity = "r" + str(self.next_id)
        self.send({"type": "invoke", "request_id": identity, "capability_id": capability, "version": version,
                   "operation": operation, "payload": payload, "deadline_ms": deadline})
        return identity

    def wait(self, identity, timeout=70, success=True):
        deadline = time.monotonic() + timeout
        while identity not in self.pending:
            frame = self.frames.get(timeout=max(0.01, deadline - time.monotonic()))
            if frame["type"] == "eof":
                try:
                    status = self.process.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    status = self.process.poll()
                with self.errors_path.open("rb") as errors:
                    errors.seek(0, os.SEEK_END)
                    errors.seek(max(0, errors.tell() - 16384))
                    diagnostic = errors.read(16384).decode("utf-8", errors="replace")
                raise AssertionError(f"packaged adapter closed output (status {status}): {diagnostic}")
            if frame["type"] == "result":
                self.pending[frame["request_id"]] = frame
        frame = self.pending.pop(identity)
        if success:
            require(frame["status"] == "success", f"adapter operation failed: {frame}")
            return frame["payload"]
        return frame

    def invoke(self, operation, payload, **kwargs):
        return self.wait(self.begin(operation, payload, **kwargs))

    def close(self):
        if self.process.poll() is None:
            try:
                self.send({"type": "shutdown", "grace_ms": 5000})
            except BrokenPipeError:
                pass
        try:
            self.process.stdin.close()
        except BrokenPipeError:
            pass
        try:
            self.process.wait(timeout=7)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=5)
        self.reader.join(timeout=5)
        self.process.stdout.close()
        self.errors.close()
        self.log.close()


class Model(BaseHTTPRequestHandler):
    requests = []
    output = None
    lock = threading.Lock()
    markdown = "# Native answer\n\n```python\nprint('grok')\n```\n\n```mermaid\nflowchart TD\nA --> B\n```\n"

    def log_message(self, *_):
        pass

    def reply(self, body, content_type="application/json"):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(json.dumps({"data": [{"id": "fixture", "object": "model", "context_window": 32768}]}).encode())

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        require(length <= 16 * 1024 * 1024, "local model request exceeds test bound")
        body = json.loads(self.rfile.read(length))
        with self.lock:
            self.requests.append({"path": self.path, "request": body})
            self.output.write(json.dumps(self.requests[-1]) + "\n")
            self.output.flush()
        messages = body.get("messages", [])
        last_user = max((i for i, message in enumerate(messages) if message.get("role") == "user"), default=-1)
        text = json.dumps(messages[last_user].get("content", "")) if last_user >= 0 else ""
        answered = any(message.get("role") == "tool" for message in messages[last_user + 1:])
        question = "CHAT_QUESTION_PROBE" in text and not answered
        if question:
            delta = {"role": "assistant", "tool_calls": [{"index": 0, "id": "fixture-question", "type": "function",
                     "function": {"name": "ask_user_question", "arguments": json.dumps({"questions": [
                         {"question": "Which fixture target?", "options": [
                             {"label": "Staging", "description": "The local staging fixture"},
                             {"label": "Production", "description": "A second local choice"}], "multi_select": False}]})}}]}
            reason = "tool_calls"
            deltas = [delta]
        else:
            text = "Question answered by native Grok.\n" if answered else self.markdown
            deltas = [{"role": "assistant", "content": text[:20]}, {"content": text[20:]}]
            reason = "stop"
        if body.get("stream"):
            chunks = [{"id": "local-completion", "object": "chat.completion.chunk", "choices": [
                       {"index": 0, "delta": delta, "finish_reason": None}]} for delta in deltas]
            chunks.append({"id": "local-completion", "object": "chat.completion.chunk", "choices": [
                {"index": 0, "delta": {}, "finish_reason": reason}]})
            data = ("".join("data: " + json.dumps(chunk) + "\n\n" for chunk in chunks) + "data: [DONE]\n\n").encode()
            self.reply(data, "text/event-stream")
        else:
            message = {"role": "assistant", "content": self.markdown}
            self.reply(json.dumps({"id": "local-completion", "object": "chat.completion", "choices": [
                {"index": 0, "message": message, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 10, "completion_tokens": 20, "total_tokens": 30}}).encode())


class View:
    def __init__(self, adapter, stream):
        self.adapter, self.stream, self.cursor = adapter, stream, ""
        self.records, self.requests = {}, {}
        self.order = []
        self.pages = []

    def observe(self):
        batch = self.adapter.invoke("observe", {"stream_id": self.stream, "cursor": self.cursor, "limit": 16, "window_ms": 60000})
        return self.consume(batch)

    def consume(self, batch):
        self.pages.append(batch)
        self.cursor = batch["cursor"]
        require(batch["history_coverage"] == "retained_window", "native history coverage overstated")
        for change in batch["changes"]:
            kind = change["kind"]
            if kind == "reset":
                self.records.clear()
                self.requests.clear()
                self.order.clear()
            elif kind == "upsert":
                record_id = change["record"]["id"]
                self.records[record_id] = change["record"]
                if record_id in self.order:
                    self.order.remove(record_id)
                after = change["after_id"]
                require(not after or after in self.order, "ordered change lost its predecessor")
                self.order.insert(self.order.index(after) + 1 if after else 0, record_id)
            elif kind == "append_text":
                self.records[change["id"]]["text"] += change["text"]
                self.records[change["id"]]["revision"] = change["revision"]
            elif kind == "request_upsert":
                self.requests[change["request"]["id"]] = change["request"]
            elif kind == "request_remove":
                self.requests.pop(change["id"], None)
            elif kind == "remove":
                self.records.pop(change["id"], None)
                if change["id"] in self.order:
                    self.order.remove(change["id"])
        return batch

    def until(self, condition, timeout=60):
        deadline = time.monotonic() + timeout
        while not condition():
            require(time.monotonic() < deadline, "native event condition timed out")
            self.observe()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--package", required=True, type=Path)
    parser.add_argument("--evidence", required=True, type=Path)
    args = parser.parse_args()
    require(sys.platform == "linux", "stock-runtime probe is Linux-only")
    args.evidence.mkdir(parents=True, exist_ok=True)
    directory = args.evidence.resolve()
    binary, source = stock_runtime(directory)
    version = subprocess.check_output([str(binary), "--version"], text=True, timeout=15).strip()
    digest = hashlib.file_digest(binary.open("rb"), "sha256").hexdigest()
    print(json.dumps({"runtime": version, "sha256": digest, "source": source}), flush=True)
    profile, workspace = directory / "profile", directory / "workspace"
    profile.mkdir(exist_ok=True)
    workspace.mkdir(exist_ok=True)
    subprocess.run(["git", "init", "-q", str(workspace)], check=True)
    Model.output = (directory / "model-requests.jsonl").open("w")
    server = ThreadingHTTPServer(("127.0.0.1", 0), Model)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    endpoint = f"http://127.0.0.1:{server.server_port}/v1"
    (profile / "config.toml").write_text(
        f'[endpoints]\nmodels_base_url = "{endpoint}"\ncli_chat_proxy_base_url = "{endpoint}"\n'
        '[models]\ndefault = "fixture"\n'
        f'[model.fixture]\nmodel = "fixture"\nbase_url = "{endpoint}"\n'
        'api_key = "local-fixture-key"\ncontext_window = 32768\n')
    (profile / "trusted_folders.toml").write_text(f'[folders.{json.dumps(str(workspace))}]\ntrusted = true\n')
    brief = directory / "brief.txt"
    brief.write_text("Local stock runtime qualification fixture.\n")
    environment = {key: os.environ[key] for key in ("PATH", "HOME", "LANG", "TMPDIR", "SHELL") if key in os.environ}
    environment.update({"GROK_HOME": str(profile), "XAI_API_KEY": "local-fixture-key", "TERM": "xterm-256color",
                        "NO_PROXY": "127.0.0.1,localhost"})
    launch_environment = {"platform": "linux-x86_64", "effective_environment": environment}
    session = str(uuid.uuid4())
    native_argv = [str(binary), "--model", "fixture", "--session-id", session]
    adapter = Adapter(args.package.resolve(), directory)
    terminal = None
    master = None
    try:
        patch = adapter.invoke("prepare", {
            "launcher": {"script_body": " ".join(native_argv), "runner_key": "direct", "environment_text": ""},
            "launcher_argv": native_argv, "working_directory": str(workspace), "title_instruction": "", "declared_assets": [],
            "launch_environment": launch_environment,
            "account_context": {"version": 2, "adapter_account_key": "profile-" + hashlib.sha256(str(profile).encode()).hexdigest(),
                                "profile_path": str(profile)},
            "initial_prompt": {"version": 1, "text": "BOOTSTRAP_NATIVE_CHAT", "referenced_file": str(brief)},
            "session_chat": {"version": 2}}, capability="launch-preparation", version=3)
        require(patch["session_chat"]["available"], "stock runtime did not prepare chat")
        require("session_wake" not in patch, "chat-only preparation invented a wake offer")
        require(Path(patch["argv"][0]).resolve() == (args.package / "helpers/grok_session_bridge").resolve(),
                "launch did not use shipped original-runtime owner")
        for key in patch["environment"]["unset"]:
            environment.pop(key, None)
        environment.update(patch["environment"]["set"])
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 160, 0, 0))
        terminal = subprocess.Popen(patch["argv"], cwd=workspace, env=environment,
                                    stdin=slave, stdout=slave, stderr=slave, start_new_session=True)
        os.close(slave)
        terminal_log = (directory / "terminal.bin").open("wb")

        def drain_terminal():
            try:
                while data := os.read(master, 65536):
                    terminal_log.write(data)
                    terminal_log.flush()
            except OSError:
                pass

        threading.Thread(target=drain_terminal, daemon=True).start()
        target = {"session": {"provider_session_id": session, "working_directory": str(workspace),
                              "launcher_argv": patch["argv"], "launch_environment": launch_environment},
                  "correlation": {"version": 1, "transition_nonce": nonce()}, "binding": patch["session_chat"]["binding"]}
        deadline = time.monotonic() + 60
        while True:
            require(terminal.poll() is None, "original TUI/leader exited during startup")
            listed = adapter.invoke("list", target | {"cursor": "", "limit": 32})
            if listed.get("available") and any(item["id"] == session for item in listed["candidates"]):
                break
            require(time.monotonic() < deadline, f"original TUI did not create selected resident session: {listed}")
            time.sleep(0.2)
        stream = nonce()
        opened = adapter.invoke("open", target | {"subscription_id": stream, "conversation_id": session})
        require(opened.get("available") and opened["conversation_id"] == session, "explicit original conversation open failed")
        view = View(adapter, stream)
        view.observe()
        submission = {"stream_id": stream, "operation_id": nonce(), "inputs": [{"kind": "text", "text": "CHAT_STREAM_PROBE"}]}
        accepted = adapter.invoke("submit", submission)
        require(accepted["disposition"] == "accepted" and accepted.get("receipt"), "native queue did not acknowledge chat text")
        require(adapter.invoke("submit", submission) == accepted, "native input receipt was not replayed")
        turn = "turn-" + hashlib.sha256(accepted["receipt"].encode()).hexdigest()
        view.until(lambda: any(record["text"] == Model.markdown and record["state"] == "completed" and record["turn_id"] == turn
                               for record in view.records.values()))
        require(any("CHAT_STREAM_PROBE" in record["text"] and record["role"] == "user"
                    for record in view.records.values()), "native user-message echo missing")
        require(terminal.poll() is None, "switching to chat terminated the original TUI")

        # Change the terminal's current conversation through its own UI. The
        # already selected chat actor must remain alive and must not retarget.
        os.write(master, b"/new\r")
        time.sleep(0.3)
        os.write(master, b"TUI_SECOND_CONVERSATION\r")
        deadline = time.monotonic() + 30
        while True:
            listed = adapter.invoke("list", target | {"cursor": "", "limit": 32})
            other = [item["id"] for item in listed.get("candidates", []) if item["id"] != session]
            if other:
                break
            require(time.monotonic() < deadline, "terminal /new did not create its second native conversation")
            time.sleep(0.2)
        require(any(item["id"] == session for item in listed["candidates"]), "selected actor did not survive terminal navigation")
        question_submission = {"stream_id": stream, "operation_id": nonce(),
                               "inputs": [{"kind": "text", "text": "CHAT_QUESTION_PROBE"}]}
        require(adapter.invoke("submit", question_submission)["disposition"] == "accepted", "selected retained actor did not accept input")
        view.until(lambda: bool(view.requests))
        pending = next(iter(view.requests.values()))
        require(pending["kind"] == "choice" and pending["response_available"], "stock native question did not project typed authority")
        response = {"stream_id": stream, "operation_id": nonce(), "request_id": pending["id"], "revision": pending["revision"],
                    "kind": "answer", "response": {"answers": {"0": "Staging"}}}
        answered = adapter.invoke("respond", response)
        require(answered["disposition"] == "uncertain", "reverse ACP response invented winner acknowledgement")
        view.until(lambda: not view.requests and any("Question answered by native Grok." in record["text"]
                                                   for record in view.records.values()))
        require(adapter.invoke("respond", response) == answered, "response receipt replay changed")
        stale = adapter.invoke("respond", response | {"operation_id": nonce()})
        require(stale["disposition"] == "unavailable", "withdrawn question accepted a new response")
        require(not any("TUI_SECOND_CONVERSATION" in record["text"] for record in view.records.values()),
                "terminal navigation silently retargeted chat")

        image = directory / "attachment.png"
        # Native image normalization requires sides >= 8 pixels and area >= 512.
        # This valid 32x32 PNG stays below its re-encoding caps, preserving bytes.
        image_bytes = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAACAAAAAgCAIAAAD8GO2jAAAAKklEQVR42u3NQQkAAAgEsCtjZJNZyBQ+hMH+S/WcikAgEAgEAoFAIPgSLMgmNFuv4A1XAAAAAElFTkSuQmCC")
        image.write_bytes(image_bytes)
        attachment = directory / "attachment.txt"
        attachment.write_text("NATIVE_FILE_ATTACHMENT_MARKER\n")
        features = {feature["id"]: feature["available"] for feature in opened["features"]}
        require(features.get("input_image") and features.get("input_file"), "stock runtime did not advertise expected native attachments")
        attached = adapter.invoke("submit", {"stream_id": stream, "operation_id": nonce(), "inputs": [
            {"kind": "text", "text": "CHAT_ATTACHMENT_PROBE"},
            {"kind": "image", "path": str(image), "mime_type": "image/png"},
            {"kind": "text", "text": "TEXT_AFTER_IMAGE"},
            {"kind": "file", "path": str(attachment), "mime_type": "text/plain"},
            {"kind": "text", "text": "TEXT_AFTER_FILE"}]})
        require(attached["disposition"] == "accepted", "native attachment prompt was not admitted")
        attachment_turn = "turn-" + hashlib.sha256(attached["receipt"].encode()).hexdigest()
        view.until(lambda: any(record["turn_id"] == attachment_turn and record["role"] == "assistant" and
                               record["state"] == "completed" for record in view.records.values()))
        with Model.lock:
            completion_requests = [item for item in Model.requests if item["path"].endswith("chat/completions")]
        delivered = any("NATIVE_FILE_ATTACHMENT_MARKER" in json.dumps(item["request"]) and
                        base64.b64encode(image_bytes).decode() in json.dumps(item["request"])
                        for item in completion_requests)
        if not delivered:
            # CI retains CTest output even when the detailed native directory is
            # absent. Bound this report and retain the exact-byte assertion.
            recent = []
            for item in completion_requests[-8:]:
                wire = json.dumps(item["request"])
                notices = []
                for match in re.finditer(r"<image_(?:dropped_notice|compression_notice|re_encode_fallback)>.*?</image_[a-z_]+>", wire):
                    notices.append(match.group(0)[:1024])
                    if len(notices) == 2:
                        break
                recent.append({"path": item["path"][:256], "attachment_probe": "CHAT_ATTACHMENT_PROBE" in wire,
                               "file_marker": "NATIVE_FILE_ATTACHMENT_MARKER" in wire,
                               "exact_image": base64.b64encode(image_bytes).decode() in wire,
                               "native_image_notices": notices})
            print(json.dumps({"attachment_delivery_failure": {"image_bytes": len(image_bytes),
                "image_sha256": hashlib.sha256(image_bytes).hexdigest(),
                "completion_request_count": len(completion_requests), "recent_requests": recent}}), flush=True)
        require(delivered, "native model did not receive the selected file bytes and image")
        user_blocks = [view.records[record_id] for record_id in view.order
                       if view.records[record_id]["turn_id"] == attachment_turn and view.records[record_id]["role"] == "user"]
        require([record["kind"] for record in user_blocks] == ["markdown", "image", "markdown", "file", "markdown"],
                "native user echo lost ordered media/text boundaries")
        require([user_blocks[index]["text"] for index in (0, 2, 4)] ==
                ["CHAT_ATTACHMENT_PROBE", "TEXT_AFTER_IMAGE", "TEXT_AFTER_FILE"],
                "native user echo merged text across media")
        image_record = user_blocks[1]
        require("resource" in image_record, "native image echo did not produce an opaque resource")
        resource = image_record["resource"]
        content = adapter.invoke("read_resource", {"stream_id": stream, "resource_id": resource["id"],
                                                  "version": resource["version"], "offset": 0, "max_bytes": 32768})
        require(content["available"] and base64.b64decode(content["bytes_base64"]) == image_bytes,
                "native resource read lost image bytes")
        resource = user_blocks[3]["resource"]
        content = adapter.invoke("read_resource", {"stream_id": stream, "resource_id": resource["id"],
                                                  "version": resource["version"], "offset": 0, "max_bytes": 32768})
        require(content["available"] and base64.b64decode(content["bytes_base64"]) == attachment.read_bytes(),
                "native resource read lost file bytes after following text")

        adapter.invoke("close", {"stream_id": stream})
        require(terminal.poll() is None, "chat close terminated original runtime")
        require(not adapter.invoke("open", target | {"subscription_id": stream, "conversation_id": session})["available"],
                "closed subscription was revived")
        fresh = nonce()
        require(adapter.invoke("open", target | {"subscription_id": fresh, "conversation_id": session})["available"],
                "view toggle could not reselect retained original actor")
        replay = View(adapter, fresh)
        replay.until(lambda: any(record["text"] == Model.markdown for record in replay.records.values()))
        for attempt in range(10):
            held = adapter.begin("observe", {"stream_id": fresh, "cursor": replay.cursor, "limit": 16, "window_ms": 60000})
            try:
                completed = adapter.wait(held, timeout=0.15)
                replay.consume(completed)
            except queue.Empty:
                break
        else:
            raise AssertionError("idle native observation did not quiesce")
        adapter.send({"type": "cancel", "request_id": held})
        require(adapter.wait(held, success=False)["status"] == "cancelled", "observe cancellation did not settle")
        children_file = Path(f"/proc/{terminal.pid}/task/{terminal.pid}/children")
        children = [int(value) for value in children_file.read_text().split()]
        original_tui = [pid for pid in children if b"\0agent\0" not in Path(f"/proc/{pid}/cmdline").read_bytes()]
        require(len(original_tui) == 1, "test did not identify exactly one original TUI")
        os.kill(original_tui[0], signal.SIGTERM)
        terminal.wait(timeout=10)
        closure = adapter.wait(adapter.begin("observe", {"stream_id": fresh, "cursor": replay.cursor,
                                                         "limit": 16, "window_ms": 60000}), success=False)
        require(closure["status"] == "unavailable", "original TUI exit left chat authority alive")
        require(all(not Path(f"/proc/{pid}").exists() for pid in children), "owned native processes were not settled")
        # This records native execution separately from fixture-only coverage.
        receipt = {"runtime": version, "sha256": digest, "source": source,
                   "selected_session": session, "terminal_conversation": other[0], "receipt": accepted["receipt"],
                   "checks": ["packaged-hello", "chat-only-preparation", "original-tui", "resident-selection",
                              "streaming-markdown", "native-user-echo", "input-replay", "terminal-navigation-retention",
                              "native-question-response", "truthful-uncertainty", "withdrawal", "stale-response",
                              "native-image-input", "native-file-input", "native-image-resource",
                              "native-media-text-order", "native-file-resource",
                              "close-reopen-retained-events", "observe-cancellation", "original-tui-exit", "native-cleanup"],
                   "not_executed": ["Logonomic actual application/renderer", "external authenticated model",
                                    "native permission/form/URL callbacks", "MCP Apps", "other operating systems"]}
        (directory / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
        print(json.dumps(receipt), flush=True)
    finally:
        if terminal and terminal.poll() is None:
            terminal.terminate()
            try:
                terminal.wait(timeout=7)
            except subprocess.TimeoutExpired:
                os.killpg(terminal.pid, signal.SIGKILL)
                terminal.wait(timeout=5)
        if master is not None:
            os.close(master)
        adapter.close()
        server.shutdown()
        Model.output.close()


if __name__ == "__main__":
    main()
