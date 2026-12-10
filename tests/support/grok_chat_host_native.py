"""Test-only Grok leader, ACP client and original TUI API stand-ins.

The actual packaged session bridge starts and owns all three roles. Their local
fixture socket is not claimed to implement Grok's internal leader wire format;
the provider-visible ACP methods/events and original PTY inputs are the oracle.
"""

from __future__ import annotations

import hashlib
import heapq
import errno
import json
import os
from pathlib import Path
import re
import selectors
import signal
import socket
import stat
import subprocess
import sys
import time


MAX_FRAME = 64 * 1024
ROOT = Path(__file__).resolve().parent
CONFIG = json.loads((ROOT / "configuration.json").read_text())


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def encoded(value):
    data = (json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":")) + "\n").encode()
    require(len(data) <= MAX_FRAME, "Native fixture frame exceeded its bound")
    return data


def start_ticks(pid):
    return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]


class Trace:
    def __init__(self, role, endpoint, arguments):
        self.role, self.count = role, 0
        self.path = ROOT / f"{role}-events.jsonl"
        parent = os.getppid()
        parent_started = start_ticks(parent)
        parent_image = Path(f"/proc/{parent}/exe")
        executable = parent_image.resolve(strict=True)
        # The host runs its immutable generation copy. Verify the loaded image
        # through procfs against independently captured installed-package bytes.
        digest = hashlib.sha256(parent_image.read_bytes()).hexdigest()
        require(digest == CONFIG["bridge_sha256"],
                "Native fixture must be started by the actual packaged bridge")
        require(os.getppid() == parent and start_ticks(parent) == parent_started,
                "Native fixture parent changed during bridge custody verification")
        self.write("start", pid=os.getpid(), start_ticks=start_ticks(os.getpid()), argv=arguments,
                   parent_pid=parent, parent_start_ticks=parent_started, parent_executable=str(executable),
                   parent_sha256=digest, leader_socket=str(endpoint), stdin_tty=os.isatty(0), stdout_tty=os.isatty(1))

    def write(self, event, **value):
        self.count += 1
        require(self.count <= 256, "Native fixture evidence exceeded its event bound")
        record = {"fixture_id": CONFIG["fixture_id"], "role": self.role, "event": event, **value}
        with self.path.open("ab") as output:
            require(output.tell() < 4 * 1024 * 1024, "Native fixture evidence exceeded its byte bound")
            output.write(encoded(record))


def managed_start(trace, session):
    profile = Path(os.environ["GROK_HOME"]).resolve(strict=True)
    require(profile == ROOT / "profile", "Native fixture profile changed")
    path = profile / "hooks/logonomic.json"
    require(path.is_file() and not path.is_symlink() and path.stat().st_size <= MAX_FRAME,
            "Actual managed native hook configuration is absent")
    configuration = json.loads(path.read_text())
    groups = configuration["hooks"]["SessionStart"]
    require(len(groups) == 1 and len(groups[0]["hooks"]) == 1, "Unexpected managed SessionStart hook shape")
    hook = groups[0]["hooks"][0]
    require(hook["type"] == "command" and isinstance(hook["command"], str), "Native hook command is invalid")
    require(os.environ.get("LOGONOMIC_SESSION_CAPABILITY") and os.environ.get("LOGONOMIC_PROVIDER_HELPERS_DIR"),
            "Actual host helper context was not inherited")
    body = {"hookEventName": "session_start", "hook_event_name": "SessionStart", "sessionId": session,
            "source": "new", "cwd": str(ROOT / "workspace")}
    result = subprocess.run(["/bin/sh", "-c", hook["command"]], input=encoded(body), capture_output=True, timeout=4)
    trace.write("managed_hook", session_id=session, name="SessionStart", exit_code=result.returncode,
                configuration_sha256=hashlib.sha256(path.read_bytes()).hexdigest())
    require(result.returncode == 0, "Actual managed native SessionStart hook failed")


