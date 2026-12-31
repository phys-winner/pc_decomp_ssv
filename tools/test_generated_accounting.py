"""Offline caller regressions. Run with python -I -B -S tools/test_generated_accounting.py."""
import argparse
import ast
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
import library_receipt
import settings_pipeline


def statements(nodes, scope):
    exec(compile(ast.Module(nodes, type_ignores=[]), '<caller>', 'exec'), scope)


def main_body(tree):
    return next(node.body for node in tree.body if getattr(node, 'name', '') == 'main')


def selected(nodes, start, stop):
    lines = [ast.unparse(node).splitlines()[0] for node in nodes]
    a = next(i for i, line in enumerate(lines) if line.startswith(start))
    b = next(i for i, line in enumerate(lines) if i > a and line.startswith(stop))
    return nodes[a:b]


BUILD = ast.parse((TOOLS / 'build_android.py').read_bytes())
MAIN = main_body(BUILD)
LIFT = ast.parse((TOOLS / 'lift_splitsecond.py').read_bytes())
INCREMENTAL = next(n.body for n in ast.walk(LIFT) if isinstance(n, ast.If)
                   and ast.unparse(n.test) == 'args.function')


def body(address, code='return;'):
    return f'void sub_{address:08X}(void) {{\n    {code}\n}}\n'.encode()


HEADER = b'#include "functions.h"\n'
RAW = HEADER + body(1, 'a = MEM8(0xD62E30);') + body(2, 'fp_push(a);')
KEY = 'qa:00D62E30'


