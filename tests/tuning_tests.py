import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'benchmarks'))

from tune_eval import Sample, fit, loss, predictions, split


class EvalTuningTests(unittest.TestCase):
    def test_holdout_excludes_shared_positions_from_training(self):
        samples = [Sample('shared', 'A', 0.5, 0, (0,)), Sample('shared', 'B', 0.5, 0, (0,)),
                   Sample('a', 'A', 1, 0, (24,)), Sample('b', 'B', 0, 0, (-24,))]
        training, holdout = split(samples, 17, 0.5)
        self.assertTrue({row.opening for row in training}.isdisjoint(row.opening for row in holdout))
        self.assertTrue({row.position for row in training}.isdisjoint(row.position for row in holdout))
        self.assertEqual(len(training), 1)

    def test_fit_improves_synthetic_data_with_integer_weights(self):
        samples = [Sample('a', 'A', 1, 0, (24, 0)), Sample('b', 'B', 0, 0, (-24, 0))]
        defaults = [10, 20]
        weights, scale = fit(samples, defaults, 4, 0.0001)
        targets = [row.result for row in samples]
        self.assertLess(loss(predictions(samples, weights), targets, scale),
                        loss(predictions(samples, defaults), targets, scale))
        self.assertTrue(10 < weights[0] <= 20)
        self.assertEqual(weights[1], 20)


if __name__ == '__main__':
    unittest.main()
