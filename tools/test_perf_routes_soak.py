"""Tests for the soak helpers in perf_routes.py (no game, no GPU)."""
import contextlib
import csv
import io
import os
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

try:
    from . import perf_routes
except ImportError:
    import perf_routes


class FakeClock:
    def __init__(self):
        self.now = 0.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class FakeProc:
    def __init__(self, poll=None):
        self._poll = poll or (lambda: None)

    def poll(self):
        return self._poll()


class FakeGame:
    def __init__(self, clock=None, teleports=None, commands=None, error_points=(), timeout_points=(),
                 teleport_raises=False, state_raises=False, statuses=None, status_message='',
                 teleport_error='Teleport in progress', state_extra=None):
        self.port = None
        self.conn = None
        self.target = None
        self.clock = clock
        self.teleports = teleports if teleports is not None else []
        self.commands = commands if commands is not None else []
        self.error_points = set(error_points)
        self.timeout_points = set(timeout_points)
        self.teleport_raises = teleport_raises
        self.state_raises = state_raises
        self.statuses = list(statuses) if statuses is not None else []
        self.status_message = status_message
        self.teleport_error = teleport_error
        self.state_extra = state_extra or {}

    def cmd(self, *words, ok=True, timeout=10):
        self.commands.append(words)
        if words[0] == 'teleport' and len(words) == 4:
            if self.teleport_raises:
                raise OSError('connection reset')
            self.target = tuple(float(w) for w in words[1:4])
            self.teleports.append(self.target)
            if self.target in self.error_points:
                return {'error': self.teleport_error}
            return {'state': 'verifying'}
        if words[0] == 'teleport' and words[1:] == ('status',):
            if not ok:
                return {'state': 'done', 'message': self.status_message}
            status = self.statuses.pop(0) if self.statuses else 'done'
            return {'state': status}
        if words[0] == 'press':
            return {}
        if words[0] == 'fly':
            return {}
        if words[0] == 'state':
            if self.state_raises:
                raise OSError('connection reset')
            return dict({'frame': 1, 'fps': 60.0}, **self.state_extra)
        if words[0] == 'memstats':
            return {'rss_mb': 1000.0, 'gpu_local_mb': 500.0, 'gpu_host_mb': 200.0, 'sys_used_mb': 4000.0}
        if words[0] == 'frames':
            return {'fps_avg': 60.0, 'frame_ms_p99': 17.0, 'frame_ms_max': 25.0, 'over_50_ms': 0}
        if words[0] == 'pos':
            return {'x': 1.0, 'y': 2.0, 'z': 3.0}
        raise AssertionError(f'unexpected command: {words!r}')

    def poll(self, words, done, seconds):
        if self.target in self.timeout_points:
            if self.clock is not None:
                self.clock.now += seconds
            return 'timeout'
        data = self.cmd(*words)
        return data.get('state', data.get('status'))

    def close(self):
        pass


