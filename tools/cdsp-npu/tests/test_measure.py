# SPDX-License-Identifier: MIT
import unittest

from measure import delta, score


class MeasureTest(unittest.TestCase):
    def test_control(self):
        self.assertEqual(score('  GPU Score  20,733\n', False), 20733)

    def test_dynamic_route(self):
        verified = '[NM-V2-NPU] VERIFY GRAPH#3 ops=66 -> PASS\n'
        routed = '[NM-V2-NPU] ROUTE GRAPH#3 gpu_warm=25.75ms npu_warm=10.41ms -> NPU (2.47x)\n'
        result = '  GPU Score  22402\n'
        self.assertEqual(score(verified + routed + result, True), 22402)
        for log in (routed + result, verified + result, verified + routed,
                    verified + routed.replace('#3', '#2') + result,
                    verified + routed + result * 2, verified + routed + 'EXEC_FAIL\n' + result):
            with self.subTest(log=log), self.assertRaises(SystemExit):
                score(log, True)

    def test_counters(self):
        start = dict(pid=5, total_invoke_errs=0, total_exec_graphs=3)
        self.assertEqual(delta(start, dict(start, total_exec_graphs=9)), 6)
        for update in (dict(pid=6), dict(total_invoke_errs=1), dict(total_exec_graphs=1)):
            with self.subTest(update=update), self.assertRaises(SystemExit):
                delta(start, dict(start, **update))


if __name__ == '__main__':
    unittest.main()
