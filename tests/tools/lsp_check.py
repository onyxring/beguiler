#!/usr/bin/env python3
"""LSP checks: drive `beguiler --lsp` over a document and check its diagnostics or a completion.

Each case opens one document, optionally asks for a completion at line:col (1-based line,
0-based column), and checks the diagnostics published for it and the completion labels. A case with
`request` sends that method with the document and line instead, and checks its JSON result holds
each `result_has` string.
Exits non-zero when any case fails.
"""
import json, os, subprocess, sys, threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BIN = os.path.join(ROOT, 'beguiler')

CASES = [
    # A patch that no longer matches its file is reported at its #includeI6.
    dict(name='I6 patch conflict', doc='tests/lsp/i6_patch_conflict.bgl', at=(1, 0), diagnostics=1),
    # The editor's Edit I6 patch finds a #mergeI6's patch and the file it changes, even when it fails.
    dict(name='I6 patch info', doc='tests/lsp/i6_patch_conflict.bgl', at=(3, 0), request='beguile/i6PatchInfo',
         result_has=['lookHookConflict.patch', 'stdlib/verblib.h']),
    # The editor's Create I6 patch lists the I6 files the document can reach.
    dict(name='I6 files', doc='tests/lsp/i6_patch_conflict.bgl', at=(1, 0), request='beguile/i6Files',
         result_has=['"name": "verblib"', '"name": "parser"']),
    # #mergeI6 completion offers patches, named without their extension.
    dict(name='I6 patch completion', doc='tests/lsp/i6_patch_completion.bgl', at=(2, 22),
         has=['patches/lookHook', 'patches/lookTopLine'], lacks=['patches/wrapVerblib']),
    # A namespace object completes its own members, not the root's operators and plumbing.
    dict(name='namespace completion', doc='tests/lsp/namespace_completion.bgl', at=(4, 8),
         has=['asm', 'ui', 'util'], lacks=['==(_bglobject)', 'instancename', 'print()', 'operator()']),
    # A Glulx-only library file opened on its own parses under the default target.
    dict(name='glulxWindow.bgl alone', doc='beguiLib/glulxWindow.bgl', at=(1, 0), no_diagnostics=True),
    # An error inside an interpolated string's expression leaves recovery after the string.
    dict(name='recovery after an interpolation error', doc='tests/lsp/interp_error_recovery.bgl', at=(1, 0), diagnostics=1),
    # A compiler warning reaches the editor as a diagnostic, as an error does.
    dict(name='warning as a diagnostic', doc='tests/lsp/warning_diagnostic.bgl', at=(1, 0), diagnostics=1),
    # A class found through #beguilerSettings includePaths is registered before the pre-scan, as in a compile.
    dict(name='includePaths class', doc='tests/lsp/include_path_class.bgl', at=(1, 0), no_diagnostics=True),
    # An error inside a class body is the only diagnostic: recovery leaves the class and the rest intact.
    dict(name='recovery inside a class body', doc='tests/lsp/class_error_recovery.bgl', at=(1, 0), diagnostics=1),
    # A setting an extension declares completes in a #beguilerSettings block above its include.
    dict(name='extension setting completion', doc='tests/lsp/ext_settings_completion.bgl', at=(2, 4),
         has=['stringHeapSize', 'stringCaptureSize', 'target']),
    # `cover = "` offers the PNG and JPEG files in the asset folder, not its other files.
    dict(name='cover completion', doc='tests/lsp/cover_completion.bgl', at=(2, 13),
         has=['front.png', 'back.jpg'], lacks=['notes.txt']),
    # An extension's settings, set above its include, raise no diagnostic.
    dict(name='extension settings valid', doc='tests/lsp/ext_settings_valid.bgl', at=(1, 0), no_diagnostics=True),
    # A misspelled int setting is still reported once the whole program is read.
    # `return` in a routine that returns an enum offers its members, then in-scope values of that type.
    dict(name='enum return completion', doc='tests/lsp/return_enum_completion.bgl', at=(4, 11),
         has=['calm', 'wary', 'angry', 'm'], lacks=['true', 'b']),
    # `return` in a routine that returns bool offers true and false.
    dict(name='bool return completion', doc='tests/lsp/return_bool_completion.bgl', at=(3, 11),
         has=['true', 'false', 'b'], lacks=['calm', 'm']),
    # A union return type offers the values of each of its enum and bool members.
    dict(name='union return completion', doc='tests/lsp/return_union_completion.bgl', at=(6, 11),
         has=['calm', 'angry', 'true', 'false', 'b', 'm'], lacks=['count']),
    # A union of an enum and a routine type offers the enum's members and routine values in scope.
    dict(name='enum or routine return completion', doc='tests/lsp/return_union_routine_completion.bgl', at=(6, 11),
         has=['calm', 'wary', 'angry', 'act', 'react'], lacks=['true', 'b']),
    # A base bnum offers the values of the bnums built on it, also after `|` in a combination.
    dict(name='bnum return completion', doc='tests/lsp/return_bnum_completion.bgl', at=(8, 18),
         has=['left', 'right', 'fixed', 'proportional', 's'], lacks=['portable', 'true', 'b']),
    # A base-bnum parameter offers the values of the bnums built on it, also after `|`.
    dict(name='bnum argument completion', doc='tests/lsp/arg_bnum_completion.bgl', at=(6, 24),
         has=['left', 'right', 'fixed', 'proportional'], lacks=['portable']),
    # A routine-typed parameter offers routines of a fitting signature by name.
    dict(name='routine argument completion', doc='tests/lsp/arg_routine_completion.bgl', at=(4, 19),
         has=['react'], lacks=['score']),
    # A type named like a local in scope (`Growth` beside `growth`) still lists its values.
    dict(name='type beside a local of its name', doc='tests/lsp/path_candidates.bgl', at=(8, 31), has=['seed', 'sprout']),
    # A `::` path is read from file scope: the object, not the member that hides it.
    dict(name='global path completion', doc='tests/lsp/path_candidates.bgl', at=(9, 24), has=['level']),
    # A chain of object-tree properties completes at each step.
    dict(name='object-tree chain completion', doc='tests/lsp/path_candidates.bgl', at=(10, 30), has=['sibling', 'child']),
    dict(name='unknown int setting', doc='tests/lsp/ext_settings_unknown.bgl', at=(1, 0), diagnostics=1),
    # Hover and signature help say a routine is a distributor; past its parameters the slot is the first again.
    dict(name='distributor hover', doc='tests/lsp/distributor_hover.bgl', at=(5, 5), request='textDocument/hover',
         result_has=['void say(string line)', 'distributor: called with several arguments']),
    dict(name='distributor signature help', doc='tests/lsp/distributor_hover.bgl', at=(5, 14), request='textDocument/signatureHelp',
         result_has=['distributor: called with several arguments', '"activeParameter": 0']),
]

