"""reset_cache must isolate Mesa and NVIDIA shader caches in each run's folder."""
import contextlib
import io
import os
import shutil
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import perf_routes as routes


class SeedTreeTest(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix='perf routes ')
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.cache_reset = os.path.join(self.root, 'seed')
        self.tree = os.path.join(self.root, 'tree')
        os.makedirs(os.path.join(self.cache_reset, 'cache'))
        os.makedirs(self.tree)

    def write(self, path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'w', encoding='utf-8') as f:
            f.write(text)


class CacheResetTests(SeedTreeTest):
    def setUp(self):
        super().setUp()
        self.run_dir = os.path.join(self.root, 'run 1')
        os.makedirs(self.run_dir)

    def args(self, cache_reset):
        return SimpleNamespace(cache_reset=cache_reset, tree=self.tree, data_root=None)

    def test_nvidia_environment_points_to_the_run_folder(self):
        result = routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        self.assertEqual(set(result), {'MESA_SHADER_CACHE_DIR', '__GL_SHADER_DISK_CACHE_PATH',
                                      '__GL_SHADER_DISK_CACHE_SKIP_CLEANUP'})
        self.assertEqual(result['MESA_SHADER_CACHE_DIR'], os.path.join(self.run_dir, 'mesa-cache'))
        self.assertEqual(result['__GL_SHADER_DISK_CACHE_PATH'], os.path.join(self.run_dir, 'nvidia-cache'))
        self.assertEqual(result['__GL_SHADER_DISK_CACHE_SKIP_CLEANUP'], '1')

    def test_nvidia_seed_is_copied_to_the_run_folder(self):
        self.write(os.path.join(self.cache_reset, 'nvidia', 'sub', 'key.bin'), 'nv')
        result = routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        dst = os.path.join(self.run_dir, 'nvidia-cache')
        self.assertEqual(result['__GL_SHADER_DISK_CACHE_PATH'], dst)
        with open(os.path.join(dst, 'sub', 'key.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'nv')

    def test_missing_nvidia_seed_leaves_an_empty_folder(self):
        result = routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        dst = os.path.join(self.run_dir, 'nvidia-cache')
        self.assertEqual(result['__GL_SHADER_DISK_CACHE_PATH'], dst)
        self.assertTrue(os.path.isdir(dst))
        self.assertEqual(os.listdir(dst), [])

    def test_mesa_seed_is_copied_to_the_run_folder(self):
        self.write(os.path.join(self.cache_reset, 'mesa', 'sub', 'key.bin'), 'mesa')
        result = routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        dst = os.path.join(self.run_dir, 'mesa-cache')
        self.assertEqual(result['MESA_SHADER_CACHE_DIR'], dst)
        with open(os.path.join(dst, 'sub', 'key.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'mesa')

    def test_missing_mesa_seed_leaves_an_empty_folder(self):
        result = routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        dst = os.path.join(self.run_dir, 'mesa-cache')
        self.assertEqual(result['MESA_SHADER_CACHE_DIR'], dst)
        self.assertTrue(os.path.isdir(dst))
        self.assertEqual(os.listdir(dst), [])

    def test_cache_folder_is_replaced_from_the_seed(self):
        self.write(os.path.join(self.tree, 'cache', 'old.bin'), 'old')
        self.write(os.path.join(self.cache_reset, 'cache', 'new.bin'), 'new')
        routes.reset_cache(self.args(self.cache_reset), self.run_dir)
        dst = os.path.join(self.tree, 'cache')
        self.assertEqual(os.listdir(dst), ['new.bin'])
        with open(os.path.join(dst, 'new.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'new')

    def test_empty_cache_reset_changes_nothing(self):
        self.write(os.path.join(self.tree, 'cache', 'marker.bin'), 'marker')
        for value in ('', None):
            with self.subTest(cache_reset=value):
                result = routes.reset_cache(self.args(value), self.run_dir)
                self.assertEqual(result, {})
                with open(os.path.join(self.tree, 'cache', 'marker.bin'), encoding='utf-8') as f:
                    self.assertEqual(f.read(), 'marker')
                self.assertFalse(os.path.exists(os.path.join(self.run_dir, 'mesa-cache')))
                self.assertFalse(os.path.exists(os.path.join(self.run_dir, 'nvidia-cache')))


class RunCacheBackupTests(SeedTreeTest):
    def setUp(self):
        super().setUp()
        self.out = os.path.join(self.root, 'out')

    def seed_cache(self):
        cache = os.path.join(self.tree, 'cache')
        self.write(os.path.join(cache, 'nested', 'a.bin'), 'original')
        try:
            os.symlink('a.bin', os.path.join(cache, 'nested', 'link.bin'))
        except (OSError, NotImplementedError):
            self.skipTest('symbolic links are not available')
        return cache

    def run_args(self, cache_reset):
        return SimpleNamespace(cache_reset=cache_reset, tree=self.tree, data_root=None, out=self.out,
                               routes=[routes.ROUTES[0][0]], first_run=1, runs=1, size=['1280x720'])

    def boot_args(self, cache_reset):
        return SimpleNamespace(cache_reset=cache_reset, tree=self.tree, data_root=None, out=self.out,
                               size=['1280x720'], affinity=0, env=[], place='spot', port=7790, boot=1)

    def assert_original_cache(self, cache):
        with open(os.path.join(cache, 'nested', 'a.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'original')
        self.assertTrue(os.path.islink(os.path.join(cache, 'nested', 'link.bin')))
        self.assertEqual(os.readlink(os.path.join(cache, 'nested', 'link.bin')), 'a.bin')

    def test_run_restores_cache_tree_and_symlinks_on_success(self):
        cache = self.seed_cache()
        backup = os.path.join(self.out, 'cache-original')

        def touch(args, w, f, size, i, route, attempt):
            self.assertTrue(os.path.isdir(backup))
            shutil.rmtree(cache)
            self.write(os.path.join(cache, 'changed.bin'), 'changed')
            return True

        with patch.object(routes, 'run_route', side_effect=touch) as run_route:
            self.assertEqual(routes.run(self.run_args(self.cache_reset)), 0)
            self.assertEqual(run_route.call_count, 1)
        self.assertFalse(os.path.exists(backup))
        self.assert_original_cache(cache)
        self.assertFalse(os.path.exists(os.path.join(cache, 'changed.bin')))

    def test_run_restores_cache_when_run_route_raises(self):
        cache = self.seed_cache()
        backup = os.path.join(self.out, 'cache-original')

        def fail(*args):
            self.write(os.path.join(cache, 'changed.bin'), 'changed')
            raise RuntimeError('boom')

        with patch.object(routes, 'run_route', side_effect=fail), self.assertRaises(RuntimeError):
            routes.run(self.run_args(self.cache_reset))
        self.assertFalse(os.path.exists(backup))
        self.assert_original_cache(cache)
        self.assertFalse(os.path.exists(os.path.join(cache, 'changed.bin')))

    def test_run_leaves_missing_cache_missing_and_removes_backup(self):
        cache = os.path.join(self.tree, 'cache')
        backup = os.path.join(self.out, 'cache-original')

        def create(args, w, f, size, i, route, attempt):
            self.assertTrue(os.path.isdir(backup))
            self.assertEqual(os.listdir(backup), [])
            self.write(os.path.join(cache, 'generated.bin'), 'new')
            return True

        with patch.object(routes, 'run_route', side_effect=create) as run_route:
            self.assertEqual(routes.run(self.run_args(self.cache_reset)), 0)
            self.assertEqual(run_route.call_count, 1)
        self.assertFalse(os.path.exists(cache))
        self.assertFalse(os.path.exists(backup))

    def test_run_stops_when_cache_original_exists(self):
        cache = self.seed_cache()
        backup = os.path.join(self.out, 'cache-original')
        self.write(os.path.join(backup, 'left.bin'), 'left')
        err = io.StringIO()
        with patch.object(routes, 'run_route') as run_route, contextlib.redirect_stderr(err):
            self.assertEqual(routes.run(self.run_args(self.cache_reset)), 2)
        self.assertFalse(run_route.called)
        self.assertEqual(err.getvalue(), f'perf_routes: {backup} exists: a previous --cache-reset run did not put '
                                         'cache/ back; restore it by hand\n')
        self.assert_original_cache(cache)
        with open(os.path.join(backup, 'left.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'left')

    def test_run_without_cache_reset_does_not_back_up_or_restore(self):
        cache = self.seed_cache()
        backup = os.path.join(self.out, 'cache-original')

        def mutate(args, w, f, size, i, route, attempt):
            self.write(os.path.join(cache, 'new.bin'), 'new')
            return True

        for value in ('', None):
            with self.subTest(cache_reset=value):
                with patch.object(routes, 'run_route', side_effect=mutate) as run_route:
                    self.assertEqual(routes.run(self.run_args(value)), 0)
                    self.assertEqual(run_route.call_count, 1)
                self.assertFalse(os.path.exists(backup))
                self.assert_original_cache(cache)
                self.assertTrue(os.path.exists(os.path.join(cache, 'new.bin')))

    def test_boot_does_not_back_up_or_restore_cache(self):
        cache = self.seed_cache()
        backup = os.path.join(self.out, 'cache-original')

        def fake_launch(args, run_dir, size, affinity, extra_env):
            self.write(os.path.join(cache, 'boot.bin'), 'boot')
            return SimpleNamespace(pid=123), None

        game = SimpleNamespace(close=lambda: None)
        stdout = io.StringIO()
        with patch.object(routes, 'launch', side_effect=fake_launch) as launch, \
                patch.object(routes, 'Game', return_value=game) as game_cls, \
                patch.object(routes, 'wait_world') as wait_world, contextlib.redirect_stdout(stdout):
            self.assertEqual(routes.boot(self.boot_args(self.cache_reset)), 0)
        self.assertEqual(launch.call_count, 1)
        self.assertEqual(game_cls.call_count, 1)
        self.assertEqual(wait_world.call_count, 1)
        self.assertFalse(os.path.exists(backup))
        self.assert_original_cache(cache)
        with open(os.path.join(cache, 'boot.bin'), encoding='utf-8') as f:
            self.assertEqual(f.read(), 'boot')

    def test_temporary_paths_contain_a_space(self):
        self.assertIn(' ', self.root)
        self.assertIn(' ', os.path.basename(self.root))


if __name__ == '__main__':
    unittest.main()
