"""A run measured while the machine was slow is repeated once, then marked, and left out of the table."""
import contextlib
import csv
import io
import os
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import MagicMock, patch

import perf_routes as routes

SLOW = {'frame_ms_avg': 36.2, 'game_ms': 11.6, 'render_ms': 10.9, 'gpu_ms': 8.0, 'recorder_ms': -1, 'fps_avg': 200.0,
        'gpu_power_w': 55.0}
NORMAL = {'frame_ms_avg': 11.3, 'game_ms': 7.3, 'render_ms': 7.0, 'gpu_ms': 10.5, 'recorder_ms': -1, 'fps_avg': 25.0,
          'gpu_power_w': 20.0}
CAPPED_SLOW = {'frame_ms_avg': 53.65, 'game_ms': 11.54, 'render_ms': 9.45, 'gpu_ms': 9.0, 'recorder_ms': -1, 'fps_avg': 18.64}
CAPPED_OK = {'frame_ms_avg': 16.67, 'game_ms': 7.36, 'render_ms': 7.35, 'gpu_ms': 8.06, 'recorder_ms': -1, 'fps_avg': 60.0}
CAPPED_NEAR = {'frame_ms_avg': 17.99, 'game_ms': 8.49, 'render_ms': 8.02, 'gpu_ms': 8.33, 'recorder_ms': -1, 'fps_avg': 55.57}


def measured(**extra):
    res = dict(SLOW, low1_fps=0, p99_ms=0, limiter='none (game 32%)', cpu_ms=0, spinning=0, compiles=0, gpu_clock_mhz=0,
               ram_peak_mb=0, gpu_local_peak_mb=0, gpu_host_peak_mb=0, hitches=0, hitch_causes='', look='ok')
    res.update(extra)
    return res


