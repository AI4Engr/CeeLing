"""Drives the REAL cppdbg debug adapter that VS Code uses (OpenDebugAD7, from the Microsoft C/C++ extension) with the launch configuration in
tools/vscode/launch.json, over the Debug Adapter Protocol, against a CeeLing program built with `cling -g`. It checks that a breakpoint set on a
LINE OF THE .clg FILE is accepted and hit, that the stopped location and the stack are .clg lines, that a variable of the program can be read, and
that `next` and `stepOut` move through .clg lines. Skipped (exit 77, with a message) when the C/C++ extension, gdb or g++ is not found.
  python -I tests/debug/vscode_dap_test.py --cling build/cling.exe [--gdb PATH] [--gxx PATH] [--adapter PATH]
It does not drive VS Code's window: what the editor draws (the highlighted line, the panels) is not checked here."""
import argparse, glob, json, os, queue, shutil, subprocess, sys, tempfile, threading, time

ap = argparse.ArgumentParser()
ap.add_argument('--cling', required=True)
ap.add_argument('--gdb', default=shutil.which('gdb'))
ap.add_argument('--gxx', default=shutil.which('g++'))
ap.add_argument('--adapter')
ap.add_argument('--control', choices=['no-skips', 'no-lines'], help='negative control: break the configuration on purpose; the test must then FAIL')
a = ap.parse_args()
here = os.path.dirname(os.path.abspath(__file__))
repo = os.path.dirname(os.path.dirname(here))
if not a.adapter:
    pattern = os.path.join(os.path.expanduser('~'), '.vscode', 'extensions', 'ms-vscode.cpptools-*', 'debugAdapters', 'bin', 'OpenDebugAD7*')
    for c in sorted(glob.glob(pattern)):
        if not c.endswith(('.dll', '.pdb', '.json')):
            a.adapter = c
if not a.adapter or not a.gdb or not a.gxx:
    print('SKIPPED: needs the VS Code C/C++ extension (OpenDebugAD7), gdb and g++ (adapter=%s gdb=%s g++=%s)' % (a.adapter, a.gdb, a.gxx))
    sys.exit(77)

work = tempfile.mkdtemp(prefix='clg_dap_')
shutil.copy(os.path.join(repo, 'examples', 'account.clg'), work)
os.chdir(work)
subprocess.check_call([os.path.abspath(a.cling) if os.path.exists(a.cling) else a.cling] + ([] if a.control == 'no-lines' else ['-g']) + ['account.clg', '--cpp', 'account.debug.cpp'], stdout=subprocess.DEVNULL)
subprocess.check_call([a.gxx, '-std=c++17', '-pthread', '-g', '-O0', 'account.debug.cpp', '-o', 'account.debug.exe'])
clg = os.path.join(work, 'account.clg')

# the launch configuration shipped in tools/vscode/launch.json, with the variables VS Code would substitute (the build task is run by hand above)
cfg = json.load(open(os.path.join(repo, 'tools', 'vscode', 'launch.json'), encoding='utf-8'))['configurations'][0]
subs = {'${fileDirname}': work.replace('\\', '/'), '${fileBasenameNoExtension}': 'account', '${workspaceFolder}': repo.replace('\\', '/')}
def fill(v):
    if isinstance(v, str):
        for k, x in subs.items():
            v = v.replace(k, x)
        return v
    if isinstance(v, list):
        return [fill(i) for i in v]
    if isinstance(v, dict):
        return {k: fill(i) for k, i in v.items() if k != 'preLaunchTask'}
    return v
cfg = fill(cfg)
cfg['miDebuggerPath'] = a.gdb
if a.control == 'no-skips':
    cfg['setupCommands'] = [c for c in cfg['setupCommands'] if 'skip' not in c['text']]

