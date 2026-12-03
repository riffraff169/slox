#!/usr/bin/env python3
"""Integration tests for the slox language server.

Run from the repository root:

    python3 scripts/test_lsp.py

Set SLOX to choose a different interpreter binary.
"""

import json
import os
import select
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


REPO = Path(__file__).resolve().parent.parent
LSP_PATH = REPO / "lib" / "lsp.lox"

DEFS_TEXT = """class Widget {
  // Builds a widget with the given name.
  init(name) {
    this.name = name;
  }

  // Returns a human-readable description.
  describe() {
    return "Widget " + this.name;
  }

  static create(name) {
    return Widget(name);
  }
}

// Adds one to value.
fun helper(value) {
  return value + 1;
}

var counter = 0;
var defaultWidget = Widget.create("default");
const LIMIT = 10;
"""

MAIN_TEXT = """require("defs.lox");

fun run() {
  var widget = Widget.create("test");
  var result = helper(counter);
  print widget.describe();
  print result;
  return LIMIT;
}

run();
"""

CALL_TEXT = """fun run() {
  return 1;
}

run();
print("ok");
"""


def find_binary():
    override = os.environ.get("SLOX")
    if override:
        return override

    local = REPO / "bin" / "slox"
    if local.is_file():
        return str(local)

    found = shutil.which("slox")
    if found:
        return found

    raise SystemExit("slox binary not found; set SLOX or build bin/slox")


def send_message(proc, payload):
    body = json.dumps(payload, separators=(",", ":")).encode("utf-8")
    header = b"Content-Length: " + str(len(body)).encode("ascii") + b"\r\n\r\n"
    proc.stdin.write(header + body)
    proc.stdin.flush()


def read_message(proc, timeout=5.0):
    deadline = time.time() + timeout
    header = b""

    while not header.endswith(b"\r\n\r\n"):
        remaining = deadline - time.time()
        if remaining <= 0:
            raise TimeoutError("timed out waiting for response headers")

        ready, _, _ = select.select([proc.stdout], [], [], remaining)
        if not ready:
            raise TimeoutError("timed out waiting for response headers")

        chunk = proc.stdout.read(1)
        if not chunk:
            raise EOFError("server closed stdout while reading headers")
        header += chunk

    content_length = 0
    for line in header.decode("ascii").splitlines():
        if line.lower().startswith("content-length:"):
            content_length = int(line.split(":", 1)[1].strip())

    body = b""
    while len(body) < content_length:
        chunk = proc.stdout.read(content_length - len(body))
        if not chunk:
            raise EOFError("server closed stdout while reading body")
        body += chunk

    return json.loads(body.decode("utf-8"))


class Client:
    def __init__(self, proc):
        self.proc = proc
        self.next_id = 1

    def request(self, method, params):
        request_id = self.next_id
        self.next_id += 1
        send_message(self.proc, {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
            "params": params,
        })
        response = read_message(self.proc)
        assert response["id"] == request_id, response
        return response.get("result")

    def notify(self, method, params):
        send_message(self.proc, {
            "jsonrpc": "2.0",
            "method": method,
            "params": params,
        })


def find_position(text, needle, occurrence=0):
    start = 0
    found = -1
    for _ in range(occurrence + 1):
        found = text.index(needle, start)
        start = found + len(needle)

    before = text[:found]
    line = before.count("\n")
    character = found - (before.rfind("\n") + 1)
    return {"line": line, "character": character}


def labels(items):
    return {item["label"] for item in items}


