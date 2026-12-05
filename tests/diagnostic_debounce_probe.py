"""Check that rapid edits coalesce and diagnostics follow the latest buffer."""
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import threading
import time

import shutil
import tempfile

_scratch = tempfile.TemporaryDirectory(prefix="edgls-test-")
root = Path(_scratch.name) / 'diagnostic-debounce-probe'
root.mkdir(exist_ok=True)
if not os.environ.get('INCLUDE'):
    raise SystemExit('Run from a matching Visual Studio developer environment.')
source = root / 'sample.cpp'
source.write_text('int initial_value;\n', encoding='utf-8')
driver = shutil.which("clang-cl") or "clang-cl"
(root / 'compile_commands.json').write_text(json.dumps([{
    'directory': str(root), 'file': str(source),
    'arguments': [driver, '--target=i686-pc-windows-msvc', '/std:c++20', '/c', str(source)],
}]), encoding='utf-8')
server = (Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else
          Path(__file__).resolve().parents[1] / 'out/windows/edgls.exe')
proc = subprocess.Popen([str(server), '-v', '1'], cwd=root, stdin=subprocess.PIPE,
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
messages = queue.Queue()
logs = []

def read_messages():
    while True:
        headers = {}
        while True:
            line = proc.stdout.readline()
            if not line:
                return
            if line in (b'\r\n', b'\n'):
                break
            key, value = line.decode('ascii').split(':', 1)
            headers[key.lower()] = value.strip()
        messages.put(json.loads(proc.stdout.read(int(headers['content-length']))))

def read_logs():
    logs.extend(iter(proc.stderr.readline, b''))

threading.Thread(target=read_messages, daemon=True).start()
threading.Thread(target=read_logs, daemon=True).start()

def send(method, params, request_id=None):
    message = {'jsonrpc': '2.0', 'method': method, 'params': params}
    if request_id is not None:
        message['id'] = request_id
    raw = json.dumps(message).encode('utf-8')
    proc.stdin.write(b'Content-Length: %d\r\n\r\n' % len(raw) + raw)
    proc.stdin.flush()

def wait_for(predicate, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        message = messages.get(timeout=max(.1, deadline - time.monotonic()))
        if predicate(message):
            return message
    raise RuntimeError('Timed out waiting for diagnostics.')

try:
    options = {'compilationDatabaseDirectory': str(root), 'cache': {'directory': ''},
               'index': {'threads': 1, 'interactiveThreads': 1, 'blacklist': ['.*']},
               'diagnostics': {'onOpen': -1, 'onChange': 250, 'onSave': -1}}
    send('initialize', {'processId': os.getpid(), 'rootUri': root.as_uri(),
                        'capabilities': {}, 'initializationOptions': options}, 1)
    wait_for(lambda m: m.get('id') == 1)
    send('initialized', {})
    document = {'uri': source.as_uri()}
    send('textDocument/didOpen', {'textDocument': {**document, 'languageId': 'cpp', 'version': 1,
                                                   'text': 'int initial_value;\n'}})
    for i in range(20):
        send('textDocument/didChange', {'textDocument': {**document, 'version': i + 2},
                                        'contentChanges': [{'text': f'int value = missing_{i};\n'}]})
        time.sleep(.025)
    wait_for(lambda m: m.get('method') == 'textDocument/publishDiagnostics' and
             any('missing_19' in d.get('message', '') for d in m['params']['diagnostics']))
    time.sleep(.4)
    starts = b''.join(logs).count(b'diagnostic parse start ')
    if starts != 1:
        raise RuntimeError('Expected one diagnostic parse for the edit burst; got ' + str(starts))
    send('textDocument/didChange', {'textDocument': {**document, 'version': 22},
                                    'contentChanges': [{'text': 'int value = 17;\n'}]})
    wait_for(lambda m: m.get('method') == 'textDocument/publishDiagnostics' and not m['params']['diagnostics'])
    print('Rapid edits coalesced into one diagnostic parse; latest buffer and correction passed.')
    slow_text = ''.join(f'int pending_value_{i};\n' for i in range(60000)) + 'int value = obsolete_symbol;\n'
    send('textDocument/didChange', {'textDocument': {**document, 'version': 23},
                                    'contentChanges': [{'text': slow_text}]})
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and b''.join(logs).count(b'diagnostic parse start ') < 3:
        time.sleep(.01)
    if b''.join(logs).count(b'diagnostic parse start ') < 3:
        raise RuntimeError('The slow diagnostic parse did not start.')
    send('textDocument/didChange', {'textDocument': {**document, 'version': 24},
                                    'contentChanges': [{'text': 'int value = current_symbol;\n'}]})
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        message = messages.get(timeout=max(.1, deadline - time.monotonic()))
        if message.get('method') != 'textDocument/publishDiagnostics':
            continue
        text = ' '.join(d.get('message', '') for d in message['params']['diagnostics'])
        if 'obsolete_symbol' in text:
            raise RuntimeError('An outdated diagnostic was published after the buffer changed.')
        if 'current_symbol' in text:
            print('Outdated in-flight diagnostics were discarded: passed.')
            break
    else:
        raise RuntimeError('Timed out waiting for the current-buffer diagnostic.')
finally:
    if proc.poll() is None:
        proc.kill()
    proc.wait(timeout=10)
    (root / 'server.log').write_bytes(b''.join(logs))