class SlowRunTests(unittest.TestCase):
    def run_route(self, attempt):
        args = SimpleNamespace(config='c', size=['s'], out=tempfile.mkdtemp(), tree='t', affinity=None, env=[], port=1, boot=1,
                               trace_from_boot=False, no_trace=True, after_boot=0, data_root=None)
        w = MagicMock()
        with patch.object(routes, 'launch', return_value=(None, None)), patch.object(routes, 'Game'), \
                patch.object(routes, 'wait_world'), patch.object(routes, 'measure', return_value=measured()), \
                patch.object(routes, 'stop_game'), patch.object(routes, 'others', return_value=[]), \
                patch.object(routes.time, 'sleep'), patch.dict(routes.os.environ, {}, clear=False), \
                contextlib.redirect_stdout(io.StringIO()):
            routes.os.environ.pop('SAVAGEWIND_FPS', None)
            return routes.run_route(args, w, MagicMock(), 's', 1, ('a', 'b'), attempt), w

    def test_slow_when_nothing_is_busy(self):
        self.assertTrue(routes.slow_run(SLOW, 0.0))

    def test_gpu_bound_run_is_not_slow(self):
        self.assertFalse(routes.slow_run(NORMAL, 0.0))

    def test_busy_gpu_with_low_gpu_ms_is_not_slow(self):
        fg4 = {'frame_ms_avg': 31.0, 'game_ms': 7.4, 'render_ms': 7.5, 'gpu_ms': 23.05, 'recorder_ms': 7.2, 'fps_avg': 32.3}
        self.assertFalse(routes.slow_run(dict(fg4, gpu_util_pct=90.15), 0.0))
        self.assertTrue(routes.slow_run(dict(fg4, gpu_util_pct=75.0), 0.0))
        self.assertTrue(routes.slow_run(dict(fg4, gpu_util_pct=-1), 0.0))
        self.assertEqual(routes.limiter(dict(fg4, gpu_util_pct=90.15)), 'gpu 90%')
        self.assertEqual(routes.limiter(dict(fg4, gpu_util_pct=75.0)), 'none (gpu 74%)')

    def test_unknown_parts_are_not_slow(self):
        self.assertFalse(routes.slow_run(dict(SLOW, game_ms=-1), 0.0))

    def test_capped_slow_run_is_slow(self):
        self.assertTrue(routes.slow_run(CAPPED_SLOW, 60.0))

    def test_capped_run_at_the_cap_is_not_slow(self):
        self.assertFalse(routes.slow_run(CAPPED_OK, 60.0))

    def test_capped_run_near_the_cap_is_not_slow(self):
        self.assertFalse(routes.slow_run(CAPPED_NEAR, 60.0))

    def test_uncapped_rule_unchanged(self):
        self.assertTrue(routes.slow_run(SLOW, 0.0))
        self.assertFalse(routes.slow_run(NORMAL, 0.0))

    def test_frame_cap_reads_env(self):
        self.assertEqual(routes.frame_cap(['SAVAGEWIND_INPUT=x', 'SAVAGEWIND_FPS=60'], {}), 60.0)

    def test_frame_cap_unset_zero_or_bad(self):
        self.assertEqual(routes.frame_cap([], {}), 0.0)
        self.assertEqual(routes.frame_cap(['SAVAGEWIND_FPS=0'], {}), 0.0)
        self.assertEqual(routes.frame_cap(['SAVAGEWIND_FPS=x'], {}), 0.0)

    def test_frame_cap_last_wins(self):
        self.assertEqual(routes.frame_cap(['SAVAGEWIND_FPS=30', 'SAVAGEWIND_FPS=60'], {}), 60.0)

    def test_frame_cap_from_environ(self):
        self.assertEqual(routes.frame_cap([], {'SAVAGEWIND_FPS': '45'}), 45.0)
        self.assertEqual(routes.frame_cap(['SAVAGEWIND_FPS=60'], {'SAVAGEWIND_FPS': '45'}), 60.0)

    def test_first_slow_attempt_is_retried(self):
        ok, w = self.run_route(1)
        self.assertFalse(ok)
        w.writerow.assert_not_called()

    def test_second_slow_attempt_is_written(self):
        ok, w = self.run_route(2)
        self.assertTrue(ok)
        self.assertEqual(w.writerow.call_args.args[0]['slow'], 1)

    def test_cpu_mhz(self):
        with tempfile.TemporaryDirectory() as d:
            paths = []
            for i, khz in enumerate(('2000000', '4000000')):
                paths.append(os.path.join(d, str(i)))
                with open(paths[-1], 'w') as f:
                    f.write(khz)
            with patch('glob.glob', return_value=paths):
                self.assertEqual(routes.cpu_mhz(), 3000.0)
            with patch('glob.glob', return_value=[]):
                self.assertEqual(routes.cpu_mhz(), -1.0)

    def test_nvidia_sample_has_cpu_clock(self):
        stop = MagicMock()
        stop.wait.side_effect = [False, True]
        out = []
        with patch.object(routes.shutil, 'which', return_value='nvidia-smi'), patch.object(routes, 'cpu_mhz', return_value=3000.0), \
                patch.object(routes.subprocess, 'run', return_value=SimpleNamespace(stdout='1900, 93, 50.1\n')):
            routes.gpu_sampler(stop, out)
        self.assertEqual(out, [[1900.0, 93.0, 50.1, 3000.0]])

    def test_table_leaves_slow_runs_out(self):
        row = {'config': 'c', 'size': 's', 'route': 'a', 'fps_avg': 60, 'low1_fps': 50, 'p99_ms': 20, 'max_ms': 30,
               'game_ms': 5, 'render_ms': 5, 'gpu_ms': 5, 'main_wait_render': 0, 'main_wait_gpu': 0,
               'main_wait_other': 0, 'cpu_ms': 5, 'compiles': 0, 'limiter': 'none', 'top_passes': ''}
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, 'results.csv'), 'w', newline='') as f:
                w = csv.DictWriter(f, list(row) + ['slow'])
                w.writeheader()
                w.writerow(dict(row, slow=0))
                w.writerow(dict(row, slow=1))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                routes.table(SimpleNamespace(dirs=[d]))
        self.assertIn('(1 slow runs left out: the machine was slow)', out.getvalue())
        self.assertIn('| c | s | a | 1 |', out.getvalue())

    def test_limiter_threshold(self):
        row = {'frame_ms_avg': 10.0, 'render_ms': 1.0, 'gpu_ms': 1.0, 'recorder_ms': -1}
        self.assertEqual(routes.limiter(dict(row, game_ms=7.9)), 'none (game 79%)')
        self.assertEqual(routes.limiter(dict(row, game_ms=8.0)), 'game 80%')
        self.assertEqual(routes.limiter(dict(row, game_ms=8.1)), 'game 81%')

    def test_limiter_reads_slow_share(self):
        row = {'frame_ms_avg': 10.0, 'game_ms': 8.1, 'render_ms': 1.0, 'gpu_ms': 1.0, 'recorder_ms': -1}
        with patch.object(routes, 'SLOW_SHARE', 0.9):
            self.assertEqual(routes.limiter(row), 'none (game 81%)')


if __name__ == '__main__':
    unittest.main()
