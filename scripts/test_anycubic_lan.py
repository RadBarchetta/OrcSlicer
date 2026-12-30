from contextlib import redirect_stderr
from io import BytesIO, StringIO
from pathlib import Path
import time
from unittest import TestCase, main
from unittest.mock import Mock


resource = Path(__file__).resolve().parents[1] / "resources" / "anycubic_cloud" / "device_controls.py"
scope = {"api": {}}
exec(compile(resource.read_text(encoding="utf-8"), str(resource), "exec"), scope)


class TestKobraLan(TestCase):
    def test_connection_is_limited_to_private_addresses(self):
        address = scope["lan_address"]
        self.assertEqual(address("192.168.4.23"), "192.168.4.23")
        for value in ("127.0.0.1", "169.254.169.254", "8.8.8.8", "192.168.4.23:9883",
                      "https://192.168.4.23", "192.168.4.23.example.com"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                address(value)

    def test_limits_and_envelope_for_temperature_commands(self):
        printer = scope["KobraLan"]("192.168.4.23")
        printer.command = Mock(return_value=True)
        printer.snapshot = Mock(return_value={"readings": {"target_chamber_temp": 65}})
        self.assertTrue(printer.set_control("temperature", "chamber", 65))
        printer.command.assert_called_once_with("tempature", "set", {
            "type": 0, "target_nozzle_temp": 0, "target_hotbed_temp": 0,
            "target_chamber_temp": 65,
        })
        for value in (True, -1, 66, 40.5):
            with self.subTest(value=value), self.assertRaises(ValueError):
                printer.set_control("temperature", "chamber", value)
        self.assertEqual(printer.command.call_count, 1)

    def test_lan_uses_the_shared_status_fields(self):
        status = scope["lan_status"]({
            "model": "Anycubic Kobra S1 Max", "state": "printing",
            "readings": {"curr_nozzle_temp": 215, "curr_chamber_temp": 29, "target_chamber_temp": 0},
            "job": {"active": True, "paused": False, "metrics": {"layer": 3, "total_layers": 25}},
        })
        self.assertEqual(status["type"], "status")
        self.assertEqual(status["transport"], "lan")
        self.assertEqual(status["temps"]["nozzle"], 215)
        self.assertEqual(status["control_telemetry"]["curr_chamber_temp"], 29)
        self.assertEqual(status["print"]["total_layers"], 25)
        self.assertTrue(status["job"]["can_pause"])
        self.assertFalse(status["job"]["can_resume"])
        self.assertFalse(scope["lan_status"]()["printer"]["online"])

    def test_lan_motion_checks_idle_state_and_z_travel(self):
        printer = scope["KobraLan"]("192.168.4.23")
        printer.command = Mock(return_value=True)
        printer.reports["info"] = {"state": "printing"}
        printer.reports["axis"] = {"coordinates": {"x": 12, "y": 10, "z": 349}}
        with self.assertRaises(ValueError):
            printer.move({"axis": "z", "direction": "negative", "distance": 1})
        printer.reports["info"]["state"] = "free"
        with self.assertRaises(ValueError):
            printer.move({"axis": "z", "direction": "positive", "distance": 15})
        printer.command.assert_not_called()
        self.assertTrue(printer.move({"axis": "z", "direction": "negative", "distance": 1}))
        printer.command.assert_called_once_with("axis", "move", {"axis": 3, "move_type": 0, "distance": 1}, 20)

    def test_flv_camera_preserves_configuration_keyframes_and_signed_timestamps(self):
        def tag(kind, data, timestamp=0):
            return (bytes([kind]) + len(data).to_bytes(3, "big")
                    + (timestamp & 0xffffff).to_bytes(3, "big") + bytes([timestamp >> 24])
                    + bytes(3) + data + (11 + len(data)).to_bytes(4, "big"))

        config = bytes.fromhex("0164c028ffee00")
        sample = bytes.fromhex("0000000165")
        stream = BytesIO(
            b"FLV\x01\x01\x00\x00\x00\x09" + bytes(4) + tag(8, b"audio")
            + tag(9, b"\x17\x00" + bytes(3) + config)
            + tag(9, b"\x17\x01\xff\xff\xfe" + sample, 300)
        )
        packets = scope["flv_avc_packets"](stream)
        self.assertEqual(next(packets), ({"kind": "config", "codec": "avc1.64c028"}, config))
        self.assertEqual(next(packets), ({"kind": "frame", "key": True, "timestamp": 298000, "decode_timestamp": 300}, sample))
        with self.assertRaises(EOFError):
            next(packets)

    def test_direct_print_maps_black_petg_to_the_exact_slot(self):
        gcode = b'; paint_info = [{"paint_color":[0,0,0],"material_type":"PETG","paint_index":0}]\n'
        boxes = [{"index": 0, "slots": [
            {"index": 0, "material": "PETG", "color": [255, 255, 255]},
            {"index": 1, "material": "PETG", "color": [0, 0, 0]},
        ]}]
        route = scope["lan_print_mapping"](gcode, boxes)
        self.assertEqual(route["ams_box_mapping"][0]["ams_index"], 1)
        self.assertEqual(scope["lan_print_mapping"](gcode, []), {"use_ams": False})
        with self.assertRaises(ValueError):
            scope["lan_print_mapping"](b"G28", boxes)
        boxes[0]["slots"].append({"index": 2, "material": "PETG", "color": [0, 0, 0]})
        with self.assertRaises(ValueError):
            scope["lan_print_mapping"](gcode, boxes)

    def test_lan_preferences_survive_a_new_page_and_preserve_other_config(self):
        import json
        from types import SimpleNamespace

        stored = {"logged_in": True}

        def save(value):
            stored.update(json.loads(value))
            return True

        def page():
            return SimpleNamespace(get_config=lambda: json.dumps(stored), save_config=save)

        preferences = scope["lan_preferences"]
        preferences(page(), orc_lan_active=True)
        preferences(page(), orc_lan_host="192.168.4.23")
        self.assertEqual(preferences(page()), {
            "logged_in": True, "orc_lan_active": True, "orc_lan_host": "192.168.4.23",
        })
        preferences(page(), orc_lan_active=False)
        self.assertEqual(preferences(page())["orc_lan_host"], "192.168.4.23")

    def test_print_activity_preserves_firmware_stage_and_stage_progress(self):
        activity = scope["print_activity"]
        self.assertEqual(activity(True, False, {"state": "nozzle_purging", "print_status": 13,
                                                "progress": 100}),
                         {"activity": "Nozzle purging", "progress": 100})
        self.assertEqual(activity(True, False, {"state": "busy", "print_status": 6, "progress": "0"}),
                         {"activity": "Heating", "progress": 0})
        self.assertEqual(activity(True, True, {"state": "printing", "progress": 43.8}),
                         {"activity": "Paused", "progress": 44})
        self.assertEqual(activity(True, False, {"state": "updated"}, {"print_status": 31}),
                         {"activity": "Z-offset calibration"})
        self.assertEqual(activity(False, False, {"state": "finished", "progress": 100}), {})

    def job_api(self, **extra):
        def as_float(value):
            try:
                return float(value)
            except (TypeError, ValueError):
                return None

        def as_int(value):
            number = as_float(value)
            return None if number is None else int(number)

        return {"_as_float": as_float, "_as_int": as_int, "_find": lambda *_args: None, **extra}

    def lan_print(self, name, project, report=None, **extra):
        from unittest.mock import patch

        with patch.dict(scope, {"api": self.job_api(**extra)}):
            printer = scope["KobraLan"]("192.168.4.23")
            printer.discovery = {}
            printer.reports["info"] = {"state": "busy", "project": {"filename": name, "state": "printing", **project}}
            if report:
                printer.reports["print"] = report
            return scope["lan_status"](printer.snapshot())["print"]

    def test_print_report_fills_zeros_in_the_info_report(self):
        shown = self.lan_print("part.gcode", {"progress": 0, "curr_layer": 0, "total_layers": -1, "remain_time": 0},
                               {"progress": 29, "curr_layer": "179", "total_layers": 315, "print_time": 96,
                                "remain_time": 226, "supplies_usage": 5200})
        self.assertEqual({key: shown[key] for key in scope["PRINT_METRICS"]}, {
            "progress": 29, "layer": 179, "total_layers": 315, "remaining": 226, "elapsed": 96, "filament_mm": 5200})
        self.assertNotIn("remaining_estimated", shown)

    def test_reported_info_values_are_kept(self):
        shown = self.lan_print("part.gcode", {"progress": 62, "curr_layer": 10, "total_layers": 20,
                                              "print_time": 12, "remain_time": 7})
        self.assertEqual((shown["progress"], shown["layer"], shown["total_layers"], shown["remaining"]), (62, 10, 20, 7))

    def test_zero_counters_fall_back_to_the_sliced_file(self):
        name = "mount_plate(01)_PETG_0.3_8h21m.gcode"
        zeros = {"progress": 0, "curr_layer": 0, "total_layers": 0, "remain_time": 0}
        shown = self.lan_print(name, zeros)
        self.assertEqual((shown["progress"], shown["remaining"], shown["remaining_estimated"]), (0, 501, True))
        shown = self.lan_print(name, {**zeros, "print_time": 125}, _orc_sliced_layers={name: 200})
        self.assertEqual((shown["progress"], shown["layer"], shown["total_layers"]), (24, 48, 200))
        self.assertTrue(shown["layer_estimated"])
        self.assertIsNone(self.lan_print("part.gcode", zeros)["remaining"])

    def test_preparation_progress_is_not_print_progress(self):
        shown = self.lan_print("part_1h0m.gcode", {"state": "nozzle_purging", "progress": 100, "total_layers": 50})
        self.assertEqual((shown["progress"], shown["remaining"]), (100, 60))
        self.assertFalse(shown.get("layer"))

    def test_sliced_file_details(self):
        minutes = scope["sliced_minutes"]
        self.assertEqual(minutes("a_1d2h3m.gcode"), 1563)
        self.assertEqual(minutes("a_45m12s.gcode"), 45)
        self.assertIsNone(minutes("bracket_v2.gcode"))
        self.assertEqual(scope["sliced_layers"](b"; HEADER\n; total layer number: 315\nG28"), 315)
        self.assertEqual(scope["sliced_layers"](b"G28\n; total layers count = 42\n"), 42)
        self.assertIsNone(scope["sliced_layers"](b"G28"))

    def test_refresh_asks_for_print_progress_only_when_it_is_missing(self):
        from unittest.mock import patch

        for project, expected in ((None, False), ({"progress": 0}, True),
                                  ({"progress": 5, "total_layers": 9, "remain_time": 3}, False)):
            with self.subTest(project=project), patch.dict(scope, {"api": self.job_api()}):
                printer = scope["KobraLan"]("192.168.4.23")
                printer.publish = Mock()
                printer.reports["info"] = {"project": project}
                printer.collect = Mock()
                printer.refresh()
                self.assertEqual(("print", "query", {}) in [call.args for call in printer.publish.call_args_list], expected)

    def test_print_settings_report_keeps_earlier_progress(self):
        printer = scope["KobraLan"]("192.168.4.23")
        printer.enqueue({"type": "print", "code": 200, "data": {"progress": 29}})
        printer.enqueue({"type": "print", "code": 200, "data": {"settings": {"print_speed_mode": 2}}})
        printer.collect(0.05, lambda _report: False)
        self.assertEqual(printer.reports["print"]["progress"], 29)

    def test_startup_restores_saved_lan_target_without_a_device_page(self):
        import threading
        from types import SimpleNamespace
        from unittest.mock import patch

        page = SimpleNamespace(
            get_config=lambda: {"orc_lan_active": True, "orc_lan_host": "192.168.4.23"},
            post_message=Mock(), save_config=Mock(),
        )
        api = {"threading": SimpleNamespace(Event=threading.Event, Thread=Mock())}
        with patch.dict(scope, {"api": api, "dispatch_lan": Mock()}):
            scope["restore_lan_printer"](page)
            page.post_message.assert_called_once_with({"type": "schnitt_print_target", "lan": True})
            scope["dispatch_lan"].assert_called_once_with(
                page, {"type": "schnitt_device_info", "host": "192.168.4.23"})
            api["threading"].Thread.return_value.start.assert_called_once()

    def test_polls_pair_once_and_again_only_after_a_refused_session(self):
        from unittest.mock import patch

        info = {"ctrlType": "lan", "modelId": "20029", "token": "x" * 32, "cn": "A1",
                "ctrlInfoUrl": "http://192.168.4.23:18910/ctrl"}
        printer_type = scope["KobraLan"]
        with (patch.dict(scope, {"api": {}, "lan_json": lambda *_args: dict(info)}),
              patch.object(printer_type, "pair", side_effect=[{"user": 1}, {"user": 2}, {"user": 3}]) as pair,
              patch.object(printer_type, "connect") as connect):
            for _poll in range(3):
                printer_type("192.168.4.23").__enter__()
            self.assertEqual(pair.call_count, 1)
            connect.side_effect = [OSError, None]
            printer_type("192.168.4.23").__enter__()
            self.assertEqual(connect.call_args.args, ({"user": 2},))
            connect.side_effect = None
            info["cn"] = "B2"
            printer_type("192.168.4.23").__enter__()
            self.assertEqual(connect.call_args.args, ({"user": 3},))

    def test_pairing_uses_one_device_id_and_explains_a_refusal(self):
        import json
        import sys
        from types import SimpleNamespace
        from unittest.mock import patch
        from urllib.parse import parse_qs, urlsplit

        stored = {}
        page = SimpleNamespace(get_config=lambda: json.dumps(stored), post_message=Mock(),
                               save_config=lambda value: stored.update(json.loads(value)))
        paths = []

        def refuse(_host, path, _method):
            paths.append(path)
            return {"code": 19002}

        with patch.dict(sys.modules, {"pyaes": Mock()}), patch.dict(scope, {"lan_json": refuse}):
            for _restart in range(2):
                with patch.dict(scope, {"api": self.job_api()}):
                    scope["set_lan_mode"](page, True)
                    with self.assertRaisesRegex(ValueError, "list of LAN devices is full"):
                        scope["KobraLan"]("192.168.4.23").pair("x" * 32)
        ids = {parse_qs(urlsplit(path).query)["did"][0] for path in paths}
        self.assertEqual((len(paths), ids), (2, {stored["orc_lan_device_id"]}))

    def test_stuck_request_does_not_block_later_ones(self):
        from types import SimpleNamespace
        from unittest.mock import MagicMock, patch

        page, workers = SimpleNamespace(post_message=Mock()), []
        thread = lambda target, **_kwargs: SimpleNamespace(start=lambda: workers.append(target))
        clock = SimpleNamespace(monotonic=Mock(return_value=1000), strftime=lambda _format: "20:47:00")
        printer = MagicMock()
        printer.return_value.__exit__.return_value = False
        printer.return_value.__enter__.side_effect = ValueError("late")
        request = {"type": "schnitt_device_info", "host": "192.168.4.23"}
        with patch.dict(scope, {"api": {"threading": SimpleNamespace(Thread=thread, get_ident=lambda: 1)}, "time": clock, "KobraLan": printer}):
            scope["dispatch_lan"](page, request)
            clock.monotonic.return_value = 1030
            scope["dispatch_lan"](page, request)
            self.assertEqual((len(workers), page.post_message.call_args.args[0]["status"]), (1, "busy"))
            clock.monotonic.return_value = 1121
            scope["dispatch_lan"](page, request)
            self.assertEqual(len(workers), 2)
            # The stuck request returns after all, while the later one is still running.
            page.post_message.reset_mock()
            workers[0]()
            page.post_message.assert_not_called()
            self.assertTrue(scope["lan_busy"](page))
            workers[1]()
            self.assertFalse(scope["lan_busy"](page))

    def test_started_print_reports_the_filament_of_each_slot(self):
        from types import SimpleNamespace
        from unittest.mock import patch

        gcode = b"; filament used [mm] = 100.00, 0, 50.00\n; filament used [g] = 12.50, 0, 3.25\n; filament cost = 1\n"
        usage = scope["sliced_filament"](gcode)
        self.assertEqual(usage, [(12.5, 0.1), (0, 0), (3.25, 0.05)])
        self.assertEqual(scope["sliced_filament"](b"; filament used [g] = 2.5\n"), [(2.5, 0)])
        self.assertEqual(scope["sliced_filament"](b"G1 X1"), [])
        page = SimpleNamespace(post_message=Mock())
        mapping = {"use_ams": True, "ams_box_mapping": [{"paint_index": 0, "ams_index": 5}, {"paint_index": 2, "ams_index": 1}]}
        with patch.dict(scope, {"api": {"_orc_page": page}}):
            scope["announce_print"]("lan", "part.gcode", usage, mapping)
            self.assertEqual(page.post_message.call_args.args[0], {
                "type": "orc_print_started", "transport": "lan", "file": "part.gcode",
                "filaments": [{"slot": 5, "grams": 12.5, "meters": 0.1}, {"slot": 1, "grams": 3.25, "meters": 0.05}]})
            scope["announce_print"]("lan", "part.gcode", [(12.5, 4)], {"use_ams": False})
            self.assertEqual(page.post_message.call_args.args[0]["filaments"], [{"slot": -1, "grams": 12.5, "meters": 4}])
            # A print that runs must not be reported as failed.
            page.post_message.side_effect = RuntimeError("closed")
            with redirect_stderr(StringIO()):
                scope["announce_print"]("lan", "part.gcode", usage, mapping)

    def test_failed_update_says_why(self):
        from types import SimpleNamespace
        from unittest.mock import MagicMock, patch

        page = SimpleNamespace(post_message=Mock())
        run = lambda target, **_kwargs: SimpleNamespace(start=target)
        printer = MagicMock()
        printer.return_value.__exit__.return_value = False
        printer.return_value.__enter__.side_effect = ValueError("The printer refused LAN pairing (code 7).")
        with patch.dict(scope, {"api": {"threading": SimpleNamespace(Thread=run, get_ident=lambda: 1)}, "KobraLan": printer}), \
                redirect_stderr(StringIO()) as log:
            for _poll in range(2):
                scope["dispatch_lan"](page, {"type": "schnitt_device_info", "host": "192.168.4.23"})
        self.assertEqual(log.getvalue().count("refused LAN pairing"), 1)
        reply = page.post_message.call_args.args[0]
        self.assertEqual((reply["status"], reply["detail"]), ("failed", "The printer refused LAN pairing (code 7)."))
        self.assertFalse(scope["lan_busy"](page))

    def test_startup_keeps_cloud_mode_when_last_selected(self):
        from types import SimpleNamespace

        page = SimpleNamespace(
            get_config=lambda: {"orc_lan_active": False, "orc_lan_host": "192.168.4.23"},
            post_message=Mock(),
        )
        scope["restore_lan_printer"](page)
        page.post_message.assert_not_called()

    def test_stop_requires_a_current_job(self):
        printer = scope["KobraLan"]("192.168.4.23")
        printer.command = Mock()
        printer.reports["info"] = {"state": "free", "project": None}
        with self.assertRaises(ValueError):
            printer.job_action("stop")
        printer.command.assert_not_called()

    def lan_printer(self, info):
        """A printer that applies commands the way the reports describe them."""
        printer = scope["KobraLan"]("192.168.4.23")
        printer.discovery = {}
        printer.reports = {"info": info}

        def command(_kind, _action, data, timeout=5):
            info["print_speed_mode"] = data["settings"]["print_speed_mode"]
            return True

        printer.command = Mock(side_effect=command)
        return printer

    def test_print_speed_changes_only_during_a_print(self):
        from unittest.mock import patch

        with patch.dict(scope, {"api": self.job_api()}):
            printer = self.lan_printer({"state": "busy", "print_speed_mode": 2, "project": {"taskid": -1}})
            self.assertEqual(scope["lan_status"](printer.snapshot())["print"]["speed_mode"], 2)
            self.assertTrue(printer.set_speed(3))
            printer.command.assert_called_once_with(
                "print", "update", {"taskid": "-1", "settings": {"print_speed_mode": 3}})
            for project, report, expected in (({"task_id": 0}, {"taskid": "-1734"}, {"taskid": "-1734"}),
                                              ({"task_id": 0}, {}, {})):
                with self.subTest(project=project, report=report):
                    other = self.lan_printer({"state": "busy", "print_speed_mode": 2, "project": project})
                    other.reports["print"] = report
                    self.assertTrue(other.set_speed(3))
                    other.command.assert_called_once_with(
                        "print", "update", {**expected, "settings": {"print_speed_mode": 3}})
            for mode in (0, 4, True, "2"):
                with self.subTest(mode=mode), self.assertRaises(ValueError):
                    printer.set_speed(mode)
            printer.reports["info"] = {"state": "free", "project": None}
            with self.assertRaises(ValueError):
                printer.set_speed(1)
            self.assertEqual(printer.command.call_count, 1)

    def test_opening_device_reads_fans_nozzle_and_speed(self):
        from unittest.mock import patch

        printer = scope["KobraLan"]("192.168.4.23")
        printer.discovery = {}
        replies = {
            "info": {"state": "free", "print_speed_mode": 3, "project": None},
            "fan": {"fan_speed_pct": 0, "aux_fan_speed_pct": 20, "box_fan_level": 100},
            "tempature": {"curr_chamber_temp": 28, "target_hotbed_temp": 60, "target_chamber_temp": 0},
        }
        late = [{"type": "properties", "action": "read", "data": {
            "hardware_settings": {"value": [{"diameter": "0.6", "material": 2}]}}}]
        collect = printer.collect

        def answer(kind, _action, _data):
            if kind != "properties":
                printer.enqueue({"type": kind, "code": 200, "data": replies.get(kind, {})})

        def collect_late(timeout, complete):
            # The nozzle settings arrive after every other report.
            if "info" in printer.reports and late:
                printer.enqueue(late.pop())
            return collect(timeout, complete)

        printer.publish = Mock(side_effect=answer)
        printer.collect = collect_late
        def find(payloads, keys):
            return next((payload[key] for payload in payloads if payload for key in keys if key in payload), None)

        with patch.dict(scope, {"api": self.job_api(_find=find)}):
            printer.refresh()
            snapshot = printer.snapshot()
        self.assertEqual(snapshot["nozzle"], {"diameter": 0.6, "material": 2})
        self.assertEqual(snapshot["speed_mode"], 3)
        self.assertEqual(snapshot["readings"], {**replies["fan"], **replies["tempature"]})

    def test_running_print_keeps_details_that_a_poll_misses(self):
        from types import SimpleNamespace
        from unittest.mock import patch

        page = SimpleNamespace(get_config=lambda: "{}", save_config=Mock())
        clock = SimpleNamespace(time=Mock())

        def poll(at, name="part.gcode", activity="Printing", **metrics):
            clock.time.return_value = at
            job = {"id": -1, "name": name, "active": True, "activity": activity, "metrics": metrics}
            scope["track_last_print"](page, "192.168.4.23", job)
            shown = scope["lan_status"]({"job": job})["print"]
            return tuple(shown.get(key) for key in ("elapsed", "filament_mm", "layer", "total_layers"))

        with patch.dict(scope, {"api": self.job_api(), "time": clock}):
            self.assertEqual(poll(1000, elapsed=4, filament_mm=500, layer=7, total_layers=90), (4, 500, 7, 90))
            self.assertEqual(poll(1003), (4, 500, 7, 90))
            self.assertEqual(poll(1006, layer=8), (4, 500, 8, 90))
            self.assertEqual(poll(1100)[:2], (None, None))
            self.assertEqual(poll(1103, elapsed=6), (6, None, None, None))
            self.assertEqual(poll(1106, activity="Heating"), (None, None, None, None))
            self.assertEqual(poll(1109, name="next.gcode"), (None, None, None, None))

    def test_refresh_reads_the_rack(self):
        from unittest.mock import patch

        boxes = [{"id": 0, "status": 1, "slots": [{"index": 0, "type": "PLA", "color": [1, 2, 3]}]}]

        class Printer(scope["KobraLan"]):
            def publish(self, kind, action, _data):
                # The Kobra S1 Max (firmware 2.7.2.6) answers only "getInfo", with "reportInfo".
                if kind != "extfilbox":
                    data = {"info": {"state": "free"}, "multiColorBox": {"multi_color_box": self.boxes},
                            "properties": {"hardware_settings": {}}}.get(kind, {})
                    self.enqueue({"type": kind, "action": action, "code": 200, "data": data})
                elif action == "getInfo" and not self.boxes:
                    self.enqueue({"type": kind, "action": action, "state": "success", "code": 200, "data": {
                        "type": "PETG", "color": [4, 5, 6], "loaded": 0, "status_type": -1, "current_status": -1}})
                return "1"

            def next_report(self, timeout):
                if self.inbox.empty():
                    self.waited = True
                    return None
                return self.inbox.get_nowait()

        for connected, rack in ((boxes, None), ([], "PETG")):
            kobra = Printer("192.168.4.23")
            kobra.discovery, kobra.boxes, kobra.waited = {}, connected, False
            with patch.dict(scope, {"api": self.job_api()}):
                kobra.refresh()
                self.assertEqual(kobra.snapshot()["rack"].get("type"), rack)
            self.assertFalse(kobra.waited)

    def test_unknown_rack_material_reads_as_none(self):
        read = scope["rack_reading"]
        self.assertEqual(read({"type": "?", "color": [1, 2, 3]}), {"type": None, "color": [1, 2, 3]})
        self.assertEqual(read({"type": "PLA", "color": [1, 2, 3], "loaded": 0})["type"], "PLA")

    def test_slot_without_filament_reads_as_empty(self):
        slots = [{"index": 0, "type": "PLA", "color": [1, 2, 3], "edit_status": 1},
                 {"index": 1, "type": "PLA", "color": [1, 2, 3], "edit_status": 2}]
        boxes = scope["material_boxes"]({}, [{"id": 0, "status": 1, "slots": slots}])
        self.assertEqual(boxes[0]["slots"], [{"index": 0, "material": "PLA", "color": [1, 2, 3]},
                                             {"index": 1, "material": None, "color": None}])

    def test_slot_change_ends_when_the_printer_shows_it(self):
        from unittest.mock import patch

        class Printer(scope["KobraLan"]):
            sent, refusal, delay = None, None, 0

            def publish(self, kind, action, data):
                self.sent = [*(self.sent or []), (kind, action, data)]
                if action == "setInfo" and self.refusal:
                    self.enqueue({"type": kind, "action": action, "code": self.refusal, "msgid": "1"})
                elif kind == "multiColorBox" and action == "getInfo" and self.shows and not self.refusal:
                    # The change itself is never answered, as on the Kobra S1 Max.
                    self.enqueue({"type": kind, "action": action, "code": 200, "data": {"multi_color_box": [self.box(self.shows)]}})
                elif kind == "extfilbox" and action == "getInfo":
                    self.enqueue({"type": kind, "action": "reportInfo", "code": 200, "data": {"type": "PLA Silk", "color": [1, 2, 3]}})
                return "1"

            @staticmethod
            def box(material):
                return {"id": 0, "status": 1, "slots": [{"index": index, "type": material if index == 2 else "PLA",
                                                         "color": [1, 2, 3]} for index in range(4)]}

        def printer(**options):
            result = Printer("192.168.4.23")
            result.discovery, result.shows = {}, "PA6-CF"
            result.reports = {"info": {"state": "free"}, "multiColorBox": {"multi_color_box": [Printer.box("PLA")]}}
            for name, value in options.items():
                setattr(result, name, value)
            return result

        request = {"operation": "set_spool", "box": 0, "slot": 2, "material": "PA6-CF", "color": [1, 2, 3]}
        with patch.dict(scope, {"api": self.job_api()}):
            kobra = printer()
            started = time.monotonic()
            self.assertIs(kobra.material_action(request), True)
            self.assertLess(time.monotonic() - started, 0.5)
            self.assertEqual(kobra.sent[0], ("multiColorBox", "setInfo", {"multi_color_box": [
                {"id": 0, "slots": [{"index": 2, "color": [1, 2, 3], "type": "PA6-CF"}]}]}))
            self.assertEqual(kobra.snapshot()["material_boxes"][0]["slots"][2]["material"], "PA6-CF")

            with self.assertRaisesRegex(ValueError, "refused PA6-CF"):
                printer(refusal=10111).material_action(request)
            with patch.dict(scope, {"SLOT_CHANGE_TIMEOUT": 0.05}):
                self.assertIs(printer(shows="PLA").material_action(request), False)

            rack = {"operation": "rack_save", "material": "PLA Silk", "color": [1, 2, 3]}
            with self.assertRaisesRegex(ValueError, "no ACE"):
                printer().material_action(rack)
            alone = printer(reports={"info": {"state": "free"}, "multiColorBox": {"multi_color_box": []}})
            self.assertIs(alone.material_action(rack), True)
            self.assertEqual(alone.sent[0], ("extfilbox", "setInfo", {"type": "PLA Silk", "color": [1, 2, 3]}))
            self.assertEqual(alone.snapshot()["rack"]["type"], "PLA Silk")

    def test_sliced_types_match_the_names_of_the_ace(self):
        same = scope["same_material"]
        for sliced, slot in (("PLA", "PLA"), ("PLA", "PLA Silk"), ("PLA", "PLA+"), ("TPU", "TPU for ACE"), ("PA6-GF", "PA"),
                             ("PA6-CF", "PA6-CF")):
            self.assertTrue(same(sliced, slot), (sliced, slot))
        for sliced, slot in (("PLA", "PLA-CF"), ("PETG", "PLA"), ("PA6-CF", "PA"), ("PA", "PA6-CF"), ("PET-CF", "PETG"),
                             ("PLA", ""), (None, None)):
            self.assertFalse(same(sliced, slot), (sliced, slot))

        mapping = scope["lan_print_mapping"]
        gcode = b'; paint_info = [{"paint_index": 0, "paint_color": [1, 2, 3], "material_type": "PLA"}]\n'
        slots = [{"index": 0, "material": "PLA Silk", "color": [1, 2, 3]}, {"index": 1, "material": "PLA", "color": [1, 2, 3]}]
        # The same name is a better match than a variant.
        self.assertEqual(mapping(gcode, [{"index": 0, "slots": slots}])["ams_box_mapping"][0]["ams_index"], 1)
        self.assertEqual(mapping(gcode, [{"index": 0, "slots": slots[:1]}])["ams_box_mapping"][0]["ams_index"], 0)

    def test_color_change_report_does_not_empty_the_other_slots(self):
        printer = scope["KobraLan"]("192.168.4.23")
        slots = [{"index": index, "type": "PETG", "color": [index, 0, 0]} for index in range(4)]
        printer.enqueue({"type": "multiColorBox", "action": "getInfo", "code": 200, "data": {
            "multi_color_box": [{"id": 0, "loaded_slot": 2, "slots": slots}]}})
        printer.enqueue({"type": "multiColorBox", "action": "feedFilament", "code": 200, "data": {
            "multi_color_box": [{"id": 0, "slots": slots[2:3]}]}})
        printer.collect(0.05, lambda _report: False)
        self.assertEqual(len(printer.reports["multiColorBox"]["multi_color_box"][0]["slots"]), 4)

    def test_filament_adds_up_when_the_printer_restarts_its_counter(self):
        from types import SimpleNamespace
        from unittest.mock import patch

        page = SimpleNamespace(get_config=lambda: "{}", save_config=Mock())
        clock = SimpleNamespace(time=Mock(), strftime=lambda _format: "21:00:00")
        shown = []
        with patch.dict(scope, {"api": self.job_api(), "time": clock}), redirect_stderr(StringIO()) as log:
            # A retraction, a restart at a color change, a poll without the counter, then the restored total.
            for poll, reported in enumerate((900, 1000, 995, 40, None, 80, 1090, 1120, 10)):
                clock.time.return_value = 1000 + 3 * poll
                metrics = {} if reported is None else {"filament_mm": reported}
                job = {"id": -1, "name": "part.gcode", "active": True, "activity": "Printing", "metrics": metrics}
                scope["track_last_print"](page, "192.168.4.23", job)
                shown.append(scope["lan_status"]({"job": job})["print"]["filament_mm"])
        self.assertEqual(shown, [900, 1000, 1000, 1040, 1040, 1080, 1090, 1120, 1130])
        self.assertEqual(log.getvalue().count("filament counter went"), 3)

    def test_session_reads_reports_without_a_network_thread(self):
        import json
        from socket import socketpair
        from types import SimpleNamespace

        ours, theirs = socketpair()
        with ours, theirs:
            printer = scope["KobraLan"]("192.168.4.23")
            connection = SimpleNamespace(fileno=ours.fileno, pending=lambda: 0)
            printer.client = SimpleNamespace(
                socket=lambda: connection, want_write=lambda: False, loop_write=Mock(return_value=0),
                loop_read=lambda: printer.receive(ours.recv(4096)) or 0, loop_misc=Mock(return_value=0))
            theirs.sendall(json.dumps({"type": "info", "code": 200, "data": {"state": "free"}}).encode())
            self.assertIsNotNone(printer.collect(2, lambda report: report["type"] == "info"))
            self.assertTrue(printer.idle())
            self.assertIsNone(printer.collect(0.05, lambda _report: True))
            printer.client.loop_misc.return_value = 7
            with self.assertRaises(OSError):
                printer.collect(0.05, lambda _report: True)
            connection = None
            with self.assertRaises(OSError):
                printer.collect(0.05, lambda _report: True)

    def test_last_print_stays_until_the_next_one_starts(self):
        import json
        from types import SimpleNamespace
        from unittest.mock import patch

        stored = {}
        page = SimpleNamespace(get_config=lambda: json.dumps(stored), post_message=Mock(),
                               save_config=lambda value: stored.update(json.loads(value)))
        clock = SimpleNamespace(time=Mock(return_value=1000))

        def poll(at, active, **metrics):
            clock.time.return_value = at
            job = {"id": -1, "name": "part.gcode", "active": active, "metrics": metrics}
            scope["track_last_print"](page, "192.168.4.23", job)
            shown = scope["lan_status"]({"job": job})["print"]
            return shown.get("elapsed"), shown.get("filament_mm"), shown.get("last_print_partial")

        with patch.dict(scope, {"api": self.job_api(), "time": clock}):
            poll(1000, True, elapsed=40, filament_mm=5000)
            poll(1003, True, elapsed=41, filament_mm=5100)
            poll(1006, True)
            self.assertEqual(poll(1009, False), (41, 5100, False))
            self.assertEqual(poll(9000, False), (41, 5100, False))
            # An unreachable printer and a restart keep the values too.
            self.assertEqual(scope["lan_status"]()["print"]["elapsed"], 41)
            scope["api"].pop("_orc_lan_last_print")
            scope["set_lan_mode"](page, True)
            self.assertEqual(scope["api"]["_orc_lan_status"]["print"]["filament_mm"], 5100)
            # A new print starts from nothing, even with the same name and task ID.
            self.assertEqual(poll(9100, True), (None, None, None))
            self.assertEqual(poll(9103, False), (None, None, False))
            poll(9200, True, elapsed=2, filament_mm=100)
            self.assertEqual(poll(9900, False), (2, 100, True))

    def run_filament_sync(self, api, message, **page_fields):
        from types import SimpleNamespace
        from unittest.mock import patch

        page = SimpleNamespace(post_message=Mock(), get_config=lambda: "{}", **page_fields)
        # Runs the worker on the calling thread.
        run = lambda target, **_kwargs: SimpleNamespace(start=target)
        with patch.dict(scope["api"], {"threading": SimpleNamespace(Thread=run), **api}):
            scope["dispatch_filament_sync"](page, message)
        page.post_message.assert_called_once()
        return page, page.post_message.call_args.args[0]

    def test_filament_sync_reads_the_ace_slots_over_lan(self):
        from unittest.mock import patch

        mode = object()
        report = {"type": "multiColorBox", "action": "getInfo", "code": 200, "data": {"multi_color_box": [
            {"id": 0, "status": 1, "slots": [
                {"index": 0, "type": "PETG", "color": [0, 0, 0]},
                {"index": 1, "type": "", "color": [0, 0, 0]},
            ]},
        ]}}

        class Printer(scope["KobraLan"]):
            def __enter__(self):
                self.discovery = {"modelName": "Kobra S1 Max"}
                return self

            def __exit__(self, *_args):
                pass

            def publish(self, kind, action, data):
                assert (self.host, kind, action) == ("192.168.4.23", "multiColorBox", "getInfo")
                # A color change names only the slot in use.
                self.enqueue({"type": "multiColorBox", "action": "feedFilament", "code": 200, "data": {
                    "multi_color_box": [{"id": 0, "slots": [{"index": 1, "type": "PLA", "color": [1, 1, 1]}]}]}})
                self.enqueue(report)

        with patch.dict(scope, {"KobraLan": Printer}):
            page, reply = self.run_filament_sync(
                {"_orc_lan_mode": mode, "_orc_lan_target": (mode, "192.168.4.23")}, {"request": 7})
        self.assertEqual((reply["type"], reply["request"], reply["status"], reply["name"]),
                         ("schnitt_filament_slots", 7, "ok", "Kobra S1 Max"))
        self.assertEqual(reply["boxes"][0]["slots"], [
            {"index": 0, "material": "PETG", "color": [0, 0, 0]},
            {"index": 1, "material": "", "color": [0, 0, 0]},
        ])
        self.assertFalse(page._schnitt_lan_busy)

    def test_filament_sync_reports_why_no_slots_were_read(self):
        from unittest.mock import patch

        mode = object()
        _, reply = self.run_filament_sync({"_orc_lan_mode": mode}, {"request": 1})
        self.assertEqual(reply["status"], "select_kobra")
        for error, status in ((PermissionError(), "permission_required"), (OSError(), "offline"),
                              (ValueError(), "failed")):
            with self.subTest(status=status), patch.dict(scope, {"KobraLan": Mock(side_effect=error)}):
                page, reply = self.run_filament_sync(
                    {"_orc_lan_mode": mode, "_orc_lan_target": (mode, "192.168.4.23")}, {"request": 2})
                self.assertEqual(reply["status"], status)
                self.assertFalse(page._schnitt_lan_busy)

    def test_filament_sync_leaves_another_requests_busy_flag_alone(self):
        from types import SimpleNamespace
        from unittest.mock import patch

        clock = SimpleNamespace(monotonic=Mock(side_effect=[0, 5, 11]), sleep=Mock())
        with patch.dict(scope, {"time": clock}):
            page, reply = self.run_filament_sync({}, {"request": 3}, _schnitt_device_busy=True)
        self.assertEqual(reply["status"], "busy")
        self.assertTrue(page._schnitt_device_busy)

    def test_filament_sync_reads_the_ace_slots_from_the_cloud(self):
        from contextlib import nullcontext
        from types import SimpleNamespace
        from unittest.mock import patch

        state = SimpleNamespace(lock=nullcontext(), workbench_token="token", is_logged_in=lambda: True,
                                printer={"id": 5, "machine_type": 20029, "name": "Kobra"})
        api = {"STATE": state, "_as_int": lambda value: None if value is None else int(value)}
        detail = {"device_status": 1, "multi_color_box": [
            {"id": 0, "slots": [{"index": 0, "type": "PLA", "color": [255, 0, 0]}]}]}
        with patch.dict(scope, {"read_details": lambda *_args: detail, "read_live_boxes": Mock(side_effect=OSError)}):
            _, reply = self.run_filament_sync(api, {"request": 4})
            self.assertEqual((reply["status"], reply["name"]), ("ok", "Kobra"))
            self.assertEqual(reply["boxes"][0]["slots"][0]["material"], "PLA")
            detail["device_status"] = 2
            _, reply = self.run_filament_sync(api, {"request": 5})
            self.assertEqual(reply["status"], "offline")
            state.printer = {"id": 5, "model": "Kobra 3"}
            _, reply = self.run_filament_sync(api, {"request": 6})
            self.assertEqual(reply["status"], "select_kobra")


if __name__ == "__main__":
    main()
