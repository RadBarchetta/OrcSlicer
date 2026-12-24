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

    def test_nozzle_setting_is_written_and_confirmed(self):
        installed = {"diameter": "0.4", "material": 1}

        def reply(body):
            if body["order_id"] == 1253:
                installed.update(body["data"]["hardware_settings"])
                return None
            return "properties", {"hardware_settings": [installed], "head_channel_count": 1}

        result, sent = self.order(reply, type="schnitt_device_nozzle", diameter=0.6, material=2)
        self.assertEqual((result["status"], result["nozzle"]), ("nozzle_state", {"diameter": 0.6, "material": 2}))
        self.assertEqual(sent[1], {"order_id": 1253, "printer_id": 7, "data": {
            "hardware_settings": {"diameter": "0.6", "material": 2}, "head_channel_count": 1}})
        result, sent = self.order(reply, type="schnitt_device_nozzle", diameter=0.25, material=2)
        self.assertEqual((result["status"], sent), ("invalid_nozzle", []))


if __name__ == "__main__":
    main()
