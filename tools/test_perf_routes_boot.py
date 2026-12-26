"""boot leaves the game running only when it reached the world."""
import contextlib
import io
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

import perf_routes as routes


class BootTests(unittest.TestCase):
    def boot(self, game, wait):
        """Runs boot with a game that is not started; returns the (process, log) it was given and stop_game's mock."""
        proc, log = SimpleNamespace(pid=4321), object()
        with tempfile.TemporaryDirectory() as out:
            args = SimpleNamespace(out=out, size=['1280x720'], affinity=0, env=[], place='plateau', port=1, boot=7)
            with patch.object(routes, 'launch', return_value=(proc, log)), patch.object(routes, 'Game', game), \
                    patch.object(routes, 'wait_world', wait), patch.object(routes, 'stop_game') as stop, \
                    contextlib.redirect_stdout(io.StringIO()) as said:
                try:
                    self.code = routes.boot(args)
                finally:
                    self.proc, self.log, self.stop, self.said = proc, log, stop, said.getvalue()

    def test_a_world_that_does_not_load_stops_the_game(self):
        game = Mock()
        for error in (RuntimeError('no world'), KeyboardInterrupt()):
            with self.assertRaises(type(error)):
                self.boot(Mock(return_value=game), Mock(side_effect=error))
            self.stop.assert_called_once_with(game, self.proc, self.log)

    def test_a_game_that_does_not_answer_is_stopped(self):
        with self.assertRaises(OSError):
            self.boot(Mock(side_effect=OSError('refused')), Mock())
        self.stop.assert_called_once_with(None, self.proc, self.log)

    def test_a_world_that_loads_leaves_the_game_running(self):
        game = Mock()
        self.boot(Mock(return_value=game), Mock())
        self.assertEqual(self.code, 0)
        self.stop.assert_not_called()
        game.close.assert_called_once_with()
        self.assertIn('pid 4321 port 1 ', self.said)


if __name__ == '__main__':
    unittest.main()
