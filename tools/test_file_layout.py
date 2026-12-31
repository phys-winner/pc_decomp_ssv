"""The pinned file layout of the game module: the splits given to the lifter must produce the roster's file sizes."""
from itertools import accumulate
import unittest

from lift_splitsecond import game_splits
from settings_pipeline import SPLITS, _SIZES


class LayoutTests(unittest.TestCase):
    def test_splits_produce_the_roster(self):
        # The rule of lift_game.emit_functions: a file starts at every 100th function and at every split.
        sizes, starts = [], sorted({*range(0, sum(_SIZES), 100), *SPLITS})
        for first, after in zip(starts, [*starts[1:], sum(_SIZES)]):
            sizes.append(after - first)
        self.assertEqual(sizes, _SIZES)

    def test_every_split_is_a_boundary_of_the_roster(self):
        self.assertLessEqual(SPLITS, set(accumulate(_SIZES)))

    def test_only_the_game_module_is_pinned(self):
        self.assertEqual(game_splits({'name': 'splitsecond'}), SPLITS)
        self.assertIsNone(game_splits({'name': 'fmodex'}))


if __name__ == '__main__':
    unittest.main()
