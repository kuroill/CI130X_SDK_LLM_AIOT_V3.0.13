"""ENTER_WAKEUP_WAIT (0x25) must restore the dedicated wake model.

Source-level check only; no SDK compiler, firmware link or package
generation is executed.
"""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
APP = ROOT / "projects/offline_asr_llm_aiot_iis_sample/app/app_main"


class WakeupWaitModelTest(unittest.TestCase):
    def test_enter_wakeup_wait_switches_back_to_wake_model(self):
        source = (APP / "ai_uart_i2s_protocol.c").read_text(encoding="utf-8")
        match = re.search(
            r"case AI_UART_MSG_ENTER_WAKEUP_WAIT:(.*?)\n\s*case AI_UART_MSG_",
            source,
            re.S,
        )
        self.assertIsNotNone(match, "ENTER_WAKEUP_WAIT handler not found")
        body = match.group(1)
        exit_state = body.find("set_state_exit_wakeup();")
        switch = body.find("change_asr_wakeup_word();")
        self.assertGreaterEqual(exit_state, 0)
        self.assertGreater(
            switch,
            exit_state,
            "0x25 must call change_asr_wakeup_word() after clearing the wake state",
        )

    def test_wake_model_switch_targets_group_one(self):
        source = (APP / "system_msg_deal.c").read_text(encoding="utf-8")
        match = re.search(r"void change_asr_wakeup_word\(void\)\s*\{(.*?)\n\}", source, re.S)
        self.assertIsNotNone(match)
        self.assertIn("cmd_info_change_cur_model_group(1);", match.group(1))


if __name__ == "__main__":
    unittest.main()
