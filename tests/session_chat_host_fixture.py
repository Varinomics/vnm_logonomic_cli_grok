#!/usr/bin/env python3
"""Grok native-API fixture peer for the actual Logonomic host/package gate.

Stock Grok qualification belongs to grok_chat_stock_runtime.py. This peer models
the native API behind the unchanged packaged bridge and records its own oracle.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import sys
import time
import uuid


LAUNCHER = r"""#define _POSIX_C_SOURCE 200809L
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    for (int index = 1; index < argc; ++index) {
        if (strcmp(argv[index], "--help") == 0) {
            puts("Grok native API fixture, not stock Grok.\nUsage: grok [OPTIONS] [PROMPT]\n"
                 "--session-id --resume --leader-socket --model");
            return 0;
        }
        if (strcmp(argv[index], "--version") == 0) {
            puts("grok 0.0.0 (native-api-fixture; not stock Grok)");
            return 0;
        }
    }
    char root[PATH_MAX];
    const ssize_t count = readlink("/proc/self/exe", root, sizeof(root) - 1);
    if (count < 1 || (size_t)count >= sizeof(root) - 1) { return 111; }
    root[count] = '\0';
    for (int level = 0; level != 2; ++level) {
        char *separator = strrchr(root, '/');
        if (!separator) { return 111; }
        *separator = '\0';
    }
    char script[PATH_MAX];
    const int length = snprintf(script, sizeof(script), "%s/grok_chat_host_native.py", root);
    const char *python = getenv("GROK_HOST_FIXTURE_PYTHON");
    if (!python || !*python || length < 0 || (size_t)length >= sizeof(script)) { return 111; }
    char **args = calloc((size_t)argc + 2, sizeof(char *));
    if (!args) { return 111; }
    args[0] = (char *)python;
    args[1] = script;
    for (int index = 1; index < argc; ++index) { args[index + 1] = argv[index]; }
    execv(python, args);
    perror("Grok native API fixture Python launcher");
    free(args);
    return 111;
}
"""


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def process_alive(record):
    try:
        fields = Path(f"/proc/{record['pid']}/stat").read_text().rsplit(")", 1)[1].split()
        return fields[0] != "Z" and fields[19] == record["start_ticks"]
    except (FileNotFoundError, ProcessLookupError):
        return False


def main():
    support = Path(sys.argv[sys.argv.index("--support-directory") + 1]).resolve(strict=True)
    sys.path.insert(0, str(support))
    from provider_chat_peer import assistant_text, parse_arguments, read_records, run_peer

    options = parse_arguments("grok")
    root = options.directory
    manifest = json.loads((options.package_directory / "logonomic-cli-addon.json").read_text())
    require(manifest["package_id"] == "logonomic.cli.grok", "Grok peer requires the actual Grok package")
    require(sys.platform == "linux", "Grok actual-host native API fixture is Linux only")
    for name in ("bin", "profile", "workspace"):
        (root / name).mkdir(mode=0o700)
    compiler = shutil.which("cc")
    require(compiler is not None, "Grok native API fixture needs the existing C compiler")
    runtime = root / "grok_chat_host_native.py"
    shutil.copy2(Path(__file__).resolve().parent / "support" / runtime.name, runtime)
    source = root / "native_launcher.c"
    source.write_text(LAUNCHER)
    launcher = root / "bin/grok"
    command = [compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(launcher)]
    result = subprocess.run(command, capture_output=True, check=True, timeout=30)
    compiler_evidence = {"proof_kind": "native-api-fixture", "command": command,
        "stdout": result.stdout.decode(), "stderr": result.stderr.decode(),
        "source_sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
        "launcher_sha256": hashlib.sha256(launcher.read_bytes()).hexdigest(),
        "runtime_sha256": hashlib.sha256(runtime.read_bytes()).hexdigest()}
    (root / "compiler.json").write_text(json.dumps(compiler_evidence, indent=2) + "\n")
    expected = {"prompt": "LOGONOMIC_PROVIDER_CHAT_INPUT_" + options.fixture_id,
        "assistant_text": assistant_text(options.fixture_id),
        "terminal_input": "LOGONOMIC_PROVIDER_CHAT_TERMINAL_" + options.fixture_id,
        "switch_input": "/new", "selection_after_switch": "retain", "discovery_after_switch": "replacement"}
    original = str(uuid.uuid5(uuid.NAMESPACE_URL, options.fixture_id + "/original"))
    destination = str(uuid.uuid5(uuid.NAMESPACE_URL, options.fixture_id + "/destination"))
    bridge = (options.package_directory / "helpers/grok_session_bridge").resolve(strict=True)
    bridge_sha256 = hashlib.sha256(bridge.read_bytes()).hexdigest()
    configuration = {"fixture_id": options.fixture_id, "root": str(root), "expected": expected,
        "original": original, "destination": destination, "bridge": str(bridge), "bridge_sha256": bridge_sha256}
    (root / "configuration.json").write_text(json.dumps(configuration, ensure_ascii=False) + "\n")
    paths = [root / f"{role}-events.jsonl" for role in ("leader", "control", "tui")]

    def records():
        rows = [row for path in paths for row in read_records(path)]
        require(all(row.get("fixture_id") == options.fixture_id for row in rows), "Native fixture evidence identity changed")
        require(not any(row.get("event") == "failure" for row in rows), "Native fixture recorded a failure")
        return rows

    def owned_processes(rows):
        starts = [row for row in rows if row.get("event") == "start"]
        parents = {row["parent_pid"]: {"pid": row["parent_pid"], "start_ticks": row["parent_start_ticks"],
                                     "role": "packaged_bridge"} for row in starts}
        return starts + list(parents.values())

    def assert_scenario(request):
        rows = records()
        starts = [row for row in rows if row["event"] == "start"]
        require(sorted(row["role"] for row in starts) == ["control", "leader", "tui"], "Native owned launch roles were not exact")
        custody_paths = {row["parent_executable"] for row in starts}
        require(len({(row["parent_pid"], row["parent_start_ticks"]) for row in starts}) == 1 and
                len(custody_paths) == 1 and all(row["parent_sha256"] == bridge_sha256 for row in starts),
                "Native fixture did not run under the actual packaged session bridge")
        endpoints = {row["leader_socket"] for row in starts}
        require(len(endpoints) == 1, "Native roles did not share the original owned leader")
        endpoint = next(iter(endpoints))
        expected_arguments = {
            "leader": ["agent", "--leader-socket", endpoint, "leader", "--relay-on-demand", "--no-auto-update"],
            "control": ["agent", "--leader", "--leader-socket", endpoint, "stdio"],
            "tui": ["--leader", "--leader-socket", endpoint, "--model", "native-api-fixture"]}
        require(all(row["argv"] == expected_arguments[row["role"]] for row in starts), "Original native options/roles changed")
        tui = next(row for row in starts if row["role"] == "tui")
        require(tui["stdin_tty"] and tui["stdout_tty"], "Original native TUI was not attached to the original PTY")
        rich = [row for row in rows if row["event"] == "rich_input"]
        terminal = [row for row in rows if row["event"] == "terminal_input"]
        typed = [row for row in rows if row["event"] == "terminal_line"]
        navigation = [row for row in rows if row["event"] == "navigation"]
        completed = [row for row in rows if row["event"] == "assistant_completed"]
        require(len(rich) == 1 and rich[0]["session_id"] == original and
                rich[0]["prompt"] == [{"type": "text", "text": expected["prompt"]}] and rich[0]["verbatim"] is True,
                "Native rich input was duplicated, changed or sent to another actor")
        require(len(terminal) == 1 and terminal[0]["session_id"] == original and terminal[0]["text"] == expected["terminal_input"],
                "Native terminal input was not delivered once to the same original actor")
        require([row["text"] for row in typed] == [expected["terminal_input"], expected["switch_input"]],
                "Original PTY did not receive the exact terminal input and navigation")
        require(len(navigation) == 1 and navigation[0]["from"] == original and navigation[0]["to"] == destination and
                navigation[0]["retained"] == [original, destination], "Native navigation did not retain the selected actor")
        require(len(completed) == 1 and completed[0]["session_id"] == original and
                completed[0]["sha256"] == hashlib.sha256(expected["assistant_text"].encode()).hexdigest(),
                "Native streaming/completion did not emit the exact rich body")
        emitted = [row["frame"]["params"] for row in rows if row["event"] == "native_event" and
                   row["frame"]["method"] == "session/update" and row["frame"]["params"].get("sessionId") == original]
        assistant = [item for item in emitted if item["update"]["sessionUpdate"] == "agent_message_chunk"]
        require(len(assistant) == 3 and "".join(item["update"]["content"]["text"] for item in assistant) == expected["assistant_text"] and
                len({item["_meta"]["eventId"] for item in assistant}) == 3 and
                all(item["_meta"]["promptId"] == rich[0]["prompt_id"] for item in assistant),
                "Recorded native streaming frames lost text or prompt/event identity")
        subscriptions = [row["session_id"] for row in rows if row["event"] == "subscribe"]
        require(original in subscriptions and destination in subscriptions, "Explicit native selection did not use resident session info")
        require(request.get("selected_conversation", original) == original, "Host silently changed the selected public conversation")
        hooks = [row for row in rows if row["event"] == "managed_hook"]
        require([row["session_id"] for row in hooks] == [original, destination] and all(row["exit_code"] == 0 for row in hooks),
                "Original native lifecycle did not execute the actual managed SessionStart hook")
        if request["operation"] == "assert":
            require(all(process_alive(row) for row in owned_processes(rows)), "Original native launch did not survive navigation")
        return {"proof_kind": "native-api-fixture", "rich_input_count": len(rich), "terminal_input_count": len(terminal),
            "navigation_count": len(navigation), "original_conversation": original, "destination_conversation": destination,
            "destination_rich_inputs": 0, "selection_after_switch": "retain", "discovery_after_switch": "replacement",
            "packaged_bridge": next(iter(custody_paths)), "packaged_bridge_sha256": bridge_sha256,
            "installed_bridge": str(bridge),
            "compiler_evidence": str(root / "compiler.json"), "event_count": len(rows),
            "native_processes": [{key: row[key] for key in ("role", "pid", "start_ticks")} for row in owned_processes(rows)]}

    def finish(request):
        evidence = assert_scenario(request)
        rows = records()
        require(not any(process_alive(row) for row in owned_processes(rows)), "Native fixture or packaged bridge survived normal quit")
        starts = [row for row in rows if row["event"] == "start"]
        endpoints = {Path(row["leader_socket"]) for row in starts}
        require(len(endpoints) == 1, "Native launch changed its owned leader endpoint")
        endpoint = next(iter(endpoints))
        require(not endpoint.exists() and not (endpoint.parent / "control.sock").exists(), "Owned native/private endpoints survived quit")
        require({row["role"] for row in rows if row["event"] == "exit"} == {"leader", "control", "tui"},
                "Native fixture shutdown evidence is incomplete")
        return {**evidence, "native_cleanup_confirmed": True, "owned_endpoints_removed": True}

    def cleanup():
        rows = [row for path in paths if path.exists() for row in read_records(path)]
        owned = owned_processes(rows)
        for number in (signal.SIGTERM, signal.SIGKILL):
            for row in owned:
                if process_alive(row):
                    try:
                        os.kill(row["pid"], number)
                    except ProcessLookupError:
                        pass
            if number == signal.SIGTERM:
                until = time.monotonic() + 2
                while any(process_alive(row) for row in owned) and time.monotonic() < until:
                    time.sleep(.05)

    ready = {"launcher": {"script_body": shlex.quote(str(launcher)) + " --model native-api-fixture", "runner_key": "direct",
        "environment": {"PATH": os.pathsep.join([str(root / "bin"), "/usr/bin", "/bin"]),
                        "GROK_HOME": str(root / "profile"), "GROK_HOST_FIXTURE_PYTHON": str(Path(sys.executable).resolve())}},
        "working_directory": str(root / "workspace"), "expected": expected}
    return run_peer("grok", options, ready, assert_scenario, finish, cleanup)


if __name__ == "__main__":
    raise SystemExit(main())
