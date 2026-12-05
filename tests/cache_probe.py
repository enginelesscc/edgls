"""Exercise compressed index reuse, invalidation, corruption, and dirty buffers."""
import json, os, queue, subprocess, sys, threading, time
from pathlib import Path

import shutil
import tempfile

_scratch = tempfile.TemporaryDirectory(prefix="edgls-test-")
root = Path(_scratch.name) / 'cache-probe'
root.mkdir(exist_ok=True)
cache = root / '.vs' / '.edglsp'
if '--long-path' in sys.argv:
    while len(str(cache)) < 260:
        cache /= 'nested-cache-directory'
cache.mkdir(parents=True, exist_ok=True)
source, header = root / 'cache_test.cpp', root / 'cache_test.h'
source_text = '#include "cache_test.h"\nint disk_symbol() { return HEADER_VALUE; }\n'
source.write_bytes(source_text.encode('utf-8'))
header.write_text('#define HEADER_VALUE 17\n', encoding='utf-8')
server = Path(sys.argv[1]).resolve()
driver = shutil.which("clang-cl") or "clang-cl"
(root / 'compile_commands.json').write_text(json.dumps([{'directory': str(root), 'file': str(source),
    'arguments': [driver, '/nologo', '/c', str(source)]}]), encoding='utf-8')


def run(text, name, first=source, second=None):
    log = root / (name + '.log')
    with log.open('wb') as err:
        proc = subprocess.Popen([str(server), '-v', '1'], cwd=root, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=err)
        messages = queue.Queue()
        def read():
            while True:
                headers = {}
                while True:
                    line = proc.stdout.readline()
                    if not line: return
                    if line in (b'\r\n', b'\n'): break
                    key, value = line.decode().split(':', 1)
                    headers[key.lower()] = value.strip()
                messages.put(json.loads(proc.stdout.read(int(headers['content-length']))))
        threading.Thread(target=read, daemon=True).start()
        def send(method, params, id=None):
            msg = {'jsonrpc':'2.0', 'method':method, 'params':params}
            if id is not None: msg['id'] = id
            data = json.dumps(msg).encode()
            proc.stdin.write(b'Content-Length: %d\r\n\r\n' % len(data) + data); proc.stdin.flush()
        def reply(id):
            while True:
                message = messages.get(timeout=40)
                if message.get('id') == id:
                    return message
        try:
            options = {'compilationDatabaseDirectory':str(root), 'cache':{'directory':str(cache)},
                'index':{'threads':1, 'interactiveThreads':1, 'initialBlacklist':['.*']},
                'diagnostics':{'onOpen':-1,'onChange':-1}, 'request':{'timeout':30000}}
            send('initialize', {'processId':os.getpid(),'rootUri':root.as_uri(),
                'capabilities':{},'initializationOptions':options}, 1)
            reply(1)
            send('initialized', {})
            documents = [(first, text)]
            if second is not None:
                documents.append((second, second.read_text(encoding='utf-8')))
            for id, (path, contents) in enumerate(documents, 2):
                document = {'uri':path.as_uri()}
                send('textDocument/didOpen', {'textDocument':{**document,'languageId':'cpp','version':1,'text':contents}})
                send('textDocument/documentSymbol', {'textDocument':document}, id)
                response = reply(id)
                if response.get('error') or not response.get('result'):
                    raise AssertionError('No indexed symbols: ' + str(response))
            time.sleep(.25)
            if second is not None:
                send('workspace/symbol', {'query':'CacheWarmSharedSymbol'}, 4)
                response = reply(4)
        finally:
            if proc.poll() is None: proc.kill()
            proc.wait(timeout=10)
    return json.dumps(response['result']), log.read_text(errors='replace')

cold, log = run(source_text, 'cold')
assert 'disk_symbol' in cold and 'index start ' in log
blobs = list(cache.rglob('*.lz4'))
assert blobs and all(p.read_bytes().startswith(b'EDGLZ4\x01\x00') for p in blobs)
warm, log = run(source_text, 'warm')
assert 'disk_symbol' in warm and 'load cache for ' in log and 'index start ' not in log, 'warm cache missed'
header.write_text('#define HEADER_VALUE 18\n', encoding='utf-8')
stamp = time.time() + 5
os.utime(header, (stamp, stamp))
_, log = run(source_text, 'header-changed')
assert 'index start ' in log, 'changed header did not invalidate cache'
dirty, log = run(source_text.replace('disk_symbol', 'unsaved_symbol'), 'dirty')
assert 'unsaved_symbol' in dirty and 'index start ' in log, 'dirty buffer was not parsed'
again, log = run(source_text.replace('disk_symbol', 'unsaved_symbol'), 'dirty-warm')
assert 'unsaved_symbol' in again and 'load cache for ' in log and 'index start ' not in log, 'dirty buffer cache missed'
clean, log = run(source_text, 'after-dirty')
assert 'disk_symbol' in clean and 'unsaved_symbol' not in clean, 'dirty buffer poisoned cache'
main_blob = next(p for p in cache.rglob('*.lz4') if 'cache_test.cpp' in p.name)
main_blob.write_bytes(b'broken')
_, log = run(source_text, 'corrupt')
assert 'index start ' in log, 'corrupt cache did not trigger reindex'
shared = root / 'cache_shared.h'
shared.write_text('struct CacheWarmSharedSymbol {};\n', encoding='utf-8')
pair = [root / 'first.cpp', root / 'second.cpp']
for path in pair:
    path.write_bytes(f'#include "cache_shared.h"\nint {path.stem}_symbol;\n'.encode('utf-8'))
(root / 'compile_commands.json').write_text(json.dumps([
    {'directory': str(root), 'file': str(path), 'arguments': [driver, '/c', str(path)]} for path in pair
]), encoding='utf-8')
for name, (first, second) in [('shared-cold', pair), ('shared-reverse', pair[::-1]), ('shared-forward', pair)]:
    symbols, log = run(first.read_text(encoding='utf-8'), name, first, second)
    assert 'CacheWarmSharedSymbol' in symbols and 'cache_shared.h' in symbols, name
    if name != 'shared-cold':
        assert log.count('load cache for ') == 2 and 'index start ' not in log, name
print('PASS: LZ4 cache, warm reuse, dependency invalidation, dirty buffer, corruption recovery')