class Leader:
    def __init__(self, endpoint, trace):
        self.endpoint, self.trace = endpoint, trace
        self.selector = selectors.DefaultSelector()
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(str(endpoint))
        endpoint.chmod(0o600)
        self.socket_identity = endpoint.stat().st_ino
        self.listener.listen(2)
        self.listener.setblocking(False)
        self.selector.register(self.listener, selectors.EVENT_READ)
        self.clients = {}
        self.roles = {}
        self.sessions = []
        self.selected = ""
        self.subscriptions = set()
        self.sequence = 0
        self.scheduled = []
        self.schedule_sequence = 0
        self.rich_inputs = 0

    def send(self, client, value):
        client.sendall(encoded(value))

    def response(self, client, request, result):
        self.send(client, {"jsonrpc": "2.0", "id": request["id"], "result": result})

    def row(self, session):
        return {"sessionId": session, "cwd": str(ROOT / "workspace"), "resident": True,
                "title": "Original native fixture" if session == CONFIG["original"] else "Destination native fixture",
                "activity": "idle", "origin": {"kind": "local"}}

    def emit(self, method, params):
        session = params.get("sessionId")
        if session and session not in self.subscriptions:
            return
        control = self.roles.get("control")
        if control is not None:
            frame = {"jsonrpc": "2.0", "method": method, "params": params}
            self.send(control, frame)
            self.trace.write("native_event", frame=frame)

    def chunk(self, session, turn, kind, text):
        self.sequence += 1
        self.emit("session/update", {"sessionId": session,
            "_meta": {"promptId": turn, "eventId": f"fixture-{CONFIG['fixture_id']}-{self.sequence}"},
            "update": {"sessionUpdate": kind, "content": {"type": "text", "text": text}}})

    def complete(self, session, turn):
        self.emit("_x.ai/session/prompt_complete", {"sessionId": session, "promptId": turn, "stopReason": "end_turn"})

    def acp(self, client, request):
        require(request.get("jsonrpc") == "2.0" and "id" in request, "Unexpected ACP fixture request")
        method, params = request.get("method"), request.get("params", {})
        self.trace.write("native_request", method=method, params=params, request_id=request["id"])
        if method == "initialize":
            require(params.get("protocolVersion") == 1, "Unexpected ACP protocol version")
            self.response(client, request, {"protocolVersion": 1,
                "agentCapabilities": {"promptCapabilities": {"image": False, "embeddedContext": False}},
                "_meta": {"agentInstanceId": "native-api-fixture-" + CONFIG["fixture_id"]}})
        elif method == "_x.ai/sessions/list":
            require(params == {}, "Fixture resident listing must be unscoped")
            self.response(client, request, {"result": {"sessions": [self.row(session) for session in self.sessions]}})
        elif method == "_x.ai/session/info":
            session = params.get("sessionId")
            require(session in self.sessions, "Fixture info cannot load an absent actor")
            self.subscriptions.add(session)
            self.trace.write("subscribe", session_id=session)
            self.response(client, request, {"result": {"sessionId": session, "cwd": str(ROOT / "workspace")}})
        elif method == "session/prompt":
            session, prompt = params.get("sessionId"), params.get("prompt")
            meta = params.get("_meta", {})
            turn = meta.get("promptId", "")
            self.trace.write("rich_input", session_id=session, prompt=prompt, prompt_id=turn, verbatim=meta.get("verbatim"))
            require(session == CONFIG["original"] and session in self.subscriptions and self.rich_inputs == 0,
                    "Rich input was duplicated or sent outside its explicitly selected original actor")
            require(prompt == [{"type": "text", "text": CONFIG["expected"]["prompt"]}] and
                    meta.get("verbatim") is True and turn.startswith("logonomic-chat-"), "Native rich input changed")
            self.rich_inputs += 1
            self.emit("_x.ai/queue/changed", {"sessionId": session, "runningPromptId": turn, "entries": []})
            self.chunk(session, turn, "user_message_chunk", prompt[0]["text"])
            text = CONFIG["expected"]["assistant_text"]
            parts = [text[:40], text[40:len(text) // 2], text[len(text) // 2:]]
            now = time.monotonic()
            for index, part in enumerate(parts):
                self.schedule(now + .3 * index, ("chunk", session, turn, part))
            self.schedule(now + .9, ("complete", session, turn, request))
        else:
            raise AssertionError("Unimplemented native ACP fixture method: " + str(method))

    def schedule(self, when, value):
        self.schedule_sequence += 1
        heapq.heappush(self.scheduled, (when, self.schedule_sequence, value))

    def due(self):
        while self.scheduled and self.scheduled[0][0] <= time.monotonic():
            _, _, (kind, session, turn, value) = heapq.heappop(self.scheduled)
            if kind == "chunk":
                self.chunk(session, turn, "agent_message_chunk", value)
            else:
                self.complete(session, turn)
                self.response(self.roles["control"], value, {"stopReason": "end_turn"})
                self.trace.write("assistant_completed", session_id=session, prompt_id=turn,
                    sha256=hashlib.sha256(CONFIG["expected"]["assistant_text"].encode()).hexdigest())

    def terminal(self, client, request):
        text = request.get("text")
        if text == CONFIG["expected"]["terminal_input"]:
            require(self.selected == CONFIG["original"], "Terminal input changed conversation")
            self.trace.write("terminal_input", session_id=self.selected, text=text)
            turn = "fixture-terminal-" + CONFIG["fixture_id"]
            self.chunk(self.selected, turn, "user_message_chunk", text)
            self.complete(self.selected, turn)
        elif text == "/new":
            require(self.selected == CONFIG["original"] and len(self.sessions) == 1, "Repeated fixture navigation")
            previous = self.selected
            self.selected = CONFIG["destination"]
            self.sessions.append(self.selected)
            self.trace.write("navigation", **{"from": previous, "to": self.selected, "retained": self.sessions[:]})
            managed_start(self.trace, self.selected)
            self.emit("_x.ai/sessions/changed", {"removed": [], "upserted": [self.row(self.selected)]})
        else:
            raise AssertionError("Unexpected original-PTY fixture input")
        self.send(client, {"type": "terminal_result", "session_id": self.selected})

    def receive(self, client, request):
        state = self.clients[client]
        if not state["role"]:
            role = request.get("fixture_role")
            require(role in ("control", "tui") and role not in self.roles, "Unexpected native fixture client")
            state["role"] = role
            self.roles[role] = client
            if role == "tui":
                self.selected = CONFIG["original"]
                self.sessions.append(self.selected)
                managed_start(self.trace, self.selected)
                self.send(client, {"type": "ready", "session_id": self.selected})
            return
        if state["role"] == "control":
            self.acp(client, request)
        else:
            self.terminal(client, request)

    def run(self):
        try:
            while True:
                self.due()
                delay = max(0, self.scheduled[0][0] - time.monotonic()) if self.scheduled else 1
                for key, _ in self.selector.select(min(delay, 1)):
                    client = key.fileobj
                    if client is self.listener:
                        connected, _ = self.listener.accept()
                        require(len(self.clients) < 2, "Too many native fixture clients")
                        connected.settimeout(3)
                        self.clients[connected] = {"role": "", "buffer": b""}
                        self.selector.register(connected, selectors.EVENT_READ)
                        continue
                    data = client.recv(MAX_FRAME)
                    if not data:
                        self.trace.write("client_closed", client_role=self.clients[client]["role"])
                        return
                    state = self.clients[client]
                    state["buffer"] += data
                    require(len(state["buffer"]) <= 2 * MAX_FRAME, "Native fixture receive buffer exceeded its bound")
                    while b"\n" in state["buffer"]:
                        line, state["buffer"] = state["buffer"].split(b"\n", 1)
                        require(len(line) <= MAX_FRAME, "Native fixture request exceeded its bound")
                        request = json.loads(line)
                        require(isinstance(request, dict), "Native fixture request must be an object")
                        self.receive(client, request)
        finally:
            for client in self.clients:
                client.close()
            self.listener.close()
            self.selector.close()
            if self.endpoint.exists() and self.endpoint.stat().st_ino == self.socket_identity:
                self.endpoint.unlink()


def connect(endpoint, role):
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.settimeout(6)
    client.connect(str(endpoint))
    client.sendall(encoded({"fixture_role": role}))
    return client


def control(endpoint, trace):
    with connect(endpoint, "control") as client, selectors.DefaultSelector() as selector:
        selector.register(0, selectors.EVENT_READ, "stdin")
        selector.register(client, selectors.EVENT_READ, "leader")
        while True:
            for key, _ in selector.select():
                if key.data == "stdin":
                    data = os.read(0, MAX_FRAME)
                    if not data:
                        trace.write("stdin_closed")
                        return
                    client.sendall(data)
                else:
                    data = client.recv(MAX_FRAME)
                    if not data:
                        trace.write("leader_closed")
                        return
                    while data:
                        size = os.write(1, data)
                        require(size > 0, "Native ACP output did not progress")
                        data = data[size:]


def read_reply(reader):
    line = reader.readline(MAX_FRAME + 1)
    require(line.endswith(b"\n") and len(line) <= MAX_FRAME, "Native TUI fixture reply is missing or oversized")
    return json.loads(line)


def tui(endpoint, trace):
    require(os.isatty(0) and os.isatty(1), "Native TUI fixture requires its original PTY")
    with connect(endpoint, "tui") as client, client.makefile("rb") as reader:
        current = read_reply(reader)["session_id"]
        print("Grok native API fixture ready (not stock Grok).", flush=True)
        while True:
            try:
                line = sys.stdin.readline(4097)
            except OSError as error:
                if error.errno != errno.EIO:
                    raise
                trace.write("pty_closed")
                return
            if not line:
                trace.write("stdin_closed")
                return
            require(len(line.encode()) <= 4096 and line.endswith("\n"), "Native TUI input exceeded its bound")
            text = line.rstrip("\r\n")
            trace.write("terminal_line", session_id=current, text=text)
            client.sendall(encoded({"text": text}))
            current = read_reply(reader)["session_id"]
            print("Grok native API fixture accepted terminal input.", flush=True)


class Stop(Exception):
    def __init__(self, number):
        self.number = number


def main():
    arguments = sys.argv[1:]
    position = arguments.index("--leader-socket")
    endpoint = Path(arguments[position + 1])
    require(endpoint.is_absolute() and endpoint.name == "leader.sock" and
            re.fullmatch(r"logonomic-grok-" + str(os.geteuid()) + r"-[0-9a-f]{32}", endpoint.parent.name),
            "Native fixture requires the actual bridge's owned leader socket")
    parent = endpoint.parent.lstat()
    require(stat.S_ISDIR(parent.st_mode) and parent.st_uid == os.geteuid() and stat.S_IMODE(parent.st_mode) == 0o700,
            "Native fixture leader directory is not private")
    role = "leader" if arguments[0] == "agent" and "leader" in arguments else "control" if arguments[-1] == "stdio" else "tui"
    trace = Trace(role, endpoint, arguments)
    def stop(number, _frame):
        raise Stop(number)
    for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(number, stop)
    code = 0
    try:
        if role == "leader":
            Leader(endpoint, trace).run()
        elif role == "control":
            control(endpoint, trace)
        else:
            tui(endpoint, trace)
    except Stop as stopped:
        code = 128 + stopped.number
        trace.write("signal", number=stopped.number)
    except (BrokenPipeError, ConnectionResetError):
        trace.write("transport_closed")
    except Exception as error:
        trace.write("failure", detail=str(error)[:2048])
        print(str(error), file=sys.stderr)
        code = 1
    finally:
        trace.write("exit", code=code)
    return code


if __name__ == "__main__":
    raise SystemExit(main())
