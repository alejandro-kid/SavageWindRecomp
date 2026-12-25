"""Camera waits: an event that holds the camera yields to presses of A."""
import collections
import unittest
from unittest.mock import patch

import perf_routes as routes


class FakeGame:
    """Control socket double: look replies and statuses from a script; records every command."""

    def __init__(self, look_replies, statuses=()):
        self.look_replies = collections.deque(look_replies)
        self.statuses = collections.deque(statuses)
        self.calls = []

    def cmd(self, *words, ok=True, timeout=10):
        self.calls.append(tuple(words))
        if words[0] == 'look':
            return self.look_replies.popleft()
        if words[0] == 'press':
            return {}
        raise AssertionError('unexpected command: {}'.format(words))

    def poll(self, words, done, seconds):
        return self.statuses.popleft()


class CameraTests(unittest.TestCase):
    def test_camera_at_once_presses_nothing(self):
        game = FakeGame([{}], ['done'])
        with patch.object(routes.time, 'sleep'):
            self.assertEqual(routes.wait_camera(game, 90.0, -3.0, 0, 40), ('done', 0))
        self.assertNotIn(('press', 'a'), game.calls)

    def test_timeout_is_not_a_lost_camera(self):
        game = FakeGame([{}], ['timeout'])
        with patch.object(routes.time, 'sleep'):
            self.assertEqual(routes.wait_camera(game, 90.0, -3.0, 0, 40), ('timeout', 0))
        self.assertNotIn(('press', 'a'), game.calls)

    def test_refused_look_presses_until_camera(self):
        game = FakeGame([{'error': 'No camera'}] * 3 + [{}], ['done'])
        with patch.object(routes.time, 'sleep'):
            self.assertEqual(routes.wait_camera(game, 90.0, -3.0, 0, 40), ('done', 3))
        self.assertEqual(game.calls.count(('press', 'a')), 3)

    def test_failed_status_presses_until_camera(self):
        game = FakeGame([{}] * 3, ['failed', 'failed', 'done'])
        with patch.object(routes.time, 'sleep'):
            self.assertEqual(routes.wait_camera(game, 90.0, -3.0, 0, 40), ('done', 2))
        self.assertEqual(game.calls.count(('press', 'a')), 2)

    def test_no_camera_after_limit_names_cause(self):
        game = FakeGame([{'error': 'No camera'}] * 6)
        with patch.object(routes.time, 'sleep'), self.assertRaises(RuntimeError) as raised:
            routes.wait_camera(game, 90.0, -3.0, 0, 5)
        text = str(raised.exception)
        self.assertIn('after 5 presses of A', text)
        self.assertIn('first-arrival event', text)
        self.assertEqual(game.calls.count(('press', 'a')), 5)

    def test_zero_presses_keeps_old_behaviour(self):
        game = FakeGame([{'error': 'No camera'}])
        with patch.object(routes.time, 'sleep'), self.assertRaises(RuntimeError) as raised:
            routes.wait_camera(game, 90.0, -3.0, 0, 0)
        self.assertIn('first-arrival event', str(raised.exception))
        self.assertNotIn(('press', 'a'), game.calls)
        game = FakeGame([{}], ['failed'])
        with patch.object(routes.time, 'sleep'):
            self.assertEqual(routes.wait_camera(game, 90.0, -3.0, 0, 0), ('failed', 0))
        self.assertNotIn(('press', 'a'), game.calls)

    def test_only_the_fourth_route_waits_for_arrival(self):
        self.assertTrue(all(len(route) == 7 for route in routes.ROUTES))
        self.assertEqual(routes.ROUTES[3][6], 75.0)
        for i, route in enumerate(routes.ROUTES):
            if i != 3:
                self.assertEqual(route[6], 0.0)


if __name__ == '__main__':
    unittest.main()
