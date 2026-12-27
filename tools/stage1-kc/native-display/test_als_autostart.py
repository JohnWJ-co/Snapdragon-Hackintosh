#!/usr/bin/env python3
"""Regression checks for automatic ADSP ALS FastRPC startup wiring."""
from pathlib import Path
import unittest


DISPLAY = Path(__file__).with_name("X1EGopDisplay.cpp").read_text()
FRPC = Path(__file__).with_name("X1EFastRpcStd.h").read_text()


class AlsAutostartTests(unittest.TestCase):
    def test_startup_schedules_fastrpc_after_qrtr_bringup(self):
        startup = DISPLAY[DISPLAY.index('if (battMode >= 1u || qrtrProbe >= 1u)'):]
        startup = startup[:startup.index('        if (adspPas ==')]
        self.assertIn("gFrpc.autoStartEnabled = true", startup)
        self.assertIn("thread_call_enter_delayed", startup)
        self.assertIn("clock_interval_to_deadline(3000", startup)

    def test_retry_waits_for_exit_and_fast_rpc_ready_before_sensor_probe(self):
        callback = DISPLAY[DISPLAY.index("static void x1eAlsFastRpcStart"):]
        callback = callback[:callback.index("\n}\n") + 2]
        self.assertIn("threadStarted && !x1e_frpc::gFrpc.running", callback)
        self.assertIn("autoStartEnabled", callback)
        self.assertIn("gX1EAlsFastRpcCall", callback)
        self.assertIn("x1e_frpc::gFrpc.stage >= 4 && IOLockTryLock(gX1EBattLock)", callback)
        self.assertIn("!found && gX1ESnsState.probes < x1e_sns::kMaxProbes", callback)
        self.assertIn("x1e_sns::runProbe", callback)
        self.assertIn("clock_interval_to_deadline(found || x1e_frpc::gFrpc.sessionHeld ? 30000 : 5000", callback)

    def test_session_held_by_the_dsp_stops_the_retries_until_it_restarts(self):
        callback = DISPLAY[DISPLAY.index("static void x1eAlsFastRpcStart"):]
        callback = callback[:callback.index("\n}\n") + 2]
        self.assertLess(callback.index("gFrpc.sessionHeld)"), callback.index("startListener("))
        attach = FRPC[FRPC.index("INIT_ATTACH(SENSORS_PD=2)"):]
        attach = attach[:attach.index("gFrpc.stage = 2")]
        self.assertIn("== kDspSessionHeld && ++held >= 3u", attach)
        reset = FRPC[FRPC.index("static inline void resetChannelOnGlinkRebuild"):]
        self.assertIn("gFrpc.sessionHeld = false", reset[:reset.index("\n}\n")])

    def test_manual_stop_disables_and_cancels_retry(self):
        handler = DISPLAY[DISPLAY.index("static int x1eFastRpcStartSysctl"):]
        handler = handler[:handler.index("\n}\n") + 2]
        self.assertIn("autoStartEnabled = false", handler)
        self.assertIn("thread_call_cancel(gX1EAlsFastRpcCall)", handler)
        self.assertIn("stopListener()", handler)

    def test_listener_exit_closes_session_handles(self):
        self.assertIn("static void closeSessionFiles()", FRPC)
        thread = FRPC[FRPC.index("static void listenerThreadEntry"):]
        self.assertIn("closeSessionFiles();", thread)

    def test_copy_up_failure_rejects_r_plus_open(self):
        self.assertIn("!loadHostFileIntoRam(hostPath, ridx)", FRPC)
        open_file = FRPC[FRPC.index("static int opsOpenFile"):]
        self.assertIn("discardRamFile(ridx);", open_file)
        self.assertIn("return -1;", open_file)


if __name__ == "__main__":
    unittest.main()
