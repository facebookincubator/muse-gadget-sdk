#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Synthetic checks for the soak's strict recovery and failure criteria.
No USB, network, private files or device interaction.
"""
import importlib.util
from pathlib import Path
import unittest
from unittest import mock

path=Path(__file__).resolve().parents[1]/"validate_final.py"
spec=importlib.util.spec_from_file_location("validate_final",path)
validation=importlib.util.module_from_spec(spec)
spec.loader.exec_module(validation)


def status(i=0):
    return {"board":"arduino-giga-r1","paired":"1","sdk_link":"1","registered":"1","wifi":"1",
            "avatar_published":"1","origin":"sdk_synced","avatar_sync":"up_to_date","avatar_ok":"1",
            "user_fs":"mounted","config_unknown":"0","bootloader_crc":"1","wifi_partition_crc":"2",
            "sdram_arena":"5767168","sdram_free":"3000000","sdram_largest":"2000000","sdram_peak":"3200000",
            "heap_free":"100000","heap_used":"220000","heap_peak":"230000","heap_fail":"0",
            "worker_stack":"16384","worker_stack_peak":"4000","console_stack_size":"2048","console_stack_peak":"512",
            "frame_too_large":"0","avatar_fail":"0","avatar_file_bytes":"0","content_epoch":"1","binding":"1",
            "uptime_ms":str(1000+i*1000),"frames":str(1000+i*3),"sessions":"1","reconnects":"0","heartbeats":"1",
            "last_close":"none"}


class Clock:
    now=0.0
    def monotonic(self):return self.now


class Channel:
    def __init__(self,clock,records):self.clock=clock;self.records=list(records);self.sent=[]
    def send(self,command):self.sent.append(command)
    def wait_status(self,predicate,seconds):
        first=status();assert predicate(first);return first
    def next(self,deadline):
        if not self.records or self.records[0][0]>deadline:
            self.clock.now=deadline;raise TimeoutError("end of synthetic stream")
        at,s=self.records.pop(0);self.clock.now=at;return "STATUS",s,""


class SoakTests(unittest.TestCase):
    def run_case(self,records,seconds=10,periodic=False):
        clock=Clock();channel=Channel(clock,records)
        with mock.patch.object(validation.time,"monotonic",side_effect=clock.monotonic):
            result=validation.run_soak(channel,status(),seconds,periodic)
        self.assertEqual(channel.sent,["status"])
        return result

    def normal(self,n=10):return [(i,status(i)) for i in range(1,n+1)]

    def test_daily_heartbeat_does_not_need_repeating_in_short_soak(self):
        result=self.run_case(self.normal())
        self.assertTrue(result["passed"])
        self.assertEqual(result["application_heartbeats_total"],1)
        self.assertEqual(result["application_heartbeat_interval_ms"],86400000)

    def test_bounded_server_reset_retains_avatar_and_revalidates(self):
        records=self.normal()
        for i,s in records:
            if 3<=i<=5:s.update(sdk_link="0",registered="0",last_close="control_reset")
            if i>=6:s.update(sessions="2",reconnects="1",heartbeats="2",avatar_ok="2",last_close="control_reset")
        result=self.run_case(records,periodic=True)
        self.assertEqual(result["automatic_identity_revalidations"],1)
        self.assertEqual(result["control_stream_recoveries"],[{"start_s":3.0,"reason":"control_reset","recovery_s":3.0}])

    def test_unexpected_failure_is_not_treated_as_recovery(self):
        records=self.normal();records[2][1].update(sdk_link="0",registered="0",last_close="write_stall")
        with self.assertRaisesRegex(RuntimeError,"Unexpected connection failure"):self.run_case(records)

    def test_lost_avatar_is_fatal_even_for_server_reset(self):
        records=self.normal();records[2][1].update(sdk_link="0",registered="0",avatar_published="0",last_close="control_reset")
        with self.assertRaisesRegex(RuntimeError,"avatar disappeared"):self.run_case(records)

    def test_outage_over_sixty_seconds_is_fatal(self):
        records=self.normal(90)
        for i,s in records:
            if 3<=i<70:s.update(sdk_link="0",registered="0",last_close="control_reset")
        with self.assertRaisesRegex(RuntimeError,"60 seconds"):self.run_case(records,seconds=90)

    def test_reconnect_storm_is_fatal(self):
        records=self.normal();sessions=1
        for i,s in records:
            if i in (2,5,8):s.update(sdk_link="0",registered="0",last_close="control_reset")
            if i in (3,6,9):sessions+=1
            s.update(sessions=str(sessions),reconnects=str(sessions-1))
        with self.assertRaisesRegex(RuntimeError,"Too many reconnects"):self.run_case(records)

    def test_reset_and_frozen_display_are_fatal(self):
        records=self.normal();records[2][1]["uptime_ms"]="0"
        with self.assertRaisesRegex(RuntimeError,"Runtime reset"):self.run_case(records)
        records=self.normal()
        for i,s in records:s["frames"]="1003"
        with self.assertRaisesRegex(RuntimeError,"Display frames stopped"):self.run_case(records)

    def test_memory_or_frame_failure_is_fatal(self):
        for field,value in (("heap_fail","1"),("frame_too_large","1"),("sdram_free","1000")):
            records=self.normal();records[2][1][field]=value
            with self.assertRaises(RuntimeError):self.run_case(records)

    def test_missing_revalidation_and_unfinished_recovery_are_fatal(self):
        with self.assertRaisesRegex(RuntimeError,"revalidation was not observed"):self.run_case(self.normal(),periodic=True)
        records=self.normal()
        for i,s in records:
            if i>=8:s.update(sdk_link="0",registered="0",last_close="control_reset")
        with self.assertRaisesRegex(RuntimeError,"ended before session recovery"):self.run_case(records)


if __name__=="__main__":unittest.main()
