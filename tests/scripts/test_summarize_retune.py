import unittest
from summarize_retune import runs, summarize

class RetuneSummaryTests(unittest.TestCase):
    def test_percentiles(self):
        self.assertEqual(summarize([]),"not measured")
        self.assertEqual(summarize([1000,2000,3000,4000]),"n=4 min=1.000 p50=2.000 p95=4.000 p99=4.000 max=4.000 ms")
    def test_complete_and_interrupted(self):
        out=list(runs(["I (1) BENCH BEGIN hops=1 rate=240000","BENCH HOP i=0 ok=1","BENCH END completed=1 failures=0","BENCH BEGIN hops=2"]))
        self.assertEqual(out[0][0]["rate"],"240000")
        self.assertEqual(out[0][1][0]["ok"],"1")
        self.assertEqual(out[0][2]["completed"],"1")
        self.assertIsNone(out[1][2])
    def test_new_begin_before_end(self):
        out=list(runs(["BENCH BEGIN hops=1","BENCH BEGIN hops=2","BENCH END completed=0 failures=1"]))
        self.assertEqual(len(out),2)
        self.assertIsNone(out[0][2])
        self.assertEqual(out[1][2]["failures"],"1")
if __name__=="__main__":
    unittest.main()
