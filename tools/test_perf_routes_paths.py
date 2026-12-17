"""Path options for the benchmark are made absolute before the game starts."""
import os
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import perf_routes as routes


class PathTests(unittest.TestCase):
    def setUp(self):
        self.previous = set(routes.MY_PROCESSES)
        routes.MY_PROCESSES.clear()
        self.previous_sessions = set(routes.MY_SESSIONS) if hasattr(routes, 'MY_SESSIONS') else None
        if self.previous_sessions is not None:
            routes.MY_SESSIONS.clear()

    def tearDown(self):
        routes.MY_PROCESSES.clear()
        routes.MY_PROCESSES.update(self.previous)
        if self.previous_sessions is not None:
            routes.MY_SESSIONS.clear()
            routes.MY_SESSIONS.update(self.previous_sessions)

    def test_relative_paths_become_absolute(self):
        values = {'tree': 'tree', 'save': 'save', 'ini': 'settings.ini', 'out': 'out',
                  'exe': 'build/savagewind', 'data_root': 'data', 'cache_reset': 'cache'}
        args = SimpleNamespace(**values)
        routes.absolute_paths(args)
        for name, value in values.items():
            self.assertEqual(getattr(args, name), os.path.abspath(value))

    def test_absent_paths_stay_absent(self):
        args = SimpleNamespace(tree=None, save=None, out=None)
        routes.absolute_paths(args)
        self.assertIsNone(args.tree)
        self.assertIsNone(args.save)
        self.assertIsNone(args.out)
        for name in ('ini', 'exe', 'data_root', 'cache_reset'):
            self.assertFalse(hasattr(args, name))

    def test_main_hands_absolute_paths_to_boot(self):
        with patch.object(routes, 'boot', return_value=0) as boot:
            result = routes.main(['boot', '--tree', 'tree', '--save', 'save', '--ini', 'settings.ini', '--out', 'out',
                                  '--exe', 'build/savagewind', '--data-root', 'data', '--cache-reset', 'cache'])
        self.assertEqual(result, 0)
        boot.assert_called_once()
        args = boot.call_args.args[0]
        expected = {'tree': 'tree', 'save': 'save', 'ini': 'settings.ini', 'out': 'out',
                    'exe': 'build/savagewind', 'data_root': 'data', 'cache_reset': 'cache'}
        for name, value in expected.items():
            self.assertTrue(os.path.isabs(getattr(args, name)))
            self.assertEqual(getattr(args, name), os.path.abspath(value))

    def test_game_env_has_absolute_save_and_settings(self):
        with tempfile.TemporaryDirectory() as tmp:
            previous = os.getcwd()
            os.chdir(tmp)
            try:
                os.makedirs('tree')
                os.makedirs('save')
                with open('settings.ini', 'w', encoding='utf-8') as f:
                    f.write('window_size = 1280x720\n')
                args = SimpleNamespace(tree='tree', save='save', ini='settings.ini', out='run out', exe=None,
                                       data_root=None, cache_reset=None, port=7790, potato=False, fullscreen=False,
                                       visible=True, vram_mb=0, ram_mb=0)
                routes.absolute_paths(args)
                run_dir = os.path.join(args.out, 'boot')
                os.makedirs(run_dir)
                with patch.object(routes.subprocess, 'Popen', return_value=SimpleNamespace(pid=999999)) as popen:
                    _proc, log = routes.launch(args, run_dir, '1280x720', 0, [])
                    log.close()
                env = popen.call_args.kwargs['env']
                out = os.path.abspath('run out')
                for name in ('SAVAGEWIND_SAVE_DIR', 'SAVAGEWIND_SETTINGS'):
                    value = env[name]
                    self.assertTrue(os.path.isabs(value))
                    self.assertEqual(os.path.commonpath([value, out]), out)
            finally:
                os.chdir(previous)


if __name__ == '__main__':
    unittest.main()