class SoakTests(unittest.TestCase):
    def test_theil_sen(self):
        # (a straight line slope 2 with one outlier)
        xs = [0.0, 1.0, 2.0, 3.0, 4.0]
        ys = [0.0, 2.0, 100.0, 6.0, 8.0]
        self.assertEqual(perf_routes.theil_sen(xs, ys), 2.0)
        self.assertIsNone(perf_routes.theil_sen([1.0], [5.0]))
        self.assertIsNone(perf_routes.theil_sen([3.0, 3.0, 3.0], [1.0, 2.0, 3.0]))

    def test_points(self):
        self.assertEqual(perf_routes.soak_points(['1,2,3', '-1.5, 0.25,4']),
                         [(1.0, 2.0, 3.0), (-1.5, 0.25, 4.0)])
        with self.assertRaises(ValueError) as ctx:
            perf_routes.soak_points(['1,2'])
        self.assertEqual(str(ctx.exception), 'bad point: 1,2')
        with self.assertRaises(ValueError) as ctx:
            perf_routes.soak_points(['a,b,c'])
        self.assertEqual(str(ctx.exception), 'bad point: a,b,c')

    def make_row(self, t_s, rss_mb=1000.0, gpu_local_mb=500.0, alive=1, teleport=''):
        row = {k: 0 for k in perf_routes.SOAK_FIELDS}
        row.update(t_s=t_s, point=1, teleport=teleport, alive=alive, rss_mb=rss_mb, gpu_local_mb=gpu_local_mb)
        return row

    def test_verdict_flat(self):
        rows = [self.make_row(t) for t in range(0, 7201, 600)]
        v = perf_routes.soak_verdict(rows, 2.0, 600, 25.0)
        self.assertTrue(v['ok'])
        self.assertEqual(v['reasons'], [])
        self.assertEqual(v['teleport_failures'], 0)
        self.assertEqual(v['duration_h'], 2.0)
        self.assertEqual(v['rss_slope_mb_h'], 0.0)
        self.assertEqual(v['gpu_slope_mb_h'], 0.0)

    def test_verdict_rss_grows(self):
        rows = [self.make_row(t, rss_mb=1000.0 + 100.0 * t / 3600) for t in range(0, 7201, 600)]
        v = perf_routes.soak_verdict(rows, 2.0, 600, 25.0)
        self.assertFalse(v['ok'])
        self.assertEqual(v['reasons'], ['rss grows 100.0 MB/h (max 25.0)'])
        self.assertEqual(v['teleport_failures'], 0)
        self.assertAlmostEqual(v['rss_slope_mb_h'], 100.0)

    def test_verdict_warmup(self):
        # (the growth is before warmup_s; the slope window starts at t_s == 3600)
        rows = [self.make_row(0, rss_mb=500.0), self.make_row(1800, rss_mb=900.0),
                self.make_row(3600, rss_mb=1000.0), self.make_row(5400, rss_mb=1000.0),
                self.make_row(7200, rss_mb=1000.0)]
        v = perf_routes.soak_verdict(rows, 2.0, 3600, 25.0)
        self.assertTrue(v['ok'])
        self.assertEqual(v['reasons'], [])
        self.assertEqual(v['rss_slope_mb_h'], 0.0)
        self.assertEqual(v['teleport_failures'], 0)

    def test_verdict_reasons(self):
        rows = [self.make_row(0, teleport='failed'), self.make_row(1800, teleport='timeout'),
                self.make_row(3600, alive=0), self.make_row(3600, alive=2)]
        v = perf_routes.soak_verdict(rows, 2.0, 0, 25.0)
        self.assertFalse(v['ok'])
        self.assertEqual(v['reasons'], ['process died', 'game stopped answering', 'short: 1.00 h of 2.00 h'])
        self.assertEqual(v['teleport_failures'], 2)
        self.assertEqual(v['duration_h'], 1.0)
        self.assertTrue(v['died'])
        self.assertTrue(v['hung'])

    def read_rows(self, tmp):
        with open(os.path.join(tmp, 'soak.csv'), newline='', encoding='utf-8') as f:
            rows = list(csv.reader(f))
        self.assertEqual(rows[0], perf_routes.SOAK_FIELDS)
        return rows

    def read_verdict(self, tmp):
        verdict_path = os.path.join(tmp, 'soak_verdict.txt')
        self.assertTrue(os.path.exists(verdict_path))
        with open(verdict_path, encoding='utf-8') as f:
            return [line.strip() for line in f if line.strip()]

    def make_args(self, tmp, **overrides):
        values = {'out': tmp, 'place': 'start', 'size': ['1920x1080'], 'affinity': 0, 'env': [], 'port': 7790,
                  'boot': 5, 'points': ['1,2,3'], 'hours': 90 / 3600, 'dwell': 20, 'interval': 10,
                  'warmup_min': 0, 'max_slope': 25.0, 'hang': 5, 'arrival_presses': 40}
        values.update(overrides)
        return SimpleNamespace(**values)

    def run_soak(self, tmp, proc=None, game=None, clock=None, wait_world=None, connect=None,
                 launched=None, **arg_overrides):
        clock = clock or FakeClock()
        proc = proc or FakeProc()
        game = game or FakeGame(clock=clock)
        args = self.make_args(tmp, **arg_overrides)

        def fake_launch(args, run_dir, size, affinity, env):
            if launched is not None:
                launched.update(run_dir=run_dir, size=size, affinity=affinity, env=list(env))
            return proc, object()

        def make_game(port):
            game.port = port
            return game

        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(perf_routes, 'launch', fake_launch))
            stack.enter_context(patch.object(perf_routes, 'Game', make_game))
            stack.enter_context(patch.object(perf_routes, 'wait_world',
                                              wait_world or (lambda game, proc, seconds: None)))
            stop_game = stack.enter_context(patch.object(perf_routes, 'stop_game'))
            stack.enter_context(patch.object(perf_routes.time, 'sleep', clock.sleep))
            stack.enter_context(patch.object(perf_routes.time, 'monotonic', clock.monotonic))
            if connect is not None:
                stack.enter_context(patch.object(perf_routes.swctl, 'connect', connect))
            result = perf_routes.soak(args)
        return result, stop_game

    def run_soak_point(self, tmp, game, clock, **arg_overrides):
        args = {'points': ['1,2,3'], 'hours': 20 / 3600}
        args.update(arg_overrides)
        result, stop_game = self.run_soak(tmp, game=game, clock=clock, **args)
        self.assertEqual(result, 0)
        self.assertTrue(stop_game.called)
        rows = self.read_rows(tmp)
        return rows[0], rows[1], rows

    def test_soak_fake_game(self):
        clock = FakeClock()
        teleports = []
        commands = []
        game = FakeGame(clock=clock, teleports=teleports, commands=commands)
        launched = {}
        with tempfile.TemporaryDirectory() as tmp:
            result, stop_game = self.run_soak(tmp, game=game, clock=clock, launched=launched,
                                              points=['1,2,3', '4,5,6'])
            self.assertEqual(result, 0)
            self.assertEqual(teleports, [(1.0, 2.0, 3.0), (4.0, 5.0, 6.0), (1.0, 2.0, 3.0),
                                         (4.0, 5.0, 6.0), (1.0, 2.0, 3.0)])
            self.assertEqual(launched['run_dir'], os.path.join(tmp, 'soak'))
            self.assertIn('SAVAGEWIND_TEST_WARP=start', launched['env'])
            self.assertTrue(stop_game.called)
            rows = self.read_rows(tmp)
            self.assertGreater(len(rows), 1)
            self.assertEqual(rows[1][rows[0].index('teleport')], 'done')
            self.assertEqual(rows[2][rows[0].index('teleport')], '')
            lines = self.read_verdict(tmp)
            self.assertEqual([line.split(':', 1)[0] for line in lines],
                             ['duration_h', 'died', 'hung', 'rss_slope_mb_h', 'gpu_slope_mb_h',
                              'teleport_failures', 'teleport_recovered', 'ok', 'reasons'])
            self.assertIn('ok: True', lines)

    def test_soak_teleport_recovers(self):
        clock = FakeClock()
        teleports = []
        commands = []
        game = FakeGame(clock=clock, teleports=teleports, commands=commands,
                        statuses=['failed', 'failed', 'failed', 'done'],
                        status_message='Position verification failed')
        with tempfile.TemporaryDirectory() as tmp:
            header, first, _ = self.run_soak_point(tmp, game, clock)
            self.assertEqual(teleports, [(1.0, 2.0, 3.0)] * 4)
            self.assertEqual(sum(1 for c in commands if c[:2] == ('press', 'a')), 3)
            self.assertEqual(first[header.index('teleport')], 'failed')
            self.assertEqual(first[header.index('message')], 'Position verification failed')
            self.assertEqual(first[header.index('presses')], '3')
            self.assertEqual(first[header.index('retry')], 'done')
            lines = self.read_verdict(tmp)
            self.assertIn('teleport_recovered: 1', lines)

    def test_soak_teleport_not_recovered(self):
        clock = FakeClock()
        commands = []
        game = FakeGame(clock=clock, commands=commands, statuses=['failed', 'failed', 'failed'],
                        status_message='Position verification failed')
        with tempfile.TemporaryDirectory() as tmp:
            header, first, rows = self.run_soak_point(tmp, game, clock, hours=90 / 3600,
                                                      arrival_presses=2)
            self.assertEqual(sum(1 for c in commands if c[:2] == ('press', 'a')), 2)
            self.assertEqual(first[header.index('teleport')], 'failed')
            self.assertEqual(first[header.index('presses')], '2')
            self.assertEqual(first[header.index('retry')], 'failed')
            self.assertGreater(len(rows) - 1, 2)
            lines = self.read_verdict(tmp)
            self.assertIn('teleport_recovered: 0', lines)

    def test_soak_teleport_error_no_press(self):
        clock = FakeClock()
        commands = []
        game = FakeGame(clock=clock, commands=commands, error_points=[(1.0, 2.0, 3.0)],
                        teleport_error='Already at that position')
        with tempfile.TemporaryDirectory() as tmp:
            header, first, _ = self.run_soak_point(tmp, game, clock)
            self.assertEqual(first[header.index('teleport')], 'error')
            self.assertEqual(first[header.index('message')], 'Already at that position')
            self.assertEqual(first[header.index('presses')], '0')
            self.assertEqual(first[header.index('retry')], '')
            self.assertFalse(any(c[:2] == ('press', 'a') for c in commands))

    def test_soak_state_fields(self):
        cases = (({'clock': 12.5, 'game_menu': True}, '12.5', '1'),
                 ({}, '-1', '-1'))
        for extra, clock_value, menu_value in cases:
            with self.subTest(extra=extra), tempfile.TemporaryDirectory() as tmp:
                clock = FakeClock()
                game = FakeGame(clock=clock, state_extra=extra)
                header, first, _ = self.run_soak_point(tmp, game, clock)
                self.assertEqual(first[header.index('clock')], clock_value)
                self.assertEqual(first[header.index('game_menu')], menu_value)

    def test_soak_teleport_fails(self):
        clock = FakeClock()
        teleports = []
        error_point = (1.0, 2.0, 3.0)
        timeout_point = (4.0, 5.0, 6.0)
        game = FakeGame(clock=clock, teleports=teleports, error_points=[error_point],
                        timeout_points=[timeout_point])
        with tempfile.TemporaryDirectory() as tmp:
            result, stop_game = self.run_soak(tmp, game=game, clock=clock, points=['1,2,3', '4,5,6'],
                                              hours=180 / 3600)
            self.assertEqual(result, 0)
            self.assertEqual(teleports, [(1.0, 2.0, 3.0), (4.0, 5.0, 6.0), (1.0, 2.0, 3.0)])
            self.assertTrue(stop_game.called)
            rows = self.read_rows(tmp)
            teleport_col = rows[0].index('teleport')
            point_col = rows[0].index('point')
            data = rows[1:]
            # (the first sample at each point carries its teleport result, later samples at that point are blank)
            self.assertEqual([r[point_col] for r in data], ['1', '1', '2', '2', '1'])
            self.assertEqual([r[teleport_col] for r in data], ['error', '', 'timeout', '', 'error'])
            lines = self.read_verdict(tmp)
            self.assertIn('teleport_failures: 3', lines)
            self.assertIn('ok: True', lines)

    def test_soak_teleport_raises(self):
        clock = FakeClock()
        proc = FakeProc(lambda: 1)
        game = FakeGame(clock=clock, teleport_raises=True)
        with tempfile.TemporaryDirectory() as tmp:
            result, stop_game = self.run_soak(tmp, proc=proc, game=game, clock=clock)
            self.assertEqual(result, 1)
            self.assertTrue(stop_game.called)
            rows = self.read_rows(tmp)
            self.assertGreater(len(rows), 1)
            teleport_col = rows[0].index('teleport')
            alive_col = rows[0].index('alive')
            self.assertEqual(rows[-1][teleport_col], 'error')
            self.assertEqual(rows[-1][alive_col], '0')

    def test_soak_death(self):
        clock = FakeClock()
        proc = FakeProc(lambda: 1 if clock.now >= 10 else None)
        game = FakeGame(clock=clock)
        with tempfile.TemporaryDirectory() as tmp:
            result, stop_game = self.run_soak(tmp, proc=proc, game=game, clock=clock)
            self.assertEqual(result, 1)
            self.assertTrue(stop_game.called)
            rows = self.read_rows(tmp)
            alive_col = rows[0].index('alive')
            self.assertGreater(len(rows), 1)
            self.assertEqual(rows[-1][alive_col], '0')

    def test_soak_hang(self):
        clock = FakeClock()
        connects = []

        def connect(host, port, connect_timeout, read_timeout):
            connects.append((host, port))
            return object()

        game = FakeGame(clock=clock, state_raises=True)
        with tempfile.TemporaryDirectory() as tmp:
            result, stop_game = self.run_soak(tmp, game=game, clock=clock, connect=connect)
            self.assertEqual(result, 1)
            self.assertGreater(len(connects), 0)
            self.assertTrue(stop_game.called)
            rows = self.read_rows(tmp)
            alive_col = rows[0].index('alive')
            self.assertGreater(len(rows), 1)
            self.assertEqual(rows[-1][alive_col], '2')

    def test_soak_no_world(self):
        def no_world(game, proc, seconds):
            raise RuntimeError('world did not appear')

        out = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            with contextlib.redirect_stdout(out):
                result, stop_game = self.run_soak(tmp, wait_world=no_world, hours=2.0, dwell=300,
                                                  warmup_min=10, hang=60)
            self.assertEqual(result, 2)
            self.assertIn('soak: no world: world did not appear', out.getvalue())
            self.assertTrue(stop_game.called)
            self.assertFalse(os.path.exists(os.path.join(tmp, 'soak_verdict.txt')))

    def test_main_bad_args(self):
        with patch.object(perf_routes, 'launch') as launch, tempfile.TemporaryDirectory() as tmp:
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                result = perf_routes.main(['soak', '--save', 'save', '--out', tmp, '--points', '1,2'])
            self.assertEqual(result, 2)
            self.assertIn('soak: bad point: 1,2', err.getvalue())
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                result = perf_routes.main(['soak', '--save', 'save', '--out', tmp,
                                           '--points', '1,2,3', '--interval', '61'])
            self.assertEqual(result, 2)
            self.assertIn('soak: --interval must be in (0, 60]', err.getvalue())
            self.assertFalse(launch.called)


if __name__ == '__main__':
    unittest.main()
