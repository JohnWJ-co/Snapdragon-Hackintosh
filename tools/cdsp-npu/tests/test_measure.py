# SPDX-License-Identifier: MIT
import unittest

from measure import delta, online_result, score


class MeasureTest(unittest.TestCase):
    def test_control(self):
        self.assertEqual(score('  GPU Score  20,733\n', False), 20733)
        for value in ('0', '20,73', '20,,733'):
            with self.subTest(value=value), self.assertRaises(SystemExit):
                score('GPU Score ' + value, False)

    def test_public_result(self):
        uploaded = 'Upload succeeded. Visit the following link\n'
        base = 'https://browser.geekbench.com/v7/gpu/'
        self.assertEqual(online_result(uploaded + '  ' + base + '123\n'), base + '123')
        self.assertEqual(online_result(base + '123'), 'upload unconfirmed')
        for link in ('0', '123/claim', '123?private', '123/details', ''):
            with self.subTest(link=link):
                self.assertEqual(online_result(uploaded + base + link), 'uploaded, no public result ID')

    def test_dynamic_route(self):
        verified = '[NM-V2-NPU] VERIFY GRAPH#3 ops=66 -> PASS\n'
        routed = '[NM-V2-NPU] ROUTE GRAPH#3 gpu_warm=25.75ms npu_warm=10.41ms -> NPU (2.47x)\n'
        result = '  GPU Score  22402\n'
        self.assertEqual(score(verified + routed + result, True), 22402)
        fallback = verified.replace('PASS', 'FAIL')
        self.assertEqual(score(fallback.replace('#3', '#1') + verified + routed + result, True), 22402)
        with self.assertRaises(SystemExit):
            score(verified + routed + result, False)
        for log in (routed + result, verified + result, verified + routed,
                    routed + verified + result, verified + fallback + routed + result,
                    verified + routed + routed.replace('#3', '#2') + result,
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
