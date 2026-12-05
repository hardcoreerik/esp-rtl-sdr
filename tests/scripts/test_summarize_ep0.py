from summarize_ep0 import summarize
import unittest

class TraceTest(unittest.TestCase):
    def test_windows(self):
        result=summarize([
            "ep0 timing us: submit=3 callback=20 wake=1 value=3001 index=0210 attempt=0 result=0",
            "ep0 retune begin",
            "ep0 timing us: submit=2 callback=100 wake=5 value=0034 index=0610 attempt=0 result=0",
            "ep0 timing us: submit=2 callback=50 wake=3 value=0120 index=000a attempt=1 result=0",
            "ep0 v4l gpio: reused=1 skipped=3 result=0",
            "retune phases us: drain=0 result=0",
            "ep0 retune begin",
            "retune phases us: drain=0 result=-1",
            "ep0 retune begin"])
        self.assertEqual(result["windows"],3)
        self.assertEqual(result["successful_traced_windows"],1)
        self.assertEqual(result["incomplete_or_failed"],2)
        self.assertEqual(result["skipped_gpio"]["total"],3)
        self.assertEqual(result["callback_wall_us_per_retune"]["total"],158)
        self.assertEqual(result["by_category"]["repeater"]["retry_attempts"],1)
        self.assertNotIn("gpio",result["by_category"])
    def test_no_trace(self):
        self.assertEqual(summarize([])["successful_traced_windows"],0)
if __name__=="__main__": unittest.main()
