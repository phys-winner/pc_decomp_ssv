"""C-level SplitSecond settings checkpoints. No persistent credit or reverse substitution."""
from collections import Counter
import hashlib
import os
import re

from generated_roster import inventory, owners, distinct_sources
import settings_qa_contract as qa

GAME = 'splitsecond'
_DISPATCH = '1b56ee0d0f5a3cd811ac277803d9c6758ea4ed7b0e5a46a4d3a6be6845554364'
_ADVICE = 'regenerate with QA deferred to build or review the changed generated C'
_GUARDS = {'0047AE82': 'functions_0026.c', '0047D39B': 'functions_0027.c',
           '0080E3AA': 'functions_0243.c'}
_HEADING = 'functions_0027.c'
_SIZES = [100] * 153 + [14, 15, 71] + [100] * 568 + [51]
SPLITS = frozenset({15314, 15329})  # The two boundaries inside batch 153.


def require(ok, where, reason):
    if not ok:
        raise qa.QAError(f'{where}: QA {reason}; {_ADVICE}')


def check_roster(report, units, *, partial=False):
    """Match the ordered dispatch pin AND physical grouping of this revision.

    100 per group, except the 7.5 MB split at batch 153 and final partial
    batch. A scratch seed may omit files but never change their assignment.
    """
    entries = [int(a, 0) for a in report['dispatch_entries']]
    digest = hashlib.sha256(b''.join(a.to_bytes(4, 'little') for a in entries))
    require(digest.hexdigest() == _DISPATCH and len(report['sources']) == 725,
            GAME, 'dispatch or source roster changed')
    expected = {}
    offset = 0
    for i, size in enumerate(_SIZES):
        expected[f'functions_{i:04d}.c'] = entries[offset:offset + size]
        offset += size
    require(list(expected) == report['sources'] and (partial or len(units) == len(expected)),
            GAME, 'incomplete or reordered roster')
    for path, (addresses, _) in units.items():
        require(addresses == expected.get(path.name), path, 'owner placement changed')


def checked_read(path, pin):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == pin, path, 'source changed')
    return data


def check_peers(path, data, *, guarded=False):
    """A generated peer identity belongs only in its assigned physical unit."""
    import port_settings_hooks as hooks
    text = data.decode()
    for pc in hooks._PEERS:
        site = hooks._peer_site(text, pc)
        if path.name == _GUARDS[pc]:
            require(isinstance(site, tuple), path, 'invalid guard:' + pc)
            if guarded:
                require(not site[1], path, 'lost guard ' + pc)
        else:
            require(site is None, path, 'misplaced guard:' + pc)


def check_raw(path, data, *, emitted=False):
    import port_settings_hooks as hooks
    check_peers(path, data)
    if path.name == _HEADING:
        text = data.decode()
        require(isinstance(hooks._d39b_site(text), tuple), path, 'invalid guard:0047D39B')
        require(hooks._heading_site(text) == 'original', path, 'invalid heading')
    try:
        return qa.observe(GAME, path.name, data, emitted=emitted)
    except qa.QAError as exc:
        raise qa.QAError(f'{path}: QA {exc}; {_ADVICE}') from exc


def check_seed(report, units, partial):
    check_roster(report, units, partial=partial)
    for path, (_, pin) in units.items():
        check_raw(path, checked_read(path, pin))


def replacement(scratch, names, destination):
    """One existing physical TU is already a single emitter batch."""
    require(names == ['replacement_0000.c'], destination, 'unexpected replacement chunks')
    paths = [scratch / name for name in names]
    distinct_sources(paths)
    return b'\n'.join(path.read_bytes() for path in paths)


def adapt_unit(spec, path, addresses, data, adapter):
    check_raw(path, data, emitted=True)
    require(owners(data) == addresses, path, 'replacement changed generated owners')
    # Preserve the old read_text / write_text newline policy explicitly.
    text = data.decode('utf-8').replace('\r\n', '\n')
    adapted = adapter(spec, 0, text).replace('\n', os.linesep).encode('utf-8')
    require(owners(adapted) == addresses, path, 'adapter changed generated owners')
    check_raw(path, adapted)
    return adapted


def install(units, changes):
    for path, data in changes.items():
        checked_read(path, units[path][1])
        path.write_bytes(data)
        require(path.read_bytes() == data, path, 'lift write differs from validated output')


def full_lift(directory, report, spec, adapter):
    units = inventory(directory, report)
    check_roster(report, units)
    changes = {}
    for path, (addresses, pin) in units.items():
        raw = checked_read(path, pin)
        adapted = adapt_unit(spec, path, addresses, raw, adapter)
        if adapted != raw:
            changes[path] = adapted
    require(inventory(directory, report) == units, directory, 'inputs changed during full lift')
    install(units, changes)


def prepare(path, original, prepared, facts):
    """After math, x87, copy, debug and pad transforms. Fold once at the original seam."""
    if prepared != original:
        check_peers(path, prepared)
    if path.name == 'setjmp_continuations.c':
        # No settings sites in auxiliary sources and no authority to issue credit.
        for data in (original, prepared):
            require(not (qa._LITERAL.search(data) or b'ss_port_' in data
                         or b'_progress(' in data or b'\\\n' in data or b'\\\r\n' in data),
                    path, 'unexpected continuation reference')
        if facts:
            import guest_address
            prepared = guest_address.fold(prepared, facts[GAME])
        return prepared, None
    if prepared != original or path.name in _GUARDS.values():
        check_raw(path, original)
    try:
        return qa.project_stage(GAME, path.name, prepared, fold=bool(facts),
                                facts=facts[GAME] if facts else None)
    except qa.QAError as exc:
        raise qa.QAError(f'{path}: QA {exc}; {_ADVICE}') from exc


