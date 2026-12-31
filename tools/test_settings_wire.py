"""Offline caller checks. python -I -B -S tools/test_settings_wire.py [source-root]

Reads only generated C, source and configuration. No driver import or dispatch.
"""
import ast
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parent
ROOT = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else TOOLS.parent
sys.path[:0] = [str(TOOLS), str(ROOT / 'tools')]
import guest_address
import menu_dispatch
import port_settings_hooks as hooks
import settings_qa_contract as qa
import generated_roster as roster
from havok_native_adapter import adapt as adapt_havok_native
from native_lib_adapter import adapt as adapt_native_lib
from livery_adapter import adapt as adapt_livery
from test_generated_accounting import BUILD, LIFT, MAIN, INCREMENTAL, selected, statements

GAME = ROOT / 'generated/splitsecond'
UNITS = (19, 25, 26, 27, 28, 29, 35, 55, 207, 208, 209, 213, 243, 263)
SPEC = dict(name='splitsecond', file='SplitSecond.port.exe')
PEERS = ((26, '0047AE82', 'ebp', '0047AE93'), (243, '0080E3AA', 'esi', '0080E3B8'))
COMPILE = next(n.body for n in MAIN if getattr(n, 'name', '') == 'compile_one')


def source(u):
    return GAME / f'functions_{u:04d}.c'


def lf(data):
    return data.replace(b'\r\n', b'\n')


def emit_sample(u, data):
    # Model the emitter side of the known AI adapter only. No lost QA operands.
    if u == 55:
        data = b''.join(line for line in data.splitlines(True) if not re.search(
            rb'\b(?:fps_car|port_fps_(?:skip_ai|ai_result|ai_reset))\b', line))
    return data


def lift(data):
    return apply_host_adapter(SPEC, 0, lf(data).decode()).encode()


def setup_callers():
    statements([n for n in LIFT.body if (
        isinstance(n, ast.FunctionDef) and (n.name.startswith('hook_') or n.name == 'apply_host_adapter')
        or isinstance(n, ast.Assign) and ast.unparse(n.targets[0]) == 'HOST_HOOKS'
    )], globals())
    statements([n for n in BUILD.body if (
        isinstance(n, ast.FunctionDef) and n.name in {
            'fast_rep_movs', 'skip_dead_debug_prints', 'release_stores', 'native_kernels', 'x87_reads_state',
            'x87_part', 'verify_x87_part'}
        or isinstance(n, ast.Assign) and ast.unparse(n.targets[0]).startswith(
            ('X87_', 'GAME_BODY_RE', 'NATIVE_', 'REP_MOVS', 'DEAD_DEBUG_PRINTS', 'RELEASE_STORES'))
        or isinstance(n, ast.ImportFrom) and n.module == 'generated_roster'
    )], globals())


def consume(u, data, facts=False, lean=None, native=None, pad=None):
    """Run actual compile_one rewrite statements, stopping before any file output."""
    args = SimpleNamespace(shared=False, native_math=False, no_fast_rep_movs=False,
                           keep_dead_debug_prints=False)
    program = SimpleNamespace(x87_texts={}, call_facts={} if facts is False else {'splitsecond': facts})
    values = dict(globals(), source=source(u), generated=GAME.parent, text=data,
                  original_text=data, args=args, program=program, game=True, matches={},
                  stale_profile=False, native=set(), native_applied=set(), split=lean is not None,
                  lean_part=lean, native_kernels=native or native_kernels)
    rewrite = next(n for n in COMPILE if isinstance(n, ast.If) and ast.unparse(n.test) == 'rewritten')
    with patch.dict(sys.modules, lift_splitsecond=SimpleNamespace(hook_pad_labels=pad or hook_pad_labels)):
        statements(selected(rewrite.body, 'original_text =', 'if transformed != original_text'), values)
    return values['transformed'], Counter(values['matches'])