def run_case(case):
    path = os.path.join(ROOT, case['doc'])
    uri = 'file://' + path
    p = subprocess.Popen([BIN, '--lsp'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, cwd=os.path.dirname(path))
    timer = threading.Timer(60, p.kill); timer.start()
    diags = []
    def send(o):
        b = json.dumps(o).encode()
        p.stdin.write(b'Content-Length: %d\r\n\r\n' % len(b) + b); p.stdin.flush()
    def recv(want):
        while True:
            h = b''
            while not h.endswith(b'\r\n\r\n'):
                c = p.stdout.read(1)
                if not c: return None
                h += c
            n = int([l for l in h.split(b'\r\n') if l.lower().startswith(b'content-length')][0].split(b':')[1])
            m = json.loads(p.stdout.read(n))
            if m.get('id') == want: return m
            if m.get('method') == 'textDocument/publishDiagnostics' and m['params']['uri'] == uri:
                diags[:] = [(d['range']['start']['line'] + 1, d['message']) for d in m['params']['diagnostics']]
    try:
        send({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
              'params': {'rootUri': 'file://' + os.path.dirname(path), 'capabilities': {}}})
        recv(1)
        send({'jsonrpc': '2.0', 'method': 'initialized', 'params': {}})
        send({'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {
              'uri': uri, 'languageId': 'beguile', 'version': 1, 'text': open(path).read()}}})
        line, col = case['at']
        if 'request' in case:
            params = {'uri': uri, 'line': line - 1}
            if case['request'].startswith('textDocument/'):
                params = {'textDocument': {'uri': uri}, 'position': {'line': line - 1, 'character': col}}
            send({'jsonrpc': '2.0', 'id': 2, 'method': case['request'], 'params': params})
        else:
            send({'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion', 'params': {
                  'textDocument': {'uri': uri}, 'position': {'line': line - 1, 'character': col}}})
        res = recv(2)
    finally:
        timer.cancel(); p.kill()
    if res is None: return ['no response from the server']
    if 'request' in case:
        text = json.dumps(res.get('result'))
        return [f'{case["request"]} result lacks {x!r}: {text[:200]}' for x in case.get('result_has', []) if x not in text]
    result = res.get('result') or []
    labels = [x['label'] for x in (result['items'] if isinstance(result, dict) else result)]
    problems = []
    if case.get('no_diagnostics') and diags:
        problems += [f'diagnostic at line {l}: {m}' for l, m in diags[:5]]
    if 'diagnostics' in case and len(diags) != case['diagnostics']:
        problems += [f'{len(diags)} diagnostics, want {case["diagnostics"]}'] + [f'line {l}: {m}' for l, m in diags[:5]]
    problems += [f'completion lacks {x!r}' for x in case.get('has', []) if x not in labels]
    problems += [f'completion offers {x!r}' for x in case.get('lacks', []) if x in labels]
    return problems

def main():
    failed = 0
    for case in CASES:
        problems = run_case(case)
        if problems:
            failed += 1
            print(f'  FAIL: {case["name"]}')
            for pr in problems: print(f'    {pr}')
    print(f'LSP checks: {len(CASES) - failed} pass, {failed} fail')
    return 1 if failed else 0

if __name__ == '__main__':
    sys.exit(main())