# build_android.native_kernels puts a host function before an owner: the lifted body stays, as <name>_lifted.
_KERNEL = re.compile(rb'^static void sub_([0-9A-F]{8})_lifted\(void\);\n'
                     rb'void sub_\1\(void\) \{ \w+\(sub_\1_lifted\); \}\n'
                     rb'static void sub_\1_lifted\(void\) \{[ \t]*\r?$', re.M)


def _protected(data, plan):
    """Complete live QA owner groups, wrappers and declarations, in source order. The head of a body behind a native
    kernel counts as the plain one; everything after it is compared as it is."""
    where = plan.raw.destination
    code, _, _ = qa._mask(data, where)
    progress = set(plan.raw.progress)
    wanted = {r.site.owner for r in plan.raw.reads} | progress
    groups = []
    for head in sorted([*qa._HEAD.finditer(code), *_KERNEL.finditer(code)], key=lambda m: m.start()):
        owner = head[1].decode()
        if owner not in wanted:
            continue
        start, prefix = head.start(), b''
        end = code.find(b'\n}', head.end())
        require(end >= 0 and code.count(b'{', 0, start) == code.count(b'}', 0, start),
                where, 'missing or nested output owner')
        if owner in progress:
            prefix = f'static void sub_{owner}_progress(void);\n'.encode()
            start -= len(prefix)
            require(code[start:head.start()] == prefix, where, 'progress declaration')
            body = f'\nstatic void sub_{owner}_progress(void) {{'.encode()
            require(code.startswith(body, end + 2), where, 'progress body')
            end = code.find(b'\n}', end + 2)
            require(end >= 0, where, 'truncated progress body')
        body = code.rindex(b'{', head.start(), head.end())
        groups.append((owner, prefix + f'void sub_{owner}(void) '.encode() + data[body:end + 2]))
    require([o for o, _ in groups] == sorted(wanted), where, 'output owner roster')
    return groups


def verify(path, plan, actual, matches, *, final=False):
    """Run on immediate and final parents. Only issue credit after both pass."""
    import port_settings_hooks as hooks
    name = path.name
    check_peers(path, actual, guarded=True)
    for pc, destination in _GUARDS.items():
        require(matches.get('guard:' + pc, 0) == int(name == destination),
                path, 'guard placement ' + pc)
    heading = name == _HEADING
    if name == _GUARDS['0047D39B']:
        site = hooks._d39b_site(actual.decode())
        require(isinstance(site, tuple) and site[1], path, 'lost guard 0047D39B')
    require(matches.get('text:0047CDAC', 0) == int(heading)
            and (not heading or hooks._heading_site(actual.decode()) == 'prior'),
            path, 'heading placement')
    require(all(key in {'guard:' + pc for pc in _GUARDS} | {'text:0047CDAC'}
                and type(n) is int for key, n in matches.items()), path, 'invalid settings evidence')
    reads = plan.raw.reads if plan else ()
    progress = plan.raw.progress if plan else ()
    if plan:
        require(plan.raw.destination == plan.before.destination == name
                and plan.raw.progress == plan.before.progress
                and tuple(r.site for r in reads) == tuple(r.site for r in plan.before.reads),
                path, 'mismatched projection parent')
    if reads:
        require(len(reads) == len(plan.call_spans)
                and all(plan.output[slice(*span)] == f'ss_port_qa_value({read.site.key})'.encode()
                        for read, span in zip(reads, plan.call_spans)),
                path, 'projection use or role mismatch')
        require(_protected(actual, plan) == _protected(plan.output, plan),
                path, 'owner or wrapper changed after projection')
    if reads or heading or b'ss_port_' in actual or b'_progress' in actual:
        code = qa._mask(actual, name)[0]
        require(not qa._LITERAL.search(code), path, 'unexpected residual operand')
        decl = b'extern uint32_t ss_port_qa_value(int);'
        number = int(bool(reads) or heading)
        require(code.count(decl) == number and code.count(b'ss_port_qa_value') == len(reads) + int(heading) + number,
                path, 'helper inventory or declaration')
        keys = re.findall(rb'\bss_port_qa_value\((\d+)\)', code)
        require(keys == [str(r.site.key).encode() for r in reads] + ([b'6'] if heading else []),
                path, 'key or role mismatch')
        for action in (b'begin', b'end'):
            fn = b'ss_port_progress_' + action
            require(code.count(fn) == len(progress) + int(bool(progress))
                    and code.count(b'extern void ' + fn + b'(void);') == int(bool(progress)),
                    path, 'progress inventory')
    if final:
        counts = Counter('qa:00' + r.site.address for r in reads)
        counts.update('progress:' + owner for owner in progress)
        matches.update(counts)


def verify_child(path, plan, data, lean):
    """The two reads and four wrapped builders of split 0208 belong to full."""
    if not plan or not plan.raw.reads:
        return
    require(path.name == 'functions_0208.c', path, 'unexpected split settings unit')
    if lean:
        require(not re.search(rb'ss_port_qa_value\(\d|ss_port_progress_begin\(\);', data),
                path, 'settings in lean child')
    else:
        require(_protected(data, plan) == _protected(plan.output, plan),
                path, 'missing full child settings')