p = subprocess.Popen([a.adapter], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
inbox = queue.Queue()
def reader():
    f = p.stdout
    while True:
        hdr = b''
        while not hdr.endswith(b'\r\n\r\n'):
            ch = f.read(1)
            if not ch:
                inbox.put(None)
                return
            hdr += ch
        n = int([l for l in hdr.decode().split('\r\n') if l.lower().startswith('content-length')][0].split(':')[1])
        inbox.put(json.loads(f.read(n)))
threading.Thread(target=reader, daemon=True).start()
seq = [0]
def send(cmd, args=None):
    seq[0] += 1
    body = json.dumps({'seq': seq[0], 'type': 'request', 'command': cmd, 'arguments': args or {}}).encode()
    p.stdin.write(b'Content-Length: %d\r\n\r\n' % len(body) + body)
    p.stdin.flush()
    return seq[0]
def wait(pred, what, timeout=60):
    end = time.time() + timeout
    while time.time() < end:
        try:
            m = inbox.get(timeout=1)
        except queue.Empty:
            continue
        if m is None:
            raise SystemExit('adapter exited while waiting for ' + what)
        if pred(m):
            return m
    raise SystemExit('timeout waiting for ' + what)
def is_event(name):
    return lambda m: m.get('type') == 'event' and m.get('event') == name
def call(cmd, args=None):
    s = send(cmd, args)
    r = wait(lambda m: m.get('type') == 'response' and m.get('request_seq') == s, cmd)
    if not r.get('success'):
        raise SystemExit('%s failed: %s' % (cmd, r.get('message')))
    return r.get('body') or {}
ok = bad = 0
def check(name, cond, detail=''):
    global ok, bad
    if cond:
        ok += 1
        print('PASS', name)
    else:
        bad += 1
        print('FAIL', name, detail)
def in_clg(frame):
    return frame.get('source', {}).get('path', '').replace('\\', '/').endswith('account.clg')

call('initialize', {'adapterID': 'cppdbg', 'linesStartAt1': True, 'columnsStartAt1': True, 'pathFormat': 'path'})
send('launch', cfg)
wait(is_event('initialized'), 'initialized')
bp = call('setBreakpoints', {'source': {'path': clg}, 'breakpoints': [{'line': 13}]})
check('a breakpoint set on a line of the .clg file is accepted', bool(bp['breakpoints']) and bp['breakpoints'][0].get('verified'), bp)
call('configurationDone')
st = wait(is_event('stopped'), 'stop at the breakpoint', 90)
tid = st['body']['threadId']
top = call('stackTrace', {'threadId': tid})['stackFrames'][0]
check('it stops in the .clg file at line 13', in_clg(top) and top['line'] == 13, top)
call('stepIn', {'threadId': tid})
wait(is_event('stopped'), 'stop after stepIn')
frames = call('stackTrace', {'threadId': tid})['stackFrames']
top = frames[0]
check('stepping in goes to the method Account::deposit, over the library code, at line 7 of the .clg', 'deposit' in top['name'] and in_clg(top) and top['line'] == 7, top)
check('the caller is main, at line 13 of the .clg', len(frames) > 1 and frames[1]['name'].startswith('main') and frames[1]['line'] == 13 and in_clg(frames[1]), frames[1:2])
scopes = call('scopes', {'frameId': top['id']})['scopes']
shown = {}
for sc in scopes:
    for v in call('variables', {'variablesReference': sc['variablesReference']})['variables']:
        shown[v['name']] = v.get('value')
check('the parameter `amount` is shown with its value 50', shown.get('amount') == '50', shown)
call('next', {'threadId': tid})
wait(is_event('stopped'), 'stop after next')
f2 = call('stackTrace', {'threadId': tid})['stackFrames'][0]
check('`next` moves to the next .clg line (8)', f2['line'] == 8 and in_clg(f2), f2)
call('stepOut', {'threadId': tid})
wait(is_event('stopped'), 'stop after stepOut')
f3 = call('stackTrace', {'threadId': tid})['stackFrames'][0]
check('stepping out returns to main, in the .clg', f3['name'].startswith('main') and in_clg(f3), f3)
call('continue', {'threadId': tid})
wait(lambda m: m.get('type') == 'event' and m.get('event') in ('terminated', 'exited'), 'the program to end', 60)
check('the program runs to its end', True)
try:
    send('disconnect', {})
except Exception:
    pass
p.kill()
os.chdir(repo)
shutil.rmtree(work, ignore_errors=True)
print('vscode dap test: %d passed, %d failed' % (ok, bad))
sys.exit(1 if bad else 0)
