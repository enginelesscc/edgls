"""Exercise C++ expression completion through the live LSP with unsaved edits."""
import argparse
import json
import queue
import shutil
import subprocess
import tempfile
import threading
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("server", type=Path)
parser.add_argument("--compiler", default=shutil.which("clang++") or "clang++")
options = parser.parse_args()
server = options.server.resolve()
fixture = r"""
struct Other { int other; };
struct Item { int alpha, _UncheckedEnd, _lower, public_name; void call(int); };
template<class T> struct Proxy { T* operator->() const; int proxy_only; };
template<class T> struct Ref { Proxy<T> operator->() const; void reset(); };
struct Ops {
  Item& operator[](int);
  Item const& operator[](int) const;
  Ref<Item> operator()(int);
  Item& operator*();
  Ref<Item> operator++(int);
  Other operator()(double);
};
Item operator+(Ops, int);
Other operator+(Ops, double);
Ref<Item> operator,(Ops, int);
using Alias = Ref<Item>;
void test(Ops ops, Alias stream, Item *raw, Item *Item::*member, bool yes) {
  /* marker */
}
"""

def read_messages(stream, messages):
    while True:
        headers = {}
        while True:
            line = stream.readline()
            if not line:
                return
            if line == b"\r\n":
                break
            key, value = line.decode("ascii").split(":", 1)
            headers[key.lower()] = value.strip()
        messages.put(json.loads(stream.read(int(headers["content-length"]))))

with tempfile.TemporaryDirectory(prefix="member-completion-") as directory:
    root = Path(directory)
    source = root / "sample.cpp"
    header = root / "types.hpp"
    header.write_text("#pragma once\nstruct FromHeader { int before_edit; };\n")
    fixture = '#include "types.hpp"\n' + fixture.replace("bool yes)", "FromHeader header, bool yes)")
    source.write_text(fixture, encoding="utf-8")
    driver = Path(options.compiler).name.lower()
    flags = ["/std:c++17", "/c"] if driver in ("cl", "cl.exe", "clang-cl", "clang-cl.exe") else ["-std=c++17", "-c"]
    if "clang++" in driver:
        pch = root / "types.pch"
        subprocess.run([options.compiler, "-std=c++17", "-x", "c++-header", str(header), "-o", str(pch)], check=True)
        flags += ["-include-pch", str(pch)]
    (root / "compile_commands.json").write_text(json.dumps([{
        "directory": str(root), "file": str(source),
        "arguments": [options.compiler, *flags, str(source)],
    }]))
    with (root / "server.log").open("wb") as log:
        proc = subprocess.Popen([str(server)], cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
        messages = queue.Queue()
        threading.Thread(target=read_messages, args=(proc.stdout, messages), daemon=True).start()
        request_id = 0

        def send(method, params, ident=None):
            data = {"jsonrpc": "2.0", "method": method, "params": params}
            if ident is not None:
                data["id"] = ident
            payload = json.dumps(data).encode()
            proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(payload) + payload)
            proc.stdin.flush()

        def request(method, params):
            global request_id
            request_id += 1
            send(method, params, request_id)
            while True:
                result = messages.get(timeout=60)
                if result.get("id") == request_id:
                    if "error" in result:
                        raise RuntimeError(result["error"])
                    return result["result"]

        doc = {"uri": source.as_uri()}
        version = 1

        def check(expression, present, absent=(), hidden=False, template=fixture):
            global version
            version += 1
            before, after = template.split("/* marker */")
            # Leave an incomplete expression in the live buffer. The disk file
            # has no expression at this position.
            text = before + expression + ";\n" + after
            send("textDocument/didChange", {"textDocument": {**doc, "version": version},
                                          "contentChanges": [{"text": text}]})
            prefix = before + expression
            column = len(prefix.rsplit("\n", 1)[-1].encode("utf-16-le")) // 2
            trigger = expression[-1]
            context = ({"triggerKind": 2, "triggerCharacter": trigger} if trigger in ".>" else {"triggerKind": 3})
            result = request("textDocument/completion", {"textDocument": doc, "position": {
                "line": prefix.count("\n"), "character": column}, "context": context})
            names = {i.get("filterText") or i["label"].split("(")[0] for i in result["items"]}
            if not set(present) <= names or set(absent) & names or (hidden and not result["isIncomplete"]):
                raise AssertionError((expression, sorted(names), result["isIncomplete"]))

        try:
            request("initialize", {"rootUri": root.as_uri(), "capabilities": {}, "initializationOptions": {
                "compilationDatabaseDirectory": str(root), "cache": {"directory": str(root / "cache")},
                "index": {"threads": 1, "initialBlacklist": [".*"]}, "diagnostics": {"onChange": -1}}})
            send("initialized", {})
            send("textDocument/didOpen", {"textDocument": {**doc, "languageId": "cpp", "version": 1, "text": fixture}})
            for expression in ("stream->", "ops[1].", "(*ops).", "ops(1)->", "(ops + 1).",
                               "ops++->", "(ops, 1)->", "(yes ? raw : raw)->", "(raw->*member)->",
                               "/* \U0001f600 */ stream->", "ops\n    (1)\n    ->"):
                check(expression, ["alpha", "call", "public_name"], ["_UncheckedEnd", "_lower", "reset", "proxy_only"], True)
            check("(ops + 1.0).", ["other"], ["alpha"])
            check("ops(1.0).", ["other"], ["alpha"])
            check("stream->\n    al", ["alpha"], ["reset"])
            check("(1 + 2).", [], ["alpha", "other", "reset"])
            check("stream.", ["reset"], ["alpha"])
            check("stream->_", ["_UncheckedEnd", "_lower"], ["alpha"])
            check("stream->_Un", ["_UncheckedEnd"], ["_lower"])
            check("stream->Un", [], ["_UncheckedEnd"])
            check("stream->", ["alpha"], ["_UncheckedEnd"])
            check("raw->", ["alpha"], ["other"])
            check("raw->", ["other"], ["alpha"], template=fixture.replace("Item *raw", "Other *raw"))
            check("header.", ["before_edit"])
            send("textDocument/didOpen", {"textDocument": {"uri": header.as_uri(), "languageId": "cpp", "version": 1,
                                                          "text": header.read_text()}})
            send("textDocument/didChange", {"textDocument": {"uri": header.as_uri(), "version": 2},
                                            "contentChanges": [{"text": "#pragma once\nstruct FromHeader { int after_edit; };\n"}]})
            check("header.", ["after_edit"], ["before_edit"])
            header_text = "#pragma once\nstruct FromHeader { int member; };\ninline void use(FromHeader h) { h.; }\n"
            send("textDocument/didChange", {"textDocument": {"uri": header.as_uri(), "version": 3},
                                            "contentChanges": [{"text": header_text}]})
            result = request("textDocument/completion", {"textDocument": {"uri": header.as_uri()},
                "position": {"line": 2, "character": header_text.splitlines()[2].index("h.;") + 2},
                "context": {"triggerKind": 2, "triggerCharacter": "."}})
            assert any(item["label"] == "member" for item in result["items"]), "header member lookup"
            request("shutdown", None)
            send("exit", None)
            if proc.wait(timeout=10) != 0:
                raise RuntimeError("Server exited abnormally")
            print("Member completion passed for operators, overloads, dirty buffers and underscore prefixes.")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