class Caller(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        gen = root / 'generated'
        self.folder = gen / 'splitsecond'
        self.folder.mkdir(parents=True)
        self.a = self.folder / 'functions_0000.c'
        self.b = self.folder / 'functions_0001.c'
        self.extra = self.folder / 'functions_0002.c'
        self.a.write_bytes(HEADER + body(0))
        self.b.write_bytes(RAW)
        self.extra.write_bytes(HEADER + body(1) + body(3))
        self.report = dict(sources=[self.a.name, self.b.name], status='GENERATED',
                           dispatch_entries=['0x0', '0x1', '0x2'], functions=3, module='test',
                           image_sha256=hashlib.sha256(b'fixture').hexdigest(), original_sha256='fixture')
        self.save()
        (root / 'config').mkdir()
        spec = dict(name='splitsecond', file='test', sha256='fixture')
        (root / 'config/modules.json').write_text(json.dumps(dict(modules=[spec])))
        (root / 'config/call_flags.json').write_text('{}')
        (gen / 'modules.inc').write_text('{"test", "test"},\n')
        (gen / 'dispatch.c').write_bytes(b'')
        (gen / 'input').mkdir()
        (gen / 'input/test').write_bytes(b'fixture')
        args = SimpleNamespace(host_only=False, no_separate_storage=False, fmod_o3=False,
                               cpu_tune='cortex-a73', no_x87_lean=False, no_x87_split=False,
                               rebuild=False, shared=False, native_math=False, no_fast_rep_movs=True,
                               keep_dead_debug_prints=True, pgo_allow_stale=False, scratch_dir=None, input_image=None)
        self.calls = []
        self.compiled = []
        self.scope = s = dict(ROOT=root, generated=gen, directory=self.folder, spec=spec, args=args,
                              hashlib=hashlib, os=os, re=re, json=json, threading=threading, Path=Path,
                              common=[], game_flags=[], base_digest=b'test', lifted_inputs=lambda *_: b'key',
                              out=root/'out/test.so', CLANG='unused', whole_program_lock=threading.Lock(),
                              subprocess=SimpleNamespace(run=self.record), included_files=lambda *_: [],
                              native_kernels=lambda text, native: text, release_stores=lambda text, native: text, check_native_applied=lambda _: None,
                              whole_program=lambda: SimpleNamespace(x87_texts={}, call_facts={}),
                              image_hash=self.report['image_sha256'])
        statements([n for n in BUILD.body if (
            isinstance(n, ast.FunctionDef) and n.name in {
                'x87_reads_state', 'x87_part', 'verify_x87_part', 'generated_flags', 'sha', 'generated_sources'}
            or isinstance(n, ast.Assign) and ast.unparse(n.targets[0]).startswith(('X87_', 'GAME_BODY_RE'))
            or isinstance(n, ast.ImportFrom) and n.module in ('generated_roster', 'settings_accounting')
        )], s)
        # No driver import or dispatch. Stub out every unrelated transform and the compiler.
        # A two-file, three-owner accounting model cannot supply the game
        # inventory. Stub only the semantic checks beside the existing hook
        # double. Keep real inventory, replacement, install and collector.
        for method in ('check_roster', 'check_raw', 'check_peers', 'verify', 'prepare'):
            mock = patch.object(settings_pipeline, method)
            double = mock.start()
            if method == 'prepare':
                double.side_effect = lambda path, original, data, facts: (data, None)
            self.addCleanup(mock.stop)
        stubs = dict(fmod_dsp_scalar=SimpleNamespace(check_generated=lambda _: None),
                     port_settings_hooks=SimpleNamespace(settings_hooks=self.settings, check_matches=self.check),
                     lift_splitsecond=SimpleNamespace(hook_pad_labels=lambda _, text: text),
                     fps_hooks=SimpleNamespace(fps_hooks=lambda text: text),
                     online_hooks=SimpleNamespace(online_hooks=lambda text, _: text))
        modules = patch.dict(sys.modules, stubs)
        modules.start()
        self.addCleanup(modules.stop)

    def save(self):
        (self.folder / 'report.json').write_text(json.dumps(self.report))

    def settings(self, text, matches, *, defer_qa=True):
        self.calls.append(text)
        matches[KEY] = text.count(b'MEM8(0xD62E30)')
        return text.replace(b'MEM8(0xD62E30)', b'ss_port_qa_value(6)')

    def check(self, counts):
        self.counts = counts

    def record(self, argv, **kwargs):
        self.compiled.append(Path(argv[-3]).read_bytes())
        Path(argv[-1]).write_bytes(b'object')
        Path(argv[-5]).write_text('')
        return SimpleNamespace(returncode=0, stderr='')

    def sources(self):
        return self.scope['generated_sources'](self.folder.parent)

    def plan(self, split=True):
        s = self.scope
        s['lifted'], s['pinned'] = self.sources()
        s['args'].no_x87_split = not split
        statements(selected(MAIN, 'lifted_key =', 'for name in HOST_SOURCES'), s)
        workers = selected(MAIN, 'native_applied =', 'monitor =')
        statements([n for n in workers if not isinstance(n, ast.For)], s)
        return [task for task in s['tasks'] if task[0].parent == self.folder]

    def run_jobs(self, jobs):
        s = self.scope
        completion = next(
            n for n in ast.walk(BUILD) if isinstance(n, ast.Try) and 'future.result()' in ast.unparse(n.body[0]))
        for job in jobs:
            s['future'] = SimpleNamespace(result=lambda: s['compile_one'](job))
            s['task'] = job
            statements(completion.body, s)
        statements([next(n for n in MAIN if isinstance(n, ast.If)
                         and ast.unparse(n.body[0]).startswith('check_native_applied('))], s)
        return self.counts

    def touched(self, address):
        self.scope['args'].function = [address]
        statements(selected(INCREMENTAL, 'import re', 'for source, addresses in touched'), self.scope)
        return [p for p, _ in self.scope['touched']]

    def test_split_once(self):
        jobs = self.plan()
        self.assertEqual(len(jobs), 3)
        counts = self.run_jobs(jobs[::-1])
        self.assertEqual(len(self.compiled), 3)
        self.assertEqual(sum(t.count(b'ss_port_qa_value(6)') for t in self.compiled), 1)
        self.assertEqual(counts[KEY], 1)

    def test_unsplit(self):
        jobs = self.plan(False)
        self.assertEqual(len(jobs), 2)
        self.assertEqual(self.run_jobs(jobs)[KEY], 1)

    def test_quick_replay(self):
        jobs = self.plan()
        self.run_jobs(jobs)
        s = self.scope
        for source, flags in jobs:
            relative = source.relative_to(s['ROOT'])
            suffix = '_lean' if source.name in s['X87_SPLIT_TUS'] and '-DRECOMP_X87_LEAN' in flags else ''
            stamp = s['out'].parent / 'obj' / relative.with_name(source.stem + suffix + '.json')
            key = hashlib.sha256(b'key' + (relative.as_posix() + suffix + json.dumps(flags)).encode()).hexdigest()
            saved = json.loads(stamp.read_bytes())
            stamp.write_text(json.dumps({**saved, 'quick': key, 'matches': {KEY: 77}}))
        self.calls.clear()
        self.assertEqual(self.run_jobs(self.plan())[KEY], 1)
        self.assertIn(RAW, self.calls)
        self.assertEqual(len(self.compiled), 3)

    def test_mixed(self):
        a, b, lean = self.plan()
        def mutate():
            yield a
            yield lean
            self.b.write_bytes(RAW + b'\n')
            yield b
        with self.assertRaises(ValueError):
            self.run_jobs(mutate())

    def test_map_conflict(self):
        jobs = self.plan()
        def change(text, matches, *, defer_qa):
            result = self.settings(text, matches)
            if len(self.calls) == 3:
                matches['invalid:site'] = 1
            return result
        sys.modules['port_settings_hooks'].settings_hooks = change
        with self.assertRaises(ValueError):
            self.run_jobs(jobs)

    def test_swapped_output(self):
        jobs = self.plan()
        part = self.scope['x87_part']
        self.scope['x87_part'] = lambda text, lean: part(text, not lean)
        with self.assertRaises(ValueError):
            self.run_jobs(jobs)

    def test_rewrite_error(self):
        jobs = self.plan()
        def fail(text, matches, *, defer_qa):
            raise RuntimeError('invalid owner')
        sys.modules['port_settings_hooks'].settings_hooks = fail
        with self.assertRaisesRegex(RuntimeError, 'invalid owner'):
            self.run_jobs(jobs)

    def test_absent_lean(self):
        with self.assertRaises(ValueError):
            self.run_jobs(self.plan()[:-1])

    def test_duplicate_full(self):
        a, b, lean = self.plan()
        with self.assertRaises(ValueError):
            self.run_jobs([a, b, b])

    def test_wrong_parent(self):
        a, b, lean = self.plan()
        with self.assertRaises(ValueError):
            self.run_jobs([a, b, (self.extra, lean[1])])

    def test_duplicate_report(self):
        self.report['sources'][1] = self.a.name
        self.save()
        with self.assertRaises(ValueError):
            self.sources()

    def test_hardlink(self):
        self.b.unlink()
        self.b.hardlink_to(self.a)
        with self.assertRaises(ValueError):
            self.sources()

    def test_alias(self):
        self.report['sources'][1] = './' + self.b.name
        self.save()
        with self.assertRaises(ValueError):
            self.sources()

    def test_missing_owner(self):
        self.b.write_bytes(HEADER + body(1))
        with self.assertRaises(ValueError):
            self.sources()

    def test_incremental(self):
        self.assertEqual(self.touched(1), [self.b])

    def test_extra_only(self):
        with self.assertRaises(ValueError):
            self.touched(3)

    def test_receipt(self):
        root = self.scope['ROOT']
        before = library_receipt.source_digest(root)
        self.extra.write_bytes(b'changed')
        self.assertEqual(library_receipt.source_digest(root), before)
        self.b.write_bytes(RAW + b'\n')
        self.assertNotEqual(library_receipt.source_digest(root), before)

    def test_receipt_binds_report(self):
        root = self.scope['ROOT']
        before = library_receipt.source_digest(root)
        self.report['dispatch_entries'][-1] = '0x3'
        self.save()
        self.assertNotEqual(library_receipt.source_digest(root), before)

    def preflight(self, mode):
        s = self.scope
        s.update(argparse=argparse, CLANG=s['ROOT'] / 'config/modules.json', STOCK_EXCLUDED_MODULES=())
        with patch.object(sys, 'argv', ['build_android.py', mode, '--generated', str(self.folder.parent)]):
            statements(selected(MAIN, 'parser =', 'profile ='), s)

    def finish(self):
        # Keep the host-only return and final stability check. Skip all build and link work.
        s = self.scope
        s.update(monitor=SimpleNamespace(stop=lambda: None), objects=[], cached=0, print=lambda *_: None)
        func = ast.parse('def finish(): return True').body[0]
        func.body[:0] = (selected(MAIN, 'if args.host_only and', 'if not args.host_only:')
                         + selected(MAIN, 'if source_digest(', 'receipt_path.write_text('))
        statements([func], s)
        return s['finish']()

    def test_sparse_host_only(self):
        self.b.unlink()
        self.preflight('--host-only')
        self.assertEqual(self.scope['lifted'], [])
        self.assertTrue(self.scope['args'].no_pgo)
        self.assertIsNone(self.finish())

    def test_sparse_link_test(self):
        self.b.unlink()
        header = self.folder / 'functions.h'
        header.write_bytes(b'/* original */')
        self.preflight('--link-test')
        self.assertEqual(self.scope['lifted'], [])
        self.assertTrue(self.scope['args'].host_only)
        self.assertTrue(self.finish())
        header.write_bytes(b'/* changed */')
        with self.assertRaisesRegex(ValueError, 'Lifted/host sources changed'):
            self.finish()

    def test_sparse_game_preflight(self):
        self.b.unlink()
        with self.assertRaisesRegex(ValueError, 'Missing generated source.*functions_0001'):
            self.preflight('--shared')

    def test_sparse_game_final_and_package(self):
        self.preflight('--shared')
        self.assertEqual(self.scope['lifted'], [self.folder.parent / 'dispatch.c', self.a, self.b])
        self.assertTrue(self.finish())
        root = self.scope['ROOT']
        lib = root / 'fixture.so'
        lib.write_bytes(b'fixture')
        info = dict(sha256=hashlib.sha256(lib.read_bytes()).hexdigest(), image_audit=False,
                    source_sha256=self.scope['receipt_sources'],
                    compiled_sha256=library_receipt.compiled_digest(root / 'patched'))
        lib.with_suffix('.json').write_text(json.dumps(info))
        library_receipt.validate(lib, root=root)
        self.b.unlink()
        with self.assertRaisesRegex(ValueError, 'Missing generated source.*functions_0001'):
            self.finish()
        with self.assertRaisesRegex(ValueError, 'Missing generated source.*functions_0001'):
            library_receipt.validate(lib, root=root)

    def test_sparse_scratch(self):
        self.a.unlink()
        self.scope['args'].scratch_dir = self.folder.parent
        self.assertEqual(self.touched(2), [self.b])
        self.scope['args'].scratch_dir = None
        with self.assertRaisesRegex(ValueError, 'Missing generated source'):
            self.touched(2)

    def replace_units(self, adapter):
        """Only temporary synthetic sources. Stub discovery and emission at the lift seam."""
        def collect(_, entries, **kwargs):
            return None, None, None, {e['address']: None for e in entries}, []

        def emit(scratch, imports, decoder, functions, **kwargs):
            scratch.mkdir(parents=True, exist_ok=True)
            path = scratch / 'replacement_0000.c'
            path.write_bytes(HEADER + b''.join(body(a) for a in functions))
            return {'sources': [path.name]}

        s = self.scope
        s['args'].function = [0, 1]
        s['args'].scratch_dir = s['generated']
        s.update(output_root=s['generated'], binary=None, options={}, collect_functions=collect,
                 emit_functions=emit, x87_seen=set(), x87_requested=None, apply_host_adapter=adapter)
        statements(selected(INCREMENTAL, 'import re', 'print('), s)

    def test_replacement(self):
        extra = self.extra.read_bytes()
        self.replace_units(lambda spec, pc, text: text + '\n')
        self.assertEqual(self.b.read_text(), (HEADER + body(1) + body(2)).decode() + '\n')
        self.assertEqual(self.extra.read_bytes(), extra)

    def test_failed_sibling_leaves_both_intact(self):
        old = self.a.read_bytes(), self.b.read_bytes()
        with self.assertRaisesRegex(ValueError, 'adapter changed'):
            self.replace_units(lambda spec, pc, text: text.replace('sub_00000002', 'sub_00000003') + '\n')
        self.assertEqual(old, (self.a.read_bytes(), self.b.read_bytes()))

    def test_changed_seed_before_replacement(self):
        old = self.b.read_bytes()
        def change(spec, pc, text):
            self.a.write_bytes(HEADER + body(0) + b'\n')
            return text
        with self.assertRaisesRegex(ValueError, 'inputs changed'):
            self.replace_units(change)
        self.assertEqual(old, self.b.read_bytes())

    def test_continuation_and_full_model(self):
        path = self.folder / 'setjmp_continuations.c'
        path.write_bytes(b'extern int test;\n')
        self.scope['args'].no_x87_lean = True
        jobs = self.plan()
        self.assertEqual([p for p, _ in jobs], [path, self.a, self.b])
        self.assertEqual(self.run_jobs(jobs)[KEY], 1)

    def test_ambiguous_owner(self):
        self.b.write_bytes(HEADER + body(0) + body(2))
        with self.assertRaisesRegex(ValueError, 'owners differ'):
            self.touched(0)

    def test_swapped_owners(self):
        self.a.write_bytes(RAW)
        self.b.write_bytes(HEADER + body(0))
        with self.assertRaisesRegex(ValueError, 'owners differ'):
            self.plan()

    def test_swapped_roster(self):
        self.report['sources'].reverse()
        self.save()
        with self.assertRaisesRegex(ValueError, 'source list'):
            self.plan()

    def test_selected_prechecks(self):
        self.plan()
        scope = self.scope
        sources = scope['FunctionSources'](p for p in scope['lifted'] if p.parent == self.folder)
        self.assertEqual(list(sources.glob('functions_*.c')), [self.a, self.b])

    def test_absent_parent(self):
        jobs = self.plan()
        with self.assertRaisesRegex(ValueError, 'Missing settings jobs'):
            self.run_jobs(jobs[1:])

    def test_bad_expansion(self):
        a, b, lean = self.plan()
        for jobs in ([a, b], [a, lean, lean], [a, b, b, lean], [a, b, (self.extra, lean[1])]):
            with self.assertRaisesRegex(ValueError, 'roster'):
                self.scope['settings_plan'].validate(jobs)

    def test_swapped_result(self):
        a, b, lean = self.plan()
        s = self.scope
        obj, _, result = s['compile_one'](lean)
        with self.assertRaisesRegex(ValueError, 'swapped settings result'):
            s['settings_plan'].accept(b, obj, result)

    def test_bad_destination(self):
        a, b, lean = self.plan()
        s = self.scope
        obj, _, result = s['compile_one'](b)
        with self.assertRaisesRegex(ValueError, 'destination'):
            s['settings_plan'].accept(b, self.a, result)

    def test_mutated_output(self):
        jobs = self.plan()
        def mutate():
            yield from jobs
            path = self.scope['out'].parent / 'patched/splitsecond' / self.b.name
            path.write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'compile input changed'):
            self.run_jobs(mutate())

    def test_different_parent_same_counters(self):
        jobs = self.plan()
        def change(text, matches, *, defer_qa):
            result = self.settings(text, matches)
            return result + b'\n' if len(self.calls) == 3 else result
        sys.modules['port_settings_hooks'].settings_hooks = change
        with self.assertRaisesRegex(ValueError, 'Conflicting settings parents'):
            self.run_jobs(jobs)

    def test_warm_and_cold(self):
        self.run_jobs(self.plan())
        stamp = self.scope['out'].parent / 'obj/generated/splitsecond/functions_0001_lean.json'
        stamp.write_text('{}')
        self.calls.clear()
        self.assertEqual(self.run_jobs(self.plan()[::-1])[KEY], 1)
        self.assertEqual(len(self.compiled), 4)
        self.assertEqual(len(self.calls), 3)

    def test_failed_child(self):
        jobs = self.plan()
        def fail(argv, **kwargs):
            if argv[-1].endswith('_lean.o'):
                return SimpleNamespace(returncode=1, stderr='simulated error', stdout='')
            return self.record(argv)
        self.scope['subprocess'].run = fail
        with self.assertRaisesRegex(RuntimeError, 'simulated error'):
            self.run_jobs(jobs)
        with self.assertRaisesRegex(ValueError, 'Missing settings jobs'):
            self.scope['settings_plan'].counts()

    def test_poison_propagates(self):
        jobs = self.plan()
        def invalid(text, matches, *, defer_qa):
            matches.update({'invalid:site': 1, 'guard:missing': 0})
            return self.settings(text, matches)
        sys.modules['port_settings_hooks'].settings_hooks = invalid
        counts = self.run_jobs(jobs)
        self.assertEqual(counts['invalid:site'], 2)
        self.assertIn('guard:missing', counts)
        self.assertEqual(counts['guard:missing'], 0)

    def test_wrapper_group(self):
        self.plan()
        part = self.scope['x87_part']
        verify = self.scope['verify_x87_part']
        wrapper = (b'void sub_00000002(void) {\n    sub_00000002_progress();\n}\n'
                   b'static void sub_00000002_progress(void) {\n    fp_push(a);\n}\n')
        for newline in (b'\n', b'\r\n'):
            text = (HEADER + body(1) + wrapper).replace(b'\n', newline)
            for lean in (True, False):
                child = part(text, lean)
                verify(text, child, lean)
                self.assertEqual(wrapper.replace(b'\n', newline) in child, lean)
                with self.assertRaisesRegex(ValueError, 'partition'):
                    verify(text, child + body(1), lean)
        broken = (HEADER + wrapper.replace(b'();\n}', b'(); }')).replace(
            b'static void sub_00000002', b'static void sub_00000003')
        with self.assertRaisesRegex(ValueError, 'wrapper'):
            verify(broken, part(broken, True), True)


if __name__ == '__main__':
    unittest.main()