class Wire(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not source(29).exists():
            raise unittest.SkipTest('requires generated C fixtures')
        setup_callers()
        cls.raw = {u: lf(source(u).read_bytes()) for u in UNITS}
        cls.report = json.loads((GAME / 'report.json').read_bytes())
        cfg = json.loads((ROOT / 'config/call_flags.json').read_bytes())['splitsecond']
        entries = {int(a, 0) for a in cls.report['dispatch_entries']}
        cls.facts = dict(all=entries, bodies=entries, jumps={}, never=range(0x1181000, 0x1e18000),
                         **{key: set(cfg[key]) for key in ('in', 'out')})
        cls.total = sum((consume(u, data)[1] for u, data in cls.raw.items()), Counter())

    def test_lift_defers_reads(self):
        for u, data in self.raw.items():
            adapted = lift(emit_sample(u, data))
            self.assertNotIn(b'ss_port_qa_value', adapted)
            self.assertNotIn(b'ss_port_progress_', adapted)
            qa.observe('splitsecond', source(u).name, adapted)

    def test_mixed_and_planted(self):
        prior = qa.project('splitsecond', source(29).name, self.raw[29]).output
        for u, data in [(29, prior), (19, self.raw[19] + b'ss_port_qa_value(6);\n')]:
            with self.assertRaisesRegex(ValueError, 'regenerate'):
                consume(u, data)

    def test_alias_and_marker(self):
        for u, old, new in [(25, b'D62B80', b'D62E30'), (208, b'D62E30', b'D62B80'),
                            (29, b'0x0048680D:', b'0x0077B09F:')]:
            with self.assertRaisesRegex(ValueError, 'review|regenerate'):
                consume(u, self.raw[u].replace(old, new))

    def test_zero_roles(self):
        for pc in (b'0077ABEA', b'0077B09F'):
            data = self.raw[209]
            at = data.index(b'\n', data.index(b'/* 0x' + pc + b':')) + 1
            out, hits = consume(209, data[:at] + b'\n/* prose */\n' + data[at:], self.facts)
            self.assertEqual(out.count(b'ss_port_qa_value(0)'), 2)
            self.assertEqual(hits['qa:00D62EE4'], 2)

    def test_actual_output(self):
        def damage(text, applied):
            return text.replace(b'ss_port_qa_value(0)', b'ss_port_qa_value(6)', 1)
        with self.assertRaisesRegex(ValueError, 'QA'):
            consume(209, self.raw[209], self.facts, native=damage)

    def test_observe_before_pad(self):
        bad = self.raw[25].replace(b'D62B80', b'D62E30')
        with self.assertRaisesRegex(ValueError, 'QA'):
            consume(25, bad, pad=lambda pc, text: self.raw[25].decode())

    def test_exact_gate(self):
        hooks.check_matches(self.total)
        self.assertEqual(len(self.total), 22)
        for key in self.total:
            for n in (0, self.total[key] + 1, True):
                with self.assertRaisesRegex(RuntimeError, key):
                    hooks.check_matches({**self.total, key: n})
        for key, n in [('qa:00D62EE4', 5), ('qa:00D62E30', 4), ('qa:unknown', 1)]:
            with self.assertRaises(RuntimeError):
                hooks.check_matches({**self.total, key: n})

    def test_clean_and_repeated_lift(self):
        for facts, nl in ((False, b'\n'), (None, b'\r\n'), (self.facts, b'\n')):
            counts = Counter()
            for u, data in self.raw.items():
                adapted = lift(emit_sample(u, data)).replace(b'\n', nl)
                out, hits = consume(u, adapted, facts, False if u == 208 else None)
                counts.update(hits)
                self.assertEqual(out.count(b'ss_port_qa_value(0)'), 2 if u == 209 else 0)
                if u == 19:
                    for call in (b'ss_ui_dispatch_begin(ui_screen);', b'ss_ui_dispatch_end();',
                                 b'ss_ui_dispatch_updated();'):
                        self.assertEqual(out.count(call), 3, call)
                if u == 208:
                    lean, other = consume(u, adapted, facts, True)
                    self.assertEqual(hits, other)
                    self.assertNotIn(b'ss_port_qa_value(6)', lean)
                    self.assertEqual(out.count(b'ss_port_qa_value(6)'), 2)
                    self.assertEqual(out.count(b'ss_port_progress_begin();'), 4)
                if u == 27:
                    self.assertIn(b'if (ss_port_qa_value(6)) eax = ', out)
                    self.assertEqual(out.count(b'0x0047D39B:'), 1)
            self.assertEqual(counts, self.total)
            hooks.check_matches(counts)

    def test_peer_recount(self):
        for u, pc, reg, skip in PEERS:
            for data in (self.raw[u], self.raw[u].replace(b'\n', b'\r\n')):
                for original in (data, hooks.settings_hooks(data, scopes=False)):
                    for prepared in (original, guest_address.fold(original), guest_address.fold(original, self.facts)):
                        out = hooks.settings_hooks(prepared)
                        hits = {}
                        self.assertEqual(hooks.settings_hooks(out, matches=hits), out)
                        self.assertEqual(hits['guard:' + pc], 1)
                        self.assertEqual(sum(v for k, v in hits.items() if k.startswith('qa:')), 0)

    def test_peer_poison(self):
        for u, pc, reg, skip in PEERS:
            data = self.raw[u].decode()
            prior = hooks.settings_hooks(data, scopes=False)
            key = 'invalid:' + pc
            for old, new in [(f'{reg} + 0x138) == 0', f'{reg} + 0x138) != 0'),
                             ('goto L_' + skip, 'goto L_00000000'),
                             ('0x' + pc + ':', '0x00000000:')]:
                bad = prior.replace(old, new)
                self.assertNotEqual(bad, prior)
                for sibling in (bad, prior + bad, bad + prior):
                    hits = {}
                    self.assertEqual(hooks.settings_hooks(sibling, matches=hits), sibling)
                    self.assertEqual(hits[key], 1)
                    with self.assertRaisesRegex(RuntimeError, pc):
                        hooks.check_matches({**self.total, key: 1})
                    with self.assertRaisesRegex(RuntimeError, pc):
                        hooks.settings_hooks(sibling, scopes=False)


if __name__ == '__main__':
    unittest.main()
