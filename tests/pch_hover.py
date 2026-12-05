"""Verify that unsaved shared-header edits reach hover in an open, non-unity source."""
import argparse
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import tempfile
import threading
import time


def check(server, root, build, source, header):
    with (root / "lsp.log").open("wb") as log:
        proc = subprocess.Popen([str(server)], cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
        replies = queue.Queue()

        def receive():
            while True:
                headers = {}
                while True:
                    line = proc.stdout.readline()
                    if not line:
                        replies.put(None)
                        return
                    if line == b"\r\n":
                        break
                    key, value = line.decode("ascii").split(":", 1)
                    headers[key.lower()] = value.strip()
                replies.put(json.loads(proc.stdout.read(int(headers["content-length"]))))

        threading.Thread(target=receive, daemon=True).start()

        def send(method, params, ident=None):
            message = dict(jsonrpc="2.0", method=method, params=params)
            if ident is not None:
                message["id"] = ident
            payload = json.dumps(message).encode()
            proc.stdin.write(f"Content-Length: {len(payload)}\r\n\r\n".encode() + payload)
            proc.stdin.flush()

        def result(ident):
            deadline = time.monotonic() + 60
            while True:
                msg = replies.get(timeout=max(0.01, deadline - time.monotonic()))
                if msg is None or "error" in msg:
                    raise RuntimeError(msg or "Language server exited")
                if msg.get("id") == ident:
                    return msg["result"]

        try:
            send("initialize", {"processId": os.getpid(), "rootUri": root.as_uri(), "capabilities": {},
                                "initializationOptions": {"compilationDatabaseDirectory": str(build),
                                    "cache": {"directory": str(root / "index")},
                                    "index": {"staged": True, "onChange": True, "threads": 1,
                                              "interactiveThreads": 1, "initialNoLinkage": True}}}, 1)
            result(1)
            send("initialized", {})
            base = header.read_text()
            code = source.read_text() + "\n"
            def overlay(kind):
                return base + "\n#define SAMPLE_SCALAR " + kind + "\n"

            def open_doc(path, text):
                send("textDocument/didOpen", {"textDocument": {"uri": path.as_uri(), "languageId": "cpp",
                                                               "version": 1, "text": text}})
            open_doc(header, overlay("double"))
            open_doc(source, code)
            target = {"uri": source.as_uri()}
            line = next(i for i, row in enumerate(code.splitlines()) if "return reading" in row)
            pos = {"line": line, "character": code.splitlines()[line].index("reading") + 1}
            for version, kind in enumerate(("double", "float", "bool", "int", "double"), 1):
                started = time.perf_counter()
                if version > 1:
                    send("$edg/activeDocument", {"uri": header.as_uri()})
                    send("textDocument/didChange", {"textDocument": {"uri": header.as_uri(), "version": version},
                                                   "contentChanges": [{"text": overlay(kind)}]})
                send("$edg/activeDocument", target)
                send("textDocument/hover", {"textDocument": target, "position": pos}, 10 + version)
                hover = result(10 + version)
                elapsed = (time.perf_counter() - started) * 1000
                assert hover and re.search(r"\b" + kind + r"\b", str(hover["contents"])), (kind, hover)
                print(f"{kind:6s} {elapsed:.1f} ms")
            send("shutdown", None, 2)
            result(2)
            send("exit", None)
            assert proc.wait(timeout=60) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server", type=Path)
    parser.add_argument("--clang", default=shutil.which("clang-cl"))
    args = parser.parse_args()
    if not args.clang or not os.environ.get("INCLUDE"):
        parser.error("Use a Visual Studio developer prompt and put the matching clang-cl on PATH.")
    with tempfile.TemporaryDirectory(prefix="edgls-pch-") as directory:
        root = Path(directory).resolve()
        source, header, build = root / "sample.cpp", root / "common.hpp", root / "build"
        header.write_text("#pragma once\nstruct Sample { int member; };\n")
        source.write_text("#ifndef SAMPLE_SCALAR\n#define SAMPLE_SCALAR int\n#endif\n"
                          "auto read_value() {\n  const auto reading = SAMPLE_SCALAR(0);\n  return reading;\n}\n")
        (root / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.21)\nproject(example LANGUAGES CXX)\n"
            "add_library(sample STATIC sample.cpp)\ntarget_precompile_headers(sample PRIVATE common.hpp)\n")
        arch = "i686" if os.environ.get("VSCMD_ARG_TGT_ARCH") == "x86" else "x86_64"
        subprocess.run(["cmake", "-S", str(root), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DCMAKE_UNITY_BUILD=OFF",
                        f"-DCMAKE_CXX_COMPILER={args.clang}", f"-DCMAKE_CXX_COMPILER_TARGET={arch}-pc-windows-msvc"],
                       check=True)
        subprocess.run(["cmake", "--build", str(build)], check=True)
        check(args.server.resolve(), root, build, source, header)


if __name__ == "__main__":
    main()