def main():
    binary = find_binary()
    tempdir = Path(tempfile.mkdtemp(prefix="slox-lsp-test-"))
    defs_path = tempdir / "defs.lox"
    main_path = tempdir / "main.lox"
    call_path = tempdir / "calls.lox"
    defs_path.write_text(DEFS_TEXT)
    main_path.write_text(MAIN_TEXT)
    call_path.write_text(CALL_TEXT)
    defs_uri = defs_path.as_uri()
    main_uri = main_path.as_uri()
    call_uri = call_path.as_uri()

    command = [binary, "-I", str(REPO / "lib"), str(LSP_PATH)]
    proc = subprocess.Popen(
        command,
        cwd=str(tempdir),
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )

    try:
        client = Client(proc)

        result = client.request("initialize", {
            "processId": os.getpid(),
            "rootUri": tempdir.as_uri(),
            "capabilities": {},
        })
        capabilities = result["capabilities"]
        for capability in [
            "definitionProvider",
            "hoverProvider",
            "completionProvider",
            "documentSymbolProvider",
            "workspaceSymbolProvider",
            "referencesProvider",
            "renameProvider",
            "documentHighlightProvider",
        ]:
            assert capabilities.get(capability), (capability, capabilities)
        print("initialize capabilities: ok")

        client.notify("initialized", {})

        for path, text, uri in [
            (defs_path, DEFS_TEXT, defs_uri),
            (main_path, MAIN_TEXT, main_uri),
            (call_path, CALL_TEXT, call_uri),
        ]:
            client.notify("textDocument/didOpen", {
                "textDocument": {
                    "uri": uri,
                    "languageId": "lox",
                    "version": 1,
                    "text": text,
                }
            })

        completion = client.request("textDocument/completion", {
            "textDocument": {"uri": main_uri},
            "position": {"line": 0, "character": 0},
        })
        completion_labels = labels(completion)
        for expected in ["defer", "foreach", "in", "Widget", "create", "helper", "counter", "LIMIT"]:
            assert expected in completion_labels, (expected, sorted(completion_labels))
        print("completion: ok")

        helper_position = find_position(MAIN_TEXT, "helper(counter)")
        definition = client.request("textDocument/definition", {
            "textDocument": {"uri": main_uri},
            "position": helper_position,
        })
        assert definition["uri"] == defs_uri, definition
        helper_line = DEFS_TEXT[:DEFS_TEXT.index("fun helper")].count("\n")
        assert definition["range"]["start"]["line"] == helper_line, definition
        print("definition: ok")

        counter_position = find_position(MAIN_TEXT, "helper(counter)")
        counter_position["character"] += len("helper(")
        counter_definition = client.request("textDocument/definition", {
            "textDocument": {"uri": main_uri},
            "position": counter_position,
        })
        counter_line = DEFS_TEXT[:DEFS_TEXT.index("var counter")].count("\n")
        assert counter_definition["range"]["start"]["line"] == counter_line, counter_definition
        print("definition skips initializer use: ok")

        default_position = find_position(DEFS_TEXT, 'Widget.create("default")')
        widget_definition = client.request("textDocument/definition", {
            "textDocument": {"uri": defs_uri},
            "position": default_position,
        })
        widget_line = DEFS_TEXT[:DEFS_TEXT.index("class Widget")].count("\n")
        assert widget_definition["range"]["start"]["line"] == widget_line, widget_definition
        print("definition skips variable initializer: ok")

        hover = client.request("textDocument/hover", {
            "textDocument": {"uri": main_uri},
            "position": helper_position,
        })
        hover_value = hover["contents"]["value"]
        assert hover_value == "fun helper(value)\n\nAdds one to value.", repr(hover_value)
        print("hover: ok")

        describe_position = find_position(MAIN_TEXT, "describe()")
        describe_hover = client.request("textDocument/hover", {
            "textDocument": {"uri": main_uri},
            "position": describe_position,
        })
        describe_value = describe_hover["contents"]["value"]
        assert describe_value.startswith("Widget.describe()"), repr(describe_value)
        assert describe_value.count("\n---\n") == 0, repr(describe_value)
        print("method hover: ok")

        create_position = find_position(MAIN_TEXT, 'Widget.create("test")')
        create_position["character"] += len("Widget.")
        create_hover = client.request("textDocument/hover", {
            "textDocument": {"uri": main_uri},
            "position": create_position,
        })
        create_value = create_hover["contents"]["value"]
        assert create_value.startswith("static Widget.create(name)"), repr(create_value)
        print("static method hover: ok")

        signature_position = find_position(MAIN_TEXT, "helper(counter)")
        signature_position["character"] += len("helper(")
        signature_help = client.request("textDocument/signatureHelp", {
            "textDocument": {"uri": main_uri},
            "position": signature_position,
        })
        assert signature_help["signatures"][0]["label"] == "fun helper(value)", signature_help
        assert signature_help["activeParameter"] == 0, signature_help
        print("signature help: ok")

        symbols = client.request("textDocument/documentSymbol", {
            "textDocument": {"uri": defs_uri},
        })
        symbol_names = {symbol["name"] for symbol in symbols}
        for expected in ["Widget", "init", "describe", "create", "helper", "counter", "defaultWidget", "LIMIT"]:
            assert expected in symbol_names, (expected, symbol_names)
        describe_symbol = next(symbol for symbol in symbols if symbol["name"] == "describe")
        assert describe_symbol["kind"] == 6, describe_symbol
        assert describe_symbol.get("containerName") == "Widget", describe_symbol
        print("document symbols: ok")

        call_symbols = client.request("textDocument/documentSymbol", {
            "textDocument": {"uri": call_uri},
        })
        run_symbols = [symbol for symbol in call_symbols if symbol["name"] == "run"]
        assert len(run_symbols) == 1, call_symbols
        assert run_symbols[0]["kind"] == 12, run_symbols

        run_call = find_position(CALL_TEXT, "run();")
        call_highlights = client.request("textDocument/documentHighlight", {
            "textDocument": {"uri": call_uri},
            "position": run_call,
        })
        call_kinds = sorted(highlight["kind"] for highlight in call_highlights)
        assert call_kinds == [2, 3], call_highlights
        call_highlight = next(highlight for highlight in call_highlights
                              if highlight["range"]["start"]["line"] == run_call["line"])
        assert call_highlight["kind"] == 2, call_highlights
        print("top-level calls are not declarations: ok")

        workspace_symbols = client.request("workspace/symbol", {"query": "helper"})
        assert any(symbol["name"] == "helper" for symbol in workspace_symbols), workspace_symbols
        print("workspace symbols: ok")

        references = client.request("textDocument/references", {
            "textDocument": {"uri": main_uri},
            "position": counter_position,
            "context": {"includeDeclaration": True},
        })
        reference_uris = {reference["uri"] for reference in references}
        assert defs_uri in reference_uris, references
        assert main_uri in reference_uris, references
        print("references: ok")

        highlights = client.request("textDocument/documentHighlight", {
            "textDocument": {"uri": main_uri},
            "position": counter_position,
        })
        assert len(highlights) == 1, highlights
        assert highlights[0]["kind"] == 2, highlights
        print("document highlights: ok")

        rename = client.request("textDocument/rename", {
            "textDocument": {"uri": main_uri},
            "position": counter_position,
            "newName": "total",
        })
        assert set(rename["changes"]) == {defs_uri, main_uri}, rename
        edit_count = sum(len(edits) for edits in rename["changes"].values())
        assert edit_count == 2, rename
        for edits in rename["changes"].values():
            for edit in edits:
                assert edit["newText"] == "total", edit
        print("rename: ok")

        changed_text = MAIN_TEXT.replace("helper(counter)", "helper(total)")
        client.notify("textDocument/didChange", {
            "textDocument": {"uri": main_uri, "version": 2},
            "contentChanges": [{"text": changed_text}],
        })
        changed_completion = client.request("textDocument/completion", {
            "textDocument": {"uri": main_uri},
            "position": {"line": 0, "character": 0},
        })
        assert "defer" in labels(changed_completion), changed_completion
        print("didChange: ok")

        shutdown = client.request("shutdown", None)
        assert shutdown is None, shutdown
        print("shutdown: ok")

        client.notify("exit", None)
        proc.wait(timeout=5)
        assert proc.returncode == 0, proc.returncode
        print("exit: ok")

    except Exception:
        proc.kill()
        stderr = proc.stderr.read().decode("utf-8", errors="replace")
        if stderr:
            print("server stderr:", file=sys.stderr)
            print(stderr, file=sys.stderr)
        raise

    finally:
        shutil.rmtree(tempdir, ignore_errors=True)
        if proc.poll() is None:
            proc.kill()

    print("all LSP tests passed")


if __name__ == "__main__":
    main()
