import json
from pathlib import Path
import sys
import threading
from types import SimpleNamespace
from unittest import TestCase, main
from unittest.mock import MagicMock, Mock, patch


resources = Path(__file__).resolve().parents[1] / "resources" / "anycubic_cloud"
sys.path.insert(0, str(next((resources / "bundled").glob("paho_mqtt-*.whl"))))
NAME = "mount_plate(01)_PETG_0.3_8h21m.gcode"


def run(path, scope):
    exec(compile(path.read_text(encoding="utf-8"), str(path), "exec"), scope)
    return scope


class TestAnycubicCloud(TestCase):
    def setUp(self):
        with patch.dict(sys.modules, {"orca": MagicMock()}):
            self.api = run(resources / "bundled" / "anycubic_cloud_any.py",
                           {"__name__": "anycubic_cloud_any", "__file__": "anycubic_cloud_any.py"})
        self.api["get_printers"] = Mock(return_value=[
            {"id": 7, "print_totaltime": "101hour30min", "material_used": "3.2kg"}])
        self.scope = run(resources / "device_controls.py", {"api": self.api})
        self.scope["install_cloud_print_mapping"]()
        self.state = self.api["STATE"]
        self.state.printer = {"id": 7, "machine_type": 20029, "device_status": 1}
        self.state.workbench_token = "token"
        self.state.token_exp = self.api["_now"]() + 3600

    def status(self, report, project=None):
        self.state.mqtt_connected = True
        self.state.last_message_ts = self.api["_now"]()
        self.state.print_payload = {"state": "printing", "data": report}
        self.state.project = project
        return self.api["build_status"]()

    def details(self, http):
        self.api["_http_json"] = http
        page = SimpleNamespace(post_message=Mock())
        thread = lambda target, **_kwargs: SimpleNamespace(start=target)
        self.api["threading"] = SimpleNamespace(Thread=thread, Event=threading.Event)
        self.scope["install_lan_print_bridge"] = Mock()
        self.scope["dispatch"](page, {"type": "schnitt_device_info"})
        return page.post_message.call_args.args[0]

    def test_cloud_job_fills_zeros_in_the_live_report(self):
        shown = self.status(
            {"filename": NAME, "progress": 0, "curr_layer": 0, "total_layers": -1, "remain_time": 0},
            {"id": 5, "printer_id": 7, "print_status": 1, "progress": 10, "remain_time": 450, "print_time": 50,
             "settings": '{"curr_layer": 20, "total_layers": 200}'})["print"]
        self.assertEqual((shown["progress"], shown["layer"], shown["total_layers"], shown["remaining"]),
                         (10, 20, 200, 450))

    def test_job_stays_active_at_one_percent(self):
        status = self.status({"filename": NAME, "progress": 1})
        self.assertTrue(status["printing"])
        self.assertEqual(status["print"]["progress"], 1)

    def test_leveling_and_feeding_phases_belong_to_the_active_job(self):
        find = self.api["find_active_project"]
        for code, active in ((9, True), (22, True), (2, False), (3, False)):
            with self.subTest(code=code):
                self.assertEqual(find([{"printer_id": 7, "print_status": code}], 7) is not None, active)

    def test_started_cloud_print_reports_its_filament(self):
        page = SimpleNamespace(post_message=Mock())
        self.api["_orc_page"] = page
        self.api["_upload_gcode_common"] = Mock(return_value={"file_id": 31, "name": NAME, "size": 9})
        self.api["upload_gcode_bytes"](b"; filament used [mm] = 1300, 2100\n; filament used [g] = 4.00, 6.50\n", NAME)
        self.state.printer["model"] = "Anycubic Kobra S1 Max"
        slots = [{"index": index, "type": "PLA", "color": [index, 0, 0]} for index in range(4)]
        paints = [{"paint_index": index, "paint_color": [3 - index, 0, 0], "material_type": "PLA", "filament_used": 1}
                  for index in range(2)]

        def http(_method, path, *_args, **_kwargs):
            if "printer/info" in path:
                return {"code": 1, "data": {"id": 7, "device_status": 1,
                                            "multi_color_box": [{"id": 0, "status": 1, "slots": slots}]}}
            if path == "/work/index/files":
                return {"data": [{"id": 31, "gcode_id": 5}]}
            if "infoFdm" in path:
                return {"data": {"file_id": 31, "slice_param": {"paint_infos": paints}}}
            return {"code": 1}

        self.api["_http_json"] = http
        self.api["select_printer_by_id"] = lambda _id: self.state.printer
        self.assertEqual(self.api["start_print"](31, 7)[0], True)
        self.assertEqual(page.post_message.call_args.args[0]["filaments"],
                         [{"slot": 3, "grams": 4.0, "meters": 1.3}, {"slot": 2, "grams": 6.5, "meters": 2.1}])

    def test_refused_ace_order_does_not_hide_the_totals(self):
        def http(_method, path, *_args, **_kwargs):
            if "printer/info" in path:
                return {"code": 1, "data": {"id": 7, "device_status": 1, "base": {
                    "print_count": "40", "print_totaltime": "101hour30min", "material_used": "3.2kg"}}}
            raise RuntimeError("HTTP 400")

        self.scope["request_chamber_temperature"] = Mock()
        self.state.mqtt_service = MagicMock()
        self.state.mqtt_service._topic.return_value = "printer/#"
        self.state.mqtt_connected = True
        result = self.details(http)
        self.assertEqual((result["status"], result["print_hours"], result["filament_kg"], result["print_count"]),
                         ("ok", 101.5, 3.2, 40))

    def test_printer_list_supplies_totals_when_details_fail(self):
        self.api["get_printers"]()
        result = self.details(Mock(side_effect=RuntimeError("HTTP 500")))
        self.assertEqual((result["status"], result["print_hours"], result["filament_kg"]), ("failed", 101.5, 3.2))

    def order(self, reply, **message):
        """Send one Device command to a printer whose live reports come from reply."""
        sent, callbacks = [], {}
        service = self.state.mqtt_service = MagicMock()
        service._topic.return_value = "printer/#"
        service.client.message_callback_add.side_effect = callbacks.__setitem__
        self.state.mqtt_connected = True

        def http(_method, path, body=None, **_kwargs):
            if "printer/info" in path:
                return {"code": 1, "data": {"id": 7, "device_status": 1, "is_printing": 1}}
            if "sendOrder" not in path:
                return {"code": 0}
            sent.append(body)
            topic, data = reply(body) or (None, None)
            if topic:
                payload = json.dumps({"code": 200, "data": data})
                callbacks["printer/" + topic + "/#"](None, None, SimpleNamespace(payload=payload, retain=False))
            return {"code": 1}

        self.api["_http_json"] = http
        page = SimpleNamespace(post_message=Mock())
        event = lambda: SimpleNamespace(set=lambda: flags.append(1), wait=lambda _timeout: bool(flags and flags.pop()))
        flags = []
        self.api["threading"] = SimpleNamespace(
            Thread=lambda target, **_kwargs: SimpleNamespace(start=target), Event=event)
        self.scope["install_lan_print_bridge"] = Mock()
        self.scope["dispatch"](page, {"printer_id": 7, **message})
        return page.post_message.call_args.args[0], sent

    def test_cloud_slot_change_ends_when_the_printer_shows_it(self):
        box = {"id": 0, "slots": [{"index": 1, "type": "PLA Silk", "color": [1, 2, 3]}]}
        shown = {"id": 0, "status": 1, "slots": [{"index": 1, "type": "PLA", "color": [1, 2, 3]}]}
        changed = {**shown, "slots": box["slots"]}
        self.api["_http_json"] = Mock(return_value={"code": 1})
        self.api["_print_in_progress"] = Mock(return_value=False)
        change = self.scope["slot_change"]({"operation": "set_spool", "box": 0, "slot": 1, "material": "PLA Silk", "color": [1, 2, 3]})
        self.scope.update(read_details=Mock(return_value={}), motion_idle=Mock(return_value=True),
                          time=SimpleNamespace(monotonic=self.scope["time"].monotonic, sleep=Mock()))

        def result(*reports):
            self.scope["read_live_boxes"] = Mock(side_effect=reports)
            return self.scope["operate_ace"](self.state, self.state.printer, "token", 1211, box, change)

        self.assertEqual(result([shown], [shown], None, [changed]), "ace_slot_set")
        self.scope["SLOT_CHANGE_TIMEOUT"] = -1
        self.assertEqual(result([shown]), "ace_requested")

    def test_cloud_reads_the_rack_when_no_ace_is_connected(self):
        rack = {"type": "PETG", "color": [4, 5, 6], "loaded": 0}
        for boxes, expected in (([], "PETG"), ([{"id": 0, "status": 1, "slots": [{"index": 0, "type": "PLA"}]}], None)):
            callbacks, orders = {}, []
            service = self.state.mqtt_service = MagicMock()
            service._topic.return_value = "printer/#"
            service.client.message_callback_add.side_effect = callbacks.__setitem__
            self.state.mqtt_connected = True

            def http(_method, path, body=None, **_kwargs):
                if "printer/info" in path:
                    return {"code": 1, "data": {"id": 7, "device_status": 1, "external_shelves": {"type": None, "color": None}}}
                order = (body or {}).get("order_id")
                orders.append(order)
                answer = {1206: ("multiColorBox", "getInfo", {"multi_color_box": boxes}), 1230: ("extfilbox", "reportInfo", rack)}.get(order)
                if answer:
                    kind, action, data = answer
                    payload = json.dumps({"action": action, "state": "success", "code": 200, "data": data})
                    callbacks["printer/" + kind + "/#"](None, None, SimpleNamespace(payload=payload, retain=False))
                return {"code": 1}

            self.scope.update(request_chamber_temperature=Mock(), request_fan_speeds=Mock())
            result = self.details(http)
            self.assertEqual((result["status"], result["rack"]["type"], 1230 in orders), ("ok", expected, not boxes))

    def test_print_speed_goes_to_the_active_job(self):
        self.api["get_projects"] = Mock(return_value=[{"id": 5, "printer_id": 7, "print_status": 1}])
        result, sent = self.order(lambda body: ("print", {"settings": body["data"]["settings"]}),
                                  type="schnitt_device_speed", mode=3)
        self.assertEqual((result["status"], result["mode"]), ("speed_state", 3))
        self.assertEqual(sent, [{"order_id": 6, "printer_id": 7, "project_id": 5,
                                 "data": {"taskid": "5", "settings": {"print_speed_mode": 3}}}])
        result, _ = self.order(lambda _body: None, type="schnitt_device_speed", mode=1)
        self.assertEqual(result["status"], "speed_unconfirmed")
        self.api["get_projects"].return_value = []
        result, sent = self.order(lambda _body: None, type="schnitt_device_speed", mode=1)
        self.assertEqual((result["status"], sent), ("speed_no_job", []))
        self.assertEqual(self.status({"settings": {"print_speed_mode": 1}, "progress": 4})["print"]["speed_mode"], 1)

    def test_opening_device_reads_fans_nozzle_and_speed(self):
        project = {"id": 5, "printer_id": 7, "print_status": 1}
        callbacks = {}
        service = MagicMock()
        service._topic.return_value = "printer/#"
        service._on_message = lambda *args: self.api["MqttService"]._on_message(service, *args)
        service.client.message_callback_add.side_effect = callbacks.__setitem__
        self.state.mqtt_service = service
        hardware = {"value": [{"diameter": "0.6", "material": 2}]}
        properties_work = True

        def http(_method, path, body=None, **_kwargs):
            if "printer/info" in path:
                return {"code": 1, "data": {"id": 7, "device_status": 1}}
            if "properties/query" in path:
                self.assertEqual(body, {"printer_id": 7, "properties": []})
                return {"code": 1, "data": {"hardware_settings": hardware}} if properties_work else {"code": 0}
            if "printer/home" in path:
                return {"code": 1, "data": {"printer": {"hardware_profile": hardware}}}
            if "project/info?id=5" in path:
                return {"code": 1, "data": {"print_speed_mode": 3}}
            if body == {"order_id": 1241, "printer_id": 7}:
                for topic, report in (
                        ("fan", {"action": "query", "data": {
                            "fan_speed_pct": 0, "aux_fan_speed_pct": 20, "box_fan_level": 100}}),
                        ("tempature", {"action": "auto", "data": {
                            "curr_chamber_temp": 28, "target_hotbed_temp": 60, "target_chamber_temp": 0}})):
                    callbacks["printer/fan/#"](None, None, SimpleNamespace(
                        topic=f"printer/{topic}/report", retain=False,
                        payload=json.dumps({"type": topic, "code": 200, **report})))
                return {"code": 1}
            raise RuntimeError("HTTP 400")

        self.status({"filename": NAME}, project)
        self.scope["request_chamber_temperature"] = Mock()
        result = self.details(http)
        self.assertEqual((result["status"], result["nozzle"]), ("ok", {"diameter": 0.6, "material": 2}))
        shown = self.status({"filename": NAME}, project)
        self.assertEqual(shown["control_telemetry"], {
            "fan_speed_pct": 0, "aux_fan_speed_pct": 20, "box_fan_level": 100,
            "curr_chamber_temp": 28, "target_hotbed_temp": 60, "target_chamber_temp": 0})
        self.assertEqual(shown["print"]["speed_mode"], 3)
        self.assertIsNone(self.status({"filename": NAME}, {**project, "id": 6})["print"]["speed_mode"])
        # Without a properties answer, the printer home supplies the nozzle.
        properties_work = False
        self.api.pop("_orc_cloud_properties")
        self.assertEqual(self.details(http)["nozzle"], {"diameter": 0.6, "material": 2})


if __name__ == "__main__":
    main()
