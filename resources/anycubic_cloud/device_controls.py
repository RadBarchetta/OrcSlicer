"""Kobra S1 Max Device controls, LAN transport, and direct-print bridge."""

import json
from math import inf, isfinite
import re
import time


def cloud_print_mapping(file_id, boxes, token):
    gcode_id = None
    for attempt in range(7):
        reply = api["_http_json"]("POST", "/work/index/files",
                                 {"page": 1, "limit": 30, "printable": 1, "machine_type": 0},
                                 token=token, timeout=6)
        for entry in box_entries(reply.get("data")):
            if isinstance(entry, dict) and api["_as_int"](entry.get("id")) == int(file_id):
                gcode_id = api["_as_int"](entry.get("gcode_id"))
                break
        if gcode_id:
            break
        if attempt < 6:
            time.sleep(2)
    if not gcode_id:
        raise ValueError("Anycubic Cloud did not finish parsing the print file.")

    if not boxes:
        return None
    reply = api["_http_json"]("GET", f"/work/gcode/infoFdm?id={gcode_id}", token=token, timeout=6)
    detail = reply.get("data") or {}
    if api["_as_int"](detail.get("file_id")) != int(file_id):
        raise ValueError("Anycubic Cloud returned details for a different print file.")
    params = detail.get("slice_param") or {}
    if isinstance(params, str):
        params = json.loads(params)
    paints = params.get("paint_infos")
    if not paints:
        raise ValueError("Anycubic Cloud found no filament information. Re-slice the plate and try again.")

    mapping = []
    for paint in paints:
        color = paint.get("paint_color")
        material = paint.get("material_type")
        if not isinstance(color, list) or len(color) != 3 or not material:
            raise ValueError("The print file contains incomplete filament information.")
        candidates = []
        for box_index, box in boxes:
            for slot in box["slots"]:
                actual = slot.get("color")
                index = slot.get("index")
                if (slot.get("edit_status") != 2 and same_material(material, slot.get("type"))
                        and type(index) is int and 0 <= index < 4
                        and isinstance(actual, list) and len(actual) == 3
                        and all(type(channel) is int for channel in actual + color)
                        and max(abs(a - b) for a, b in zip(actual, color)) <= 48):
                    candidates.append((box_index * 4 + index, actual, slot["type"] == material))
        exact = [slot for slot in candidates if slot[1] == color]
        matches = exact or candidates
        matches = [slot for slot in matches if slot[2]] or matches
        if len(matches) != 1:
            raise ValueError(f"Set the sliced {material} filament color to uniquely match a loaded ACE slot.")
        index, actual, _same_name = matches[0]
        mapping.append({"ams_index": index, "ams_color": actual, "paint_color": actual,
                        "paint_index": paint["paint_index"], "material_type": material,
                        "filament_used": paint["filament_used"]})
    return {"use_ams": True, "ams_box_mapping": mapping}


PRINT_ACTIVITIES = {
    1: "Printing", 2: "Completed", 3: "Failed", 4: "Downloading", 5: "Checking",
    6: "Heating", 7: "Slicing", 9: "Auto leveling", 10: "Vibration calibration",
    11: "Flow calibration", 12: "Drying", 13: "Foreign object detection",
    14: "Downloading", 15: "Checking", 16: "Bed heating", 17: "Bed cooling",
    18: "Bed cooling complete", 19: "Nozzle heating", 20: "Nozzle cooling",
    21: "Nozzle cooling complete", 22: "Feeding filament from ACE",
    23: "Feeding filament from Rack", 24: "Filament cutting",
    25: "Retracting filament from ACE", 26: "Retracting filament from Rack",
    27: "Nozzle purging", 28: "Auto refill", 29: "Frequency sweeping",
    30: "Nozzle wiping", 31: "Z-offset calibration",
}
PRINT_STATES = {
    **{name.lower().replace(" ", "_"): name for name in PRINT_ACTIVITIES.values()},
    "preheating": "Heating", "hotbed_heating": "Bed heating", "hotbed_cooling": "Bed cooling",
    "hotbed_cooling_off": "Bed cooling complete", "nozzle_cooling_off": "Nozzle cooling complete",
    "vibrating": "Vibration calibration", "flow_calibrating": "Flow calibration",
    "z_offset_calibrating": "Z-offset calibration", "ace_filament_feeding": "Feeding filament from ACE",
    "extfilbox_filament_feeding": "Feeding filament from Rack",
    "ace_filament_unfeeding": "Retracting filament from ACE",
    "extfilbox_filament_unfeeding": "Retracting filament from Rack",
    "finished": "Completed", "success": "Completed", "paused": "Paused", "pause": "Paused",
    "stopped": "Stopped", "stoped": "Stopped", "canceled": "Canceled", "cancelled": "Canceled",
    "recovering": "Recovering", "resuming": "Resuming",
}


def print_activity(active, paused, *reports):
    if not active:
        return {}
    label = "Paused" if paused else None
    progress = None
    for report in reports:
        if not isinstance(report, dict):
            continue
        if label is None:
            state = str(report.get("state") or "").strip().lower()
            label = PRINT_STATES.get(state)
            if label is None:
                code = str(report.get("print_status") or "")
                if code.isdecimal():
                    label = PRINT_ACTIVITIES.get(int(code))
            if label is None and state and state not in ("busy", "free", "idle", "done", "updated", "none"):
                label = state.replace("_", " ").capitalize()
        if progress is None:
            raw = report.get("progress")
            if type(raw) in (int, float, str):
                try:
                    candidate = float(str(raw).rstrip("%"))
                    if isfinite(candidate) and 0 <= candidate <= 100:
                        progress = int(candidate + 0.5)
                except ValueError:
                    pass
    return {"activity": label or "Printing",
            **({"progress": progress} if progress is not None else {})}


PRINT_METRICS = {
    "progress": ("progress",),
    "layer": ("curr_layer", "current_layer"),
    "total_layers": ("total_layers", "total_layer"),
    "remaining": ("remain_time",),
    "elapsed": ("print_time",),
    "filament_mm": ("supplies_usage",),
}


def print_metrics(*reports):
    """Take each metric from the first report with a value. Firmware sends 0 or -1 for unknown."""
    metrics = {}
    for metric, fields in PRINT_METRICS.items():
        for value in (report.get(field) for report in reports if isinstance(report, dict) for field in fields):
            value = api["_as_float"](value)
            if value is not None and isfinite(value) and value > 0:
                metrics[metric] = int(value) if metric in ("layer", "total_layers") else value
                break
    return metrics


PRINT_SPEED_MODES = (1, 2, 3)


def print_speed_mode(*reports):
    """Read the printer's speed mode: 1 is Silent, 2 is Standard and 3 is Sport."""
    for report in reports:
        if isinstance(report, dict):
            for source in (report.get("settings"), report):
                mode = api["_as_int"](source.get("print_speed_mode")) if isinstance(source, dict) else None
                if mode in PRINT_SPEED_MODES:
                    return mode
    return None


def reported_property(properties, name):
    value = properties.get(name) if isinstance(properties, dict) else None
    return value["value"] if isinstance(value, dict) and "value" in value else value


def reported_nozzle(properties):
    """Read the nozzle that the printer's own settings say is installed."""
    value = reported_property(properties, "hardware_settings")
    if isinstance(value, list):
        value = value[0] if value else None
    if not isinstance(value, dict):
        return None
    diameter, material = api["_as_float"](value.get("diameter")), api["_as_int"](value.get("material"))
    if diameter is None or not isfinite(diameter) or diameter <= 0:
        return None
    return {"diameter": diameter, "material": material}


def sliced_minutes(filename):
    """Read the print time that the default file name format puts at the end of the name."""
    match = re.search(r"_(?=\d)(?:(\d+)d)?(?:(\d+)h)?(?:(\d+)m)?(?:\d+s)?\.gcode$", str(filename or ""), re.I)
    if not match:
        return None
    days, hours, minutes = (int(value or 0) for value in match.groups())
    return days * 1440 + hours * 60 + minutes or None


def sliced_layers(data):
    match = re.search(rb"(?m)^; total (?:layer number:|layers count =) *(\d+)", data)
    return int(match[1]) if match else None


def sliced_filament(data):
    """Read the grams and meters that the slicer expects each filament of the plate to use."""
    def used(marker):
        start = data.rfind(marker)
        if start < 0:
            return []
        try:
            return [float(value) for value in data[start + len(marker):start + 4096].splitlines()[0].split(b",")]
        except ValueError:
            return []

    grams = used(b"; filament used [g] =")
    millimeters = used(b"; filament used [mm] =")
    if len(millimeters) != len(grams):
        millimeters = [0] * len(grams)
    return [(weight, length / 1000) for weight, length in zip(grams, millimeters)]


def announce_print(transport, name, usage, mapping):
    """Tell the filament inventory which ACE slots a started print takes its filament from."""
    page = api.get("_orc_page")
    if page is None or not usage:
        return
    try:
        slots = {}
        if mapping and mapping.get("use_ams"):
            slots = {entry["paint_index"]: entry["ams_index"] for entry in mapping["ams_box_mapping"]}
        page.post_message({"type": "orc_print_started", "transport": transport, "file": name,
                           "filaments": [{"slot": slots.get(index, -1), "grams": grams, "meters": meters}
                                         for index, (grams, meters) in enumerate(usage) if grams > 0]})
    except Exception as error:
        # The print is already running, so this must not report it as failed.
        import sys

        print("Kobra: the filament of the print is not counted.", type(error).__name__, error, file=sys.stderr)


def fill_print_gaps(job, metrics):
    """Replace missing or zero readings of an active job, marking the ones that are estimates."""
    for metric, value in metrics.items():
        # A preparation phase can report 100% before the job starts printing.
        if not job.get(metric) and (metric != "progress" or value < 100):
            job[metric] = round(value) if metric == "progress" else value
    if not job.get("total_layers"):
        job["total_layers"] = api.get("_orc_sliced_layers", {}).get(job.get("file"))

    printing = job.get("activity") in ("Printing", "Paused")
    elapsed = job.get("elapsed") or 0
    planned = sliced_minutes(job.get("file"))
    if printing and not job.get("progress") and elapsed:
        total = elapsed + job["remaining"] if job.get("remaining") else planned
        if total:
            job["progress"] = min(99, int(elapsed * 100 / total))
    progress = (job.get("progress") or 0) if printing else 0
    if not job.get("remaining") and progress < 100:
        job["remaining"] = None
        if elapsed and progress:
            job["remaining"] = elapsed * (100 - progress) / progress
        elif planned and planned > elapsed:
            job["remaining"] = planned * (100 - progress) / 100 if progress else planned - elapsed
        job["remaining_estimated"] = job["remaining"] is not None
    if not job.get("layer") and job.get("total_layers") and progress:
        job["layer"] = max(1, round(job["total_layers"] * progress / 100))
        job["layer_estimated"] = True


def install_cloud_print_mapping():
    if api.get("_orc_cloud_print_mapping"):
        return
    original_start = api.get("start_print")
    original_body = api.get("_start_print_body")
    if not callable(original_start) or not callable(original_body):
        return
    pending = api["threading"].local()

    def build_body(file_id, printer_id):
        body = original_body(file_id, printer_id)
        if getattr(pending, "target", None) == (int(file_id), int(printer_id)):
            body["ams_info"] = pending.mapping
        return body

    def start(file_id, printer_id=None):
        state = api["STATE"]
        with state.lock:
            printer = dict(state.printer or {})
            token = state.workbench_token
        target = api["_as_int"](printer_id or printer.get("id"))
        if (not target or target != api["_as_int"](printer.get("id")) or not token
                or "Kobra S1 Max" not in str(printer.get("model") or printer.get("name") or "")):
            return original_start(file_id, printer_id)
        try:
            detail = read_details(target, token)
            if detail is None or api["_as_int"](detail.get("device_status")) != 1:
                return False, "Could not refresh the Kobra before starting the print."
            reported = [box for box in box_entries(detail.get("multi_color_box"))
                        if isinstance(box, dict) and box.get("id") != -1]
            boxes = [(index, box) for index, box in enumerate(reported) if connected_ace(box)]
            pending.mapping = cloud_print_mapping(file_id, boxes, token)
            pending.target = (int(file_id), target)
            started = original_start(file_id, target)
            sliced = api.get("_orc_uploaded_filament", {}).get(int(file_id))
            if started[0] and sliced:
                announce_print("cloud", *sliced, pending.mapping)
            return started
        except ValueError as exc:
            return False, str(exc)
        except Exception:
            return False, "Could not verify the Anycubic Cloud file and ACE slots."
        finally:
            pending.target = None
            pending.mapping = None

    original_upload_bytes = api.get("upload_gcode_bytes")

    def upload_gcode_bytes(data, name, on_progress=None):
        result = original_upload_bytes(data, name, on_progress)
        # Only the newest upload can be the one that is started next.
        api["_orc_uploaded_filament"] = {int(result["file_id"]): (result["name"], sliced_filament(bytes(data)))}
        return result

    if callable(original_upload_bytes):
        api["upload_gcode_bytes"] = upload_gcode_bytes

    # The cloud numbers each printing phase, including the leveling and feeding steps.
    api["ACTIVE_PROJECT_STATES"] = set(api["ACTIVE_PROJECT_STATES"]) | set(PRINT_ACTIVITIES) - {2, 3, 12}
    original_progress = api["_progress_percent"]
    original_printers = api["get_printers"]

    def progress_percent(payloads):
        # The plugin reads 1 as the fraction 1.0, which ends the job on screen at 1%.
        raw = api["_find"](payloads, ["progress", "print_progress", "percent", "percentage", "rate"])
        return 1.0 if api["_as_float"](raw) == 1 else original_progress(payloads)

    def get_printers():
        printers = original_printers()
        api["_orc_printer_list"] = {api["_as_int"](entry.get("id")): entry
                                    for entry in printers if isinstance(entry, dict)}
        return printers

    api["_progress_percent"] = progress_percent
    api["get_printers"] = get_printers
    api["_start_print_body"] = build_body
    api["start_print"] = start
    original_status = api["build_status"]
    from paho.mqtt.client import topic_matches_sub

    mqtt_service = api["MqttService"]
    original_mqtt_message = mqtt_service._on_message
    samples = {}

    def on_mqtt_message(service, client, userdata, message):
        original_mqtt_message(service, client, userdata, message)
        kind = next((kind for kind in ("tempature", "fan") if f"/{kind}/" in (message.topic or "")), None)
        if message.retain or kind is None:
            return
        try:
            report = json.loads(message.payload)
        except (ValueError, TypeError):
            return
        readings = reported_controls(report, kind)
        if not readings:
            return
        state = api["STATE"]
        with state.lock:
            printer = state.printer or {}
            topic = service._topic(printer)
            if state.mqtt_service is service and topic and topic_matches_sub(topic, message.topic):
                samples[kind] = (service, printer.get("id"), time.monotonic(), readings)

    def build_status():
        if api.get("_orc_lan_status") is not None:
            return api["_orc_lan_status"]
        status = original_status()
        state = api["STATE"]
        with state.lock:
            live = (state.status_payload, state.print_payload)
            printer = state.printer or {}
            project = state.project
            recent = list(samples.values())
            service = state.mqtt_service
        if status["mqtt"]["connected"] and not status["mqtt"]["stale"]:
            readings = control_telemetry(live)
            for source, printer_id, received, values in recent:
                if (source is service and printer_id == printer.get("id") and
                        time.monotonic() - received <= api["STALE_AFTER"]):
                    readings.update(values)
            status["control_telemetry"] = readings
        status["control_snapshot"] = control_telemetry((printer.get("parameter"), printer))
        job = status.get("job") or {}
        reports = []
        if status["mqtt"]["connected"] and not status["mqtt"]["stale"]:
            for payload in reversed(live):
                if isinstance(payload, dict):
                    report = payload.get("data")
                    if isinstance(report, dict):
                        report = dict(report)
                        if payload is live[1] and not report.get("state"):
                            report["state"] = payload.get("state")
                        reports.extend((report.get("project"), report))
                    elif payload is live[1]:
                        reports.append(payload)
        # A preparation phase can itself report 100%, before the job starts printing.
        phases = set(PRINT_ACTIVITIES.values()) - {"Printing", "Completed", "Failed"}
        preparing = next((label in phases for report in reports if isinstance(report, dict)
                          if (label := PRINT_STATES.get(str(report.get("state") or "").lower()))), False)
        status["print"]["speed_mode"] = (print_speed_mode(*reports, api["_project_settings"](project), project) or
                                         known_cloud_speed(project))
        status["print"].update(print_activity(job.get("active") or status.get("printing") or preparing,
                                              job.get("paused"), *reports, project, printer.get("project"),
                                              status["print"]))
        if status["print"].get("activity"):
            if not api["_project_active"](project):
                project = None
            fill_print_gaps(status["print"], print_metrics(*reports, project, api["_project_settings"](project)))
        return status

    mqtt_service._on_message = on_mqtt_message
    state = api["STATE"]
    with state.lock:
        service = state.mqtt_service
    if service is not None and service.client is not None:
        service.client.on_message = service._on_message
    api["build_status"] = build_status
    api["_orc_cloud_print_mapping"] = True


def box_entries(value):
    return [value] if isinstance(value, dict) else value if isinstance(value, list) else []


def connected_ace(box):
    return (isinstance(box, dict) and box.get("id") != -1 and box.get("status") != 0
            and isinstance(box.get("slots"), list) and bool(box["slots"]))


def rack_spool(detail, live_boxes):
    for box in (live_boxes or []) + box_entries(detail.get("multi_color_box")):
        if isinstance(box, dict) and box.get("id") == -1:
            slots = box.get("slots")
            if isinstance(slots, list) and slots and isinstance(slots[0], dict):
                return slots[0]
    shelf = detail.get("external_shelves")
    return shelf if isinstance(shelf, dict) else {}


def rack_reading(spool):
    """The material and color of the Rack. The printer names an unknown material "?"."""
    return {"type": None if spool.get("type") == "?" else spool.get("type"), "color": spool.get("color")}


def print_totals(base):
    duration = str(base.get("print_totaltime") or "").strip()
    hours_minutes = re.fullmatch(r"(\d+)hour(\d+)min", duration)
    if hours_minutes:
        hours, minutes = map(int, hours_minutes.groups())
        hours = hours + minutes / 60
    else:
        hours = float(duration) / 60 if re.fullmatch(r"\d+(?:\.\d+)?", duration) else None
    used = re.fullmatch(r"(\d+(?:\.\d+)?)\s*kg", str(base.get("material_used") or "").strip(), re.I)
    return hours, float(used[1]) if used else None


def lifetime_totals(printer_id, base=None):
    """Read lifetime totals, using the last printer list for any the details omit."""
    base = base or {}
    hours, kilograms = print_totals(base)
    listed_hours, listed_kilograms = print_totals(api.get("_orc_printer_list", {}).get(printer_id, {}))
    return {"print_count": api["_as_int"](base.get("print_count")),
            "print_hours": listed_hours if hours is None else hours,
            "filament_kg": listed_kilograms if kilograms is None else kilograms}


def material_boxes(detail, live_boxes):
    cached = [box for box in box_entries(detail.get("multi_color_box"))
              if isinstance(box, dict) and box.get("id") != -1]
    entries = dict(enumerate(cached[:4]))
    versions = {entry.get("box_id"): entry for entry in box_entries(detail.get("multi_color_box_version"))
                if isinstance(entry, dict) and type(entry.get("box_id")) is int}
    live = {entry["id"]: entry for entry in (live_boxes or []) if connected_ace(entry)
            and type(entry.get("id")) is int and 0 <= entry["id"] < 4}
    result = []
    detected = live.keys() if live_boxes is not None else {
        index for index, box in entries.items() if connected_ace(box)
    }
    for index in sorted(detected):
        cached = entries.get(index)
        reported = live.get(index, {})
        version = versions.get(index, {})
        box = {**(cached if isinstance(cached, dict) else {}), **reported}
        if not box and not version:
            continue
        slots = []
        for slot in (box["slots"][:4] if isinstance(box.get("slots"), list) else []):
            if not isinstance(slot, dict):
                continue
            color = slot.get("color")
            if (not isinstance(color, list) or len(color) != 3 or
                    not all(type(component) is int and 0 <= component <= 255 for component in color)):
                color = None
            # 2 is a slot without filament, which can still have a type.
            empty = slot.get("edit_status") == 2
            slots.append({"index": slot.get("index"), "material": None if empty else slot.get("type"),
                          "color": None if empty else color})
        sensors = reported if any(type(reported.get(key)) in (int, float) for key in ("temp", "humidity")) else box
        # Workbench cloud detail tracks the active drying cycle. The live box
        # query can report an idle drying block even during an active cycle.
        drying = cached.get("drying_status") if isinstance(cached, dict) else None
        if not isinstance(drying, dict) or drying.get("status") not in (0, 1, 2):
            drying = reported.get("drying_status")
        result.append({"index": index, "slots": slots, "temperature": sensors.get("temp"),
                       "humidity": sensors.get("humidity"), "sensor_live": sensors is reported,
                       "name": version.get("box_name"), "firmware": version.get("firmware_version"),
                       "drying": drying, "loaded_slot": box.get("loaded_slot")})
    return result


def read_live_report(state, printer, token, kind, order, read):
    """Send a Cloud order and return what `read` finds in the printer's live answer, or None."""
    with state.lock:
        service = state.mqtt_service
        if not state.mqtt_connected or service is None or service.client is None:
            return None
        client = service.client
    topic = service._topic(printer)
    if not topic.endswith("/#"):
        return None
    topic = topic[:-1] + kind + "/#"
    ready = api["threading"].Event()
    found = []

    def receive(client_arg, userdata, message):
        try:
            report = api["json"].loads(message.payload)
            if (not message.retain and report.get("state") in ("success", "done") and
                    isinstance(report.get("data"), dict)):
                value = read(report["action"], report["data"])
                if value is not None:
                    found.append(value)
                    ready.set()
        except (ValueError, TypeError, AttributeError, KeyError):
            pass
        service._on_message(client_arg, userdata, message)

    client.message_callback_add(topic, receive)
    try:
        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "printer_id": int(printer["id"]), **order,
        }, token=token, timeout=4)
        return found[0] if response.get("code") == 1 and ready.wait(3) else None
    finally:
        client.message_callback_remove(topic)


def read_live_boxes(state, printer, token):
    def read(action, data):
        value = data.get("multi_color_box", False)
        return box_entries(value) if action == "getInfo" and (value is None or isinstance(value, (dict, list))) else None

    return read_live_report(state, printer, token, "multiColorBox", {"order_id": 1206, "project_id": 0}, read)


def read_live_rack(state, printer, token):
    """Read the external spool, which the printer reports only while no ACE is connected."""
    return read_live_report(state, printer, token, "extfilbox", {"order_id": 1230, "data": {}},
                            lambda _action, data: data if data.get("type") else None)


def light_report(payload):
    if not isinstance(payload, dict) or payload.get("code") not in (None, 0, 200):
        return {}
    data = payload.get("data")
    if not isinstance(data, dict):
        return {}
    entries = data.get("lights")
    if not isinstance(entries, list):
        entries = [data]
    return {entry["type"]: bool(entry["status"]) for entry in entries
            if isinstance(entry, dict) and type(entry.get("type")) is int
            and type(entry.get("status")) is int and entry["status"] in (0, 1)}


def operate_light(state, printer, token, enabled, toggle=False):
    with state.lock:
        service = state.mqtt_service
        if not state.mqtt_connected or service is None or service.client is None:
            return "no_light_report", {}
        client = service.client
    topic = service._topic(printer)
    if not topic.endswith("/#"):
        return "no_light_report", {}
    topic = topic[:-1] + "light/#"
    response_ready = api["threading"].Event()
    reports = []

    def receive(client_arg, userdata, message):
        try:
            if message.retain:
                return
            values = light_report(api["json"].loads(message.payload))
            if values:
                reports.append(values)
                response_ready.set()
        except (ValueError, TypeError):
            pass
        service._on_message(client_arg, userdata, message)

    def query():
        reports.clear()
        response_ready.clear()
        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "order_id": "1232", "printer_id": int(printer["id"]),
        }, token=token, timeout=4)
        if response.get("code") != 1 or not response_ready.wait(3):
            return {}
        return reports[-1]

    client.message_callback_add(topic, receive)
    try:
        initial = query()
        if not initial:
            return "no_light_report", {}
        light_type = min(initial)
        if toggle:
            enabled = not initial[light_type]
        if enabled is None or initial[light_type] == enabled:
            return "light_state", {"enabled": initial[light_type]}
        with state.lock:
            if (state.printer or {}).get("id") != printer["id"] or not state.is_logged_in():
                return "select_kobra", {}

        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "order_id": "1233",
            "printer_id": int(printer["id"]),
            "data": {"type": light_type, "status": int(enabled), "brightness": 100 if enabled else 0},
        }, token=token, timeout=4)
        if response.get("code") != 1:
            return "failed", {}
        confirmed = query().get(light_type)
        if confirmed == enabled:
            return "light_state", {"enabled": confirmed}
        return "unconfirmed", {"enabled": confirmed} if confirmed is not None else {}
    finally:
        client.message_callback_remove(topic)


FAN_FIELDS = {
    "model": "fan_speed_pct",
    "auxiliary": "aux_fan_speed_pct",
    "circulation": "box_fan_level",
}


HEATER_FIELDS = {
    "nozzle": ("nozzle_temp_limit", "target_nozzle_temp", 0),
    "bed": ("hotbed_temp_limit", "target_hotbed_temp", 1),
    "chamber": ("chamber_temp_limit", "target_chamber_temp", 0),
}
# Manufacturer's Kobra S1 Max limits, used when cloud detail omits the ranges.
KOBRA_HEATER_MAX = {"nozzle": 350, "bed": 120, "chamber": 65}


def control_telemetry(payloads):
    fields = {field: (field,) for field in FAN_FIELDS.values()}
    fields.update({
        "curr_chamber_temp": ("curr_chamber_temp", "chamber_temp", "chamber_temperature"),
        "target_chamber_temp": ("target_chamber_temp", "chamber_target_temp"),
        "target_nozzle_temp": ("target_nozzle_temp", "nozzle_target_temp", "target_nozzle"),
        "target_hotbed_temp": ("target_hotbed_temp", "bed_target_temp", "target_hotbed"),
    })
    readings = {}
    for field, aliases in fields.items():
        for payload in payloads:
            value = api["_as_float"](api["_find"]([payload], aliases))
            if value is not None and isfinite(value) and value >= 0:
                readings[field] = value
                break
    return readings


def reported_controls(report, kind):
    """Read a live fan or temperature report. Replies to a temperature command name only the changed heater."""
    if (not isinstance(report, dict) or report.get("type") != kind or report.get("code") not in (None, 0, 200) or
            (kind == "tempature" and report.get("action") not in ("auto", "query")) or
            not isinstance(report.get("data"), dict)):
        return {}
    fans = set(FAN_FIELDS.values())
    return {field: value for field, value in control_telemetry((report["data"],)).items()
            if (field in fans) == (kind == "fan")}


def request_fan_speeds(state, printer, token):
    """Ask for the fan speeds. The reply reaches the status through on_mqtt_message."""
    try:
        send_reported_setting(state, printer, token, "fan", 1241, None,
                              lambda data: bool(FAN_FIELDS.values() & data.keys()), timeout=3)
    except (OSError, RuntimeError, ValueError):
        pass


def request_chamber_temperature(state, printer):
    with state.lock:
        selected = state.printer or {}
        service = state.mqtt_service
        if (not state.mqtt_connected or service is None or service.client is None or
                selected.get("id") != printer.get("id") or not selected.get("key")):
            return
        client = service.client
        topic = api["MQTT_VIDEO_TEMPLATE"].format(
            machine_type=selected.get("machine_type", 20021), unionid=selected["key"])
    try:
        client.publish(topic.removesuffix("video") + "tempature", json.dumps({
            "type": "tempature", "action": "query", "data": None,
            "msgid": api["uuid"].uuid4().hex, "timestamp": int(time.time() * 1000),
        }), qos=1)
    except (OSError, RuntimeError, ValueError):
        pass


def send_reported_setting(state, printer, token, topic_kind, order, payload, confirms, timeout=7, **order_fields):
    """Send a cloud order and wait for a live report whose data satisfies confirms."""
    with state.lock:
        service = state.mqtt_service
        if not state.mqtt_connected or service is None or service.client is None:
            return "no_setting_connection"
        client = service.client
    topic = service._topic(printer)
    if not topic.endswith("/#"):
        return "no_setting_connection"
    topic = topic[:-1] + topic_kind + "/#"
    response_ready = api["threading"].Event()

    def receive(client_arg, userdata, message):
        try:
            report = api["json"].loads(message.payload)
            data = report.get("data")
            if report.get("code") in (None, 0, 200) and isinstance(data, dict) and confirms(data):
                response_ready.set()
        except (ValueError, TypeError, AttributeError):
            pass
        service._on_message(client_arg, userdata, message)

    client.message_callback_add(topic, receive)
    try:
        with state.lock:
            if (state.printer or {}).get("id") != printer["id"] or not state.is_logged_in():
                return "select_kobra"
        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "order_id": order, "printer_id": int(printer["id"]),
            **({} if payload is None else {"data": payload}), **order_fields,
        }, token=token, timeout=6)
        if response.get("code") != 1:
            raise RuntimeError(f"Code {response.get('code')}: {response.get('msg')}")
        return "setting_confirmed" if response_ready.wait(timeout) else "setting_unconfirmed"
    finally:
        client.message_callback_remove(topic)


def reports_value(field, expected):
    return lambda data: type(data.get(field)) in (int, float) and data[field] == expected


NOZZLE_READ_INTERVAL = 60


def read_cloud_properties(printer, token):
    """Read the printer's own settings, which Anycubic Cloud keeps apart from the device details."""
    properties = {}
    for method, path, body in (
            ("POST", "/v5/printer/properties/query", {"printer_id": int(printer["id"]), "properties": []}),
            ("GET", f"/v5/printer/home?printer_id={int(printer['id'])}", None)):
        try:
            response = api["_http_json"](method, path, body, token=token, timeout=6)
        except (OSError, RuntimeError, ValueError):
            continue
        data = response.get("data") if response.get("code") == 1 else None
        if not isinstance(data, dict):
            continue
        data = next((data[key] for key in ("data", "printer") if isinstance(data.get(key), dict)), data)
        properties = {**data, "hardware_settings": data.get("hardware_settings") or data.get("hardware_profile")}
        if reported_nozzle(properties):
            break
    api["_orc_cloud_properties"] = (printer["id"], time.monotonic(), properties)
    return properties


def cloud_nozzle(printer, token):
    # Device details refresh every 15 seconds, and the nozzle rarely changes.
    cached = api.get("_orc_cloud_properties")
    if cached and cached[0] == printer["id"] and time.monotonic() - cached[1] < NOZZLE_READ_INTERVAL:
        return reported_nozzle(cached[2])
    return reported_nozzle(read_cloud_properties(printer, token))


def known_cloud_speed(project):
    """The speed last read or set for this job, for when the live reports leave it out."""
    known = api.get("_orc_cloud_speed")
    if known and isinstance(project, dict) and api["_project_active"](project) and known[0] == project.get("id"):
        return known[1]
    return None


def refresh_cloud_speed(state, printer, token):
    with state.lock:
        project = api["find_active_project"]([state.project], printer["id"]) if state.project else None
    if project is None:
        return
    try:
        response = api["_http_json"]("GET", f"/v5/project/info?id={project['id']}", token=token, timeout=6)
    except (OSError, RuntimeError, ValueError):
        return
    mode = print_speed_mode(response.get("data")) if response.get("code") == 1 else None
    if mode is not None:
        api["_orc_cloud_speed"] = (project["id"], mode)


def set_cloud_speed(state, printer, token, mode):
    project = api["find_active_project"](api["get_projects"](), printer["id"])
    project_id = api["_as_int"](project.get("id")) if project else None
    if project_id is None:
        return "speed_no_job"
    status = send_reported_setting(
        state, printer, token, "print", 6, {"taskid": str(project_id), "settings": {"print_speed_mode": mode}},
        lambda data: print_speed_mode(data) == mode, project_id=project_id)
    if status == "setting_confirmed":
        api["_orc_cloud_speed"] = (project["id"], mode)
    return status


def heater_limits(detail, heater):
    field = HEATER_FIELDS[heater][0]
    maximum = KOBRA_HEATER_MAX[heater]
    for name in ("free_temp_limit", "temp_limit"):
        limits = detail.get(name)
        pair = limits.get(field) if isinstance(limits, dict) else None
        if (isinstance(pair, list) and len(pair) == 2 and
                all(type(value) in (int, float) and 0 <= value <= 1000 for value in pair)
                and pair[0] <= min(pair[1], maximum) and pair[1] > 0):
            return [pair[0], min(pair[1], maximum)]
    return [1, maximum]


def read_details(printer_id, token):
    response = api["_http_json"]("GET", f"/v2/printer/info?id={printer_id}", token=token, timeout=6)
    detail = response.get("data")
    if response.get("code") != 1 or not isinstance(detail, dict):
        return None
    returned_id = api["_as_int"](detail.get("id"))
    return detail if returned_id is None or returned_id == printer_id else None


AXIS_IDS = {"x": 1, "y": 2, "z": 3, "xy": 4, "xyz": 5}
JOG_STEPS = (1, 15, 50)
KOBRA_Z_TRAVEL_MM = 350


def motion_payload(message):
    axis = message.get("axis")
    direction = message.get("direction")
    if direction == "manual" and axis is None:
        return {"manual": True}
    if not isinstance(axis, str) or axis not in AXIS_IDS:
        return None
    if direction == "home" and axis in ("xy", "z", "xyz"):
        return {"axis": AXIS_IDS[axis], "move_type": 2, "distance": 0}
    distance = message.get("distance")
    if axis in ("x", "y", "z") and direction in ("negative", "positive") and type(distance) is int and distance in JOG_STEPS:
        return {"axis": AXIS_IDS[axis], "move_type": int(direction == "positive"), "distance": distance}
    return None


def motion_idle(detail, printer):
    return (api["_as_int"](detail.get("is_printing")) == 1 and
            api["_as_int"](detail.get("device_status")) == 1 and not api["_print_in_progress"](printer))


# The names Anycubic Slicer Next 2.0 offers for the Kobra S1 Max. It sends them as they are.
ACE_MATERIALS = ("PLA", "PLA High Speed", "PLA+", "PLA Silk", "PLA Marble", "PLA Galaxy", "PLA Glow", "PLA Matte",
                 "PLA Metal", "PETG", "ASA", "ABS", "TPU", "TPU 95A", "TPU for ACE", "PLA-CF", "PVA", "PA", "PA6-CF",
                 "PETG-CF", "PET-CF", "PC", "PC-GF", "PC-CF", "PAHT-CF")
# Names of earlier versions, which a slot can still have.
OLD_ACE_MATERIALS = ("PACF", "HIPS", "PLA SE")


def same_material(sliced, slot):
    """Whether a slot holds the sliced filament type. A slot can name a variant, or the base of a composite."""
    if not isinstance(sliced, str) or not isinstance(slot, str) or not sliced or not slot:
        return False
    if sliced == slot or slot.startswith((sliced + " ", sliced + "+")):
        return True
    # The ACE has no name for composites such as PA6-GF, so the slot is set to their base polymer.
    base = re.match(r"[A-Z]+", sliced)
    return sliced not in ACE_MATERIALS and bool(base) and base[0] == slot


def slot_change(message):
    """The slot that a request sets, with the material and color that it should have afterwards, or None."""
    rack = message.get("operation") == "rack_save"
    if message.get("operation") != "set_spool" and not rack:
        return None
    return {"rack": rack, "box": 0 if rack else message.get("box"), "slot": 0 if rack else message.get("slot"),
            "material": message.get("material"), "color": message.get("color")}


def slot_changed(change, boxes):
    """Whether reported ACE boxes show the change."""
    return any(isinstance(box, dict) and box.get("id") == change["box"] and any(
        isinstance(slot, dict) and slot.get("index") == change["slot"] and slot.get("type") == change["material"] and
        slot.get("color") == change["color"] for slot in box.get("slots") or []) for box in boxes or [])


def announce_slot(page, change, state, **fields):
    """Tell the Device and Filament pages about a slot that is "changing" or "changed"."""
    if change:
        page.post_message({"type": "orc_slot", "state": state, **change, **fields})


def ace_order(message):
    index = message.get("box")
    slot = message.get("slot")
    operation = message.get("operation")
    if operation in ("rack_load", "rack_unload", "rack_finish"):
        return 1215, {"type": {"rack_load": 1, "rack_unload": 2, "rack_finish": 3}[operation]}
    if operation == "rack_save":
        material, color = message.get("material"), message.get("color")
        if (material in ACE_MATERIALS + OLD_ACE_MATERIALS and isinstance(color, list) and len(color) == 3 and
                all(type(value) is int and 0 <= value <= 255 for value in color)):
            return 1229, {"type": material, "color": color}
        return None
    if type(index) is not int or not 0 <= index < 4:
        return None
    if operation in ("start_drying", "stop_drying"):
        start = operation == "start_drying"
        target, duration = message.get("target"), message.get("minutes")
        if start and (type(target) is not int or not 40 <= target <= 65 or
                      type(duration) is not int or not 30 <= duration <= 1440):
            return None
        return 1207, {"id": index, "drying_status":
                      {"status": 1, "target_temp": target, "duration": duration} if start else {"status": 0}}
    if operation == "unload":
        return 1208, {"id": index, "feed_status": {"slot_index": -1, "type": 2}}
    if type(slot) is not int or not 0 <= slot < 4:
        return None
    if operation in ("load", "finish_load"):
        return 1208, {"id": index, "feed_status": {
            "slot_index": slot, "type": 1 if operation == "load" else 3}}
    material, color = message.get("material"), message.get("color")
    if (operation == "set_spool" and material in ACE_MATERIALS + OLD_ACE_MATERIALS and isinstance(color, list) and
            len(color) == 3 and all(type(value) is int and 0 <= value <= 255 for value in color)):
        return 1211, {"id": index, "slots": [{"index": slot, "color": color, "type": material}]}
    return None


SLOT_CHANGE_TIMEOUT = 20


def operate_ace(state, printer, token, order, box, change=None):
    printer_id = int(printer["id"])
    detail = read_details(printer_id, token)
    if detail is None or not motion_idle(detail, printer):
        return "ace_not_idle"
    live = read_live_boxes(state, printer, token)
    rack = order in (1215, 1229)
    if rack:
        if material_boxes(detail, live):
            return "rack_unavailable"
        if live is None and "multi_color_box" not in detail:
            return "rack_unavailable"
    elif not any(connected_ace(entry) and entry.get("id") == box["id"]
                 for entry in (live or [])):
        return "ace_unavailable"
    drying = box.get("drying_status")
    if drying and drying["status"] == 1 and drying["target_temp"] > 55:
        versions = box_entries(detail.get("multi_color_box_version"))
        if not any(isinstance(version, dict) and version.get("box_id") == box["id"] and
                   version.get("box_name") == "ACE 2 Pro" for version in versions):
            return "ace_temperature_limit"
    with state.lock:
        if (state.printer or {}).get("id") != printer["id"] or not state.is_logged_in():
            return "select_kobra"
    if api["_print_in_progress"](printer):
        return "ace_not_idle"
    body = {"order_id": order, "printer_id": printer_id, "data": box}
    if not rack:
        body.update(project_id=0, data={"multi_color_box": [box]})
    elif order == 1229 and detail.get("head_tools_model") == 1:
        body.update(order_id=1211, project_id=0,
                    data={"multi_color_box": [{"id": -1, "slots": [{"index": 0, **box}]}]})
    response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], body, token=token, timeout=6)
    if response.get("code") != 1:
        return "ace_refused"
    if change and not rack:
        deadline = time.monotonic() + SLOT_CHANGE_TIMEOUT
        while time.monotonic() < deadline:
            if slot_changed(change, read_live_boxes(state, printer, token)):
                return "ace_slot_set"
            time.sleep(0.5)
    return "rack_requested" if rack else "ace_requested"


def operate_motion(state, printer, token, payload):
    printer_id = int(printer["id"])
    detail = read_details(printer_id, token)
    if detail is None or not motion_idle(detail, printer):
        return "motion_not_idle"
    with state.lock:
        service = state.mqtt_service
        if not state.mqtt_connected or service is None or service.client is None:
            return "motion_no_connection"
        client = service.client
    topic = service._topic(printer)
    if not topic.endswith("/#"):
        return "motion_no_connection"
    topic = topic[:-1] + "axis/#"
    terminal = api["threading"].Condition()
    reports = []

    def receive(client_arg, userdata, message):
        try:
            report = api["json"].loads(message.payload)
            if not message.retain and report.get("action") in ("query", "move"):
                with terminal:
                    reports.append(report)
                    terminal.notify_all()
        except (ValueError, TypeError, AttributeError):
            pass
        service._on_message(client_arg, userdata, message)

    def read_position():
        with terminal:
            start = len(reports)
        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "order_id": 1214, "printer_id": printer_id, "project_id": 0,
        }, token=token, timeout=4)
        if response.get("code") != 1:
            return None

        def position():
            for report in reports[start:]:
                data = report.get("data")
                if (report.get("action") == "query" and report.get("state") == "done" and
                        report.get("code") in (None, 0, 200) and isinstance(data, dict)):
                    coordinates = data.get("coordinates")
                    if isinstance(coordinates, dict):
                        position_mm = {axis: value for axis, value in coordinates.items()
                                       if axis in ("x", "y", "z") and type(value) in (int, float)
                                       and isfinite(value)}
                        if position_mm:
                            return position_mm
            return None

        with terminal:
            return terminal.wait_for(position, timeout=3) or None

    client.message_callback_add(topic, receive)
    try:
        with state.lock:
            if (state.printer or {}).get("id") != printer["id"] or not state.is_logged_in():
                return "select_kobra"
        if api["_print_in_progress"](printer):
            return "motion_not_idle"
        if payload is None:
            coordinates = read_position()
            return ("motion_position", {"coordinates": coordinates}) if coordinates else "motion_position_unavailable"

        if payload.get("manual"):
            response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
                "order_id": 1213, "printer_id": printer_id,
            }, token=token, timeout=6)
            return "motion_manual_requested" if response.get("code") == 1 else "motion_refused"

        if payload["axis"] == 3 and payload["move_type"] != 2:
            coordinates = read_position()
            z = coordinates.get("z") if coordinates else None
            if z is not None and -0.01 <= z <= KOBRA_Z_TRAVEL_MM + 0.01:
                target = z + payload["distance"] * (1 if payload["move_type"] else -1)
                if not -0.01 <= target <= KOBRA_Z_TRAVEL_MM + 0.01:
                    return "motion_z_limit", {"coordinates": coordinates}
        with terminal:
            start = len(reports)
        with state.lock:
            if (state.printer or {}).get("id") != printer["id"] or not state.is_logged_in():
                return "select_kobra"
        if api["_print_in_progress"](printer):
            return "motion_not_idle"
        response = api["_http_json"]("POST", api["SEND_ORDER_PATH"], {
            "order_id": "201", "printer_id": printer_id, "data": payload,
        }, token=token, timeout=6)
        if response.get("code") != 1:
            return "motion_refused"
        data = response.get("data")
        msgid = data.get("msgid") if isinstance(data, dict) else None

        def completion():
            fallback = None
            for report in reports[start:]:
                if report.get("action") != "move" or report.get("state") not in ("done", "failed"):
                    continue
                details = report.get("data")
                if isinstance(details, dict) and details.get("axis") not in (None, payload["axis"]):
                    continue
                failed = report["state"] == "failed"
                if msgid and report.get("msgid") == msgid:
                    return "motion_refused" if failed else "motion_done"
                if fallback is None:
                    fallback = "motion_refused" if failed else "motion_reported"
            return fallback

        timeout = 60 if payload["axis"] in (AXIS_IDS["z"], AXIS_IDS["xyz"]) and payload["move_type"] == 2 else 18
        with terminal:
            return terminal.wait_for(completion, timeout=timeout) or "motion_unconfirmed"
    finally:
        client.message_callback_remove(topic)


def fresh_anycubic_session(cutoff):
    from pathlib import Path

    directory = api["_anycubic_log_dir"]()
    if not directory:
        return None
    files = sorted(Path(directory).glob("*.log"), key=lambda path: path.stat().st_mtime, reverse=True)
    newest = None
    for path in files[:5]:
        try:
            content = path.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for match in api["_LOG_TOKEN_RE"].finditer(content):
            token = match.group(1)
            issued = api["_jwt_payload"](token).get("iat")
            if type(issued) is int and issued > cutoff:
                newest, cutoff = token, issued
    return newest


def update_account(page, operation):
    state = api["STATE"]
    raw = page.get_config()
    config = dict(raw) if isinstance(raw, dict) else api["json"].loads(raw or "{}")
    if not isinstance(config, dict):
        return "account_failed"
    if operation == "sign_in":
        if state.is_logged_in():
            return "already_signed_in"
        cutoff = config.get("anycubic_signed_out_at", 0)
        token = fresh_anycubic_session(cutoff) if cutoff else api["_find_anycubic_log_token"]()
        if not token:
            return "fresh_session_required" if cutoff else "no_session"
        with api["_login_lock"]:
            if api["_login_in_flight"]:
                return "account_busy"
            api["_login_in_flight"] = True
        try:
            ok, _ = api["login_with_rs256"](token)
            if ok:
                api["auto_setup_async"]()
            return "signed_in" if ok else "login_failed"
        finally:
            with api["_login_lock"]:
                api["_login_in_flight"] = False

    if operation != "sign_out":
        return "account_failed"
    with api["_login_lock"]:
        if api["_login_in_flight"] or state.upload_active():
            return "account_busy"
    workers = ("_auto_setup_thread", "_refresh_thread", "_projects_thread")
    if any(worker is not None and worker.is_alive() for worker in (api.get(key) for key in workers)):
        return "account_busy"

    config["anycubic_signed_out_at"] = int(api["_now"]())
    config["logged_in"] = False
    config.pop("rs256_token", None)
    config.pop("email", None)
    if not page.save_config(api["json"].dumps(config)):
        return "account_failed"

    try:
        api["webcam_stop"]()
    finally:
        try:
            api["stop_monitoring"]()
        finally:
            with state.lock:
                state.workbench_token = state.rs256_token = state.email = ""
                state.token_exp = 0
                state.failed_token_sha = ""
                state.printer = state.project = state.status_payload = state.print_payload = None
                state.video_payload = state.mqtt_service = None
                state.project_ts = state.last_message_ts = 0.0
                state.project_error = state.mqtt_error = ""
                state.mqtt_connected = state.monitoring = False
                state.recent_messages.clear()
                state.set_notice("")
                previous = state._state_mtime
                state.save()
    return "signed_out" if state._state_mtime != previous else "account_failed"


def dispatch_account(page, message):
    def result(status):
        state = api["STATE"]
        with state.lock:
            signed_in = state.is_logged_in()
            name = state.email if signed_in else ""
        page.post_message({"type": "schnitt_anycubic_account_result", "status": status,
                           "signed_in": signed_in, "name": name})

    if message.get("operation") == "status":
        result("status")
        return

    if getattr(page, "_schnitt_device_busy", False):
        result("account_busy")
        return

    def worker():
        try:
            status = update_account(page, message.get("operation"))
        except Exception:
            status = "account_failed"
        finally:
            page._schnitt_device_busy = False
        page._post_status()
        result(status)

    page._schnitt_device_busy = True
    try:
        api["threading"].Thread(target=worker, name="schnitt-anycubic-account", daemon=True).start()
    except Exception:
        page._schnitt_device_busy = False
        result("account_failed")


def lan_preferences(page, **changes):
    raw = page.get_config()
    try:
        config = dict(raw) if isinstance(raw, dict) else json.loads(raw or "{}")
    except (TypeError, ValueError):
        return {}
    if not isinstance(config, dict):
        return {}
    if any(config.get(key) != value for key, value in changes.items()):
        config.update(changes)
        page.save_config(json.dumps(config))
    return config


def set_lan_mode(page, enabled):
    retry = api.pop("_orc_lan_startup_stop", None)
    if retry is not None:
        retry.set()
    camera = getattr(page, "_orc_lan_camera", None)
    if camera:
        camera["stop"].set()
    mode = object() if enabled else None
    api["_orc_lan_mode"] = mode
    api["_orc_lan_target"] = None
    if enabled:
        config = lan_preferences(page)
        device_id = config.get("orc_lan_device_id")
        if not isinstance(device_id, str) or not re.fullmatch(r"[0-9A-F]{32}", device_id):
            from secrets import token_hex

            device_id = token_hex(16).upper()
            lan_preferences(page, orc_lan_device_id=device_id)
        api["_orc_lan_device_id"] = device_id
        last = config.get("orc_lan_last_print")
        api["_orc_lan_last_print"] = last if isinstance(last, dict) else {}
    api["_orc_lan_status"] = lan_status() if enabled else None
    page.post_message({"type": "schnitt_print_target", "lan": enabled})
    return mode


def restore_lan_printer(page):
    config = lan_preferences(page)
    if config.get("orc_lan_active") is not True:
        return
    mode = set_lan_mode(page, True)
    try:
        host = lan_address(config.get("orc_lan_host"))
    except ValueError:
        return
    stop = api["threading"].Event()
    api["_orc_lan_startup_stop"] = stop
    request = {"type": "schnitt_device_info", "host": host}
    dispatch_lan(page, request)

    def retry():
        while not stop.wait(15):
            if api.get("_orc_lan_mode") is not mode or api.get("_orc_lan_target"):
                return
            if getattr(page, "_schnitt_lan_error", None) in ("permission_required", "missing_dependency"):
                return
            if not lan_busy(page):
                dispatch_lan(page, request)

    api["threading"].Thread(target=retry, name="orc-kobra-lan-reconnect", daemon=True).start()


def is_kobra_s1_max(printer):
    model = str(printer.get("model") or "").strip().casefold()
    return api["_as_int"](printer.get("machine_type")) == 20029 or model in {
        "anycubic kobra s1 max", "kobra s1 max",
    }


def cloud_filament_slots():
    state = api["STATE"]
    with state.lock:
        printer = dict(state.printer or {})
        token = state.workbench_token if state.is_logged_in() else None
    printer_id = api["_as_int"](printer.get("id"))
    if not token or not printer_id or not is_kobra_s1_max(printer):
        return "select_kobra", {}
    detail = read_details(printer_id, token)
    if detail is None:
        return "failed", {}
    if api["_as_int"](detail.get("device_status")) != 1:
        return "offline", {}
    try:
        live_boxes = read_live_boxes(state, printer, token)
    except (OSError, ValueError):
        live_boxes = None
    return "ok", {"name": printer.get("name") or printer.get("model"),
                  "boxes": material_boxes(detail, live_boxes)}


def lan_filament_slots(host):
    with KobraLan(host) as printer:
        printer.publish("multiColorBox", "getInfo", {})
        reply = printer.collect(5, lambda report: report.get("type") == "multiColorBox" and
                                report.get("action") == "getInfo" and report.get("code") == 200 and
                                isinstance(report.get("data"), dict) and "multi_color_box" in report["data"])
        if reply is None:
            return "failed", {}
        return "ok", {"name": printer.discovery.get("modelName"),
                      "boxes": material_boxes({}, box_entries(reply["data"]["multi_color_box"]))}


def dispatch_filament_sync(page, message):
    """Answer the Prepare tab with the ACE slots of the printer that the Device page uses."""
    mode = api.get("_orc_lan_mode")
    target = api.get("_orc_lan_target")
    busy_flag = "_schnitt_device_busy" if mode is None else "_schnitt_lan_busy"

    def result(status, **fields):
        page.post_message({"type": "schnitt_filament_slots", "request": message.get("request"),
                           "status": status, **fields})

    def work():
        status, fields, claimed = "failed", {}, False
        try:
            # The Device page polls the printer over the same connection.
            deadline = time.monotonic() + 10
            while lan_busy(page) if mode is not None else getattr(page, busy_flag, False):
                if time.monotonic() >= deadline:
                    status = "busy"
                    return
                time.sleep(0.1)
            setattr(page, busy_flag, [time.monotonic()])
            claimed = True
            if mode is None:
                status, fields = cloud_filament_slots()
                return
            host = target[1] if target and target[0] is mode else lan_preferences(page).get("orc_lan_host")
            if host:
                status, fields = lan_filament_slots(lan_address(host))
            else:
                status = "select_kobra"
        except PermissionError:
            status = "permission_required"
        except (ImportError, ValueError, KeyError, TypeError):
            status = "failed"
        except Exception:
            status = "offline" if mode is not None else "failed"
        finally:
            if claimed:
                setattr(page, busy_flag, False)
            result(status, **fields)

    try:
        api["threading"].Thread(target=work, name="orc-kobra-filament-sync", daemon=True).start()
    except Exception:
        result("failed")


def dispatch(page, message):
    state = api["STATE"]
    action = message["type"]
    api["_orc_page"] = page
    install_lan_print_bridge()
    if action == "schnitt_filament_sync":
        dispatch_filament_sync(page, message)
        return
    if action == "schnitt_device_info" and message.get("operation") == "lan_preferences":
        config = lan_preferences(page)
        page.post_message({"type": "schnitt_lan_preferences",
                           "host": config.get("orc_lan_host"), "lan": config.get("orc_lan_active") is True})
        return
    if action == "schnitt_device_info":
        operation = message.get("operation")
        if operation == "startup":
            restore_lan_printer(page)
            return
        if operation == "shutdown":
            set_lan_mode(page, False)
            return
        if operation == "mode":
            enabled = message.get("transport") == "lan"
            if (api.get("_orc_lan_mode") is not None) != enabled:
                set_lan_mode(page, enabled)
            lan_preferences(page, orc_lan_active=enabled)
            page._post_status()
            return
    if message.get("transport") == "lan":
        if action == "schnitt_device_info" and message.get("operation") in ("camera_start", "camera_stop", "camera_keepalive"):
            dispatch_lan_camera(page, message)
            return
        dispatch_lan(page, message)
        return
    if action == "schnitt_anycubic_account":
        dispatch_account(page, message)
        return
    with state.lock:
        printer = dict(state.printer or {})
        signed_in = state.is_logged_in()

    printer_id = api["_as_int"](printer.get("id"))

    def send_result(status, **fields):
        page.post_message({"type": "schnitt_device_result", "action": action,
                           "status": status, **fields})

    if getattr(page, "_schnitt_device_busy", False):
        send_result("busy")
        return
    if not signed_in or not printer_id or not is_kobra_s1_max(printer):
        send_result("select_kobra")
        return

    enabled = message.get("enabled")
    toggle_light = message.get("toggle", False)
    is_light = action == "schnitt_device_light"
    is_fan = action == "schnitt_device_fan"
    is_temperature = action == "schnitt_device_temperature"
    is_motion = action == "schnitt_device_motion"
    is_ace = action == "schnitt_device_ace"
    is_speed = action == "schnitt_device_speed"
    speed_mode = message.get("mode")
    if is_speed and message.get("printer_id") != printer_id:
        send_result("select_kobra")
        return
    if is_speed and (type(speed_mode) is not int or speed_mode not in PRINT_SPEED_MODES):
        send_result("invalid_speed")
        return
    ace = ace_order(message) if is_ace else None
    if is_ace and (ace is None or message.get("printer_id") != printer_id):
        send_result("invalid_ace")
        return
    query_position = is_motion and message.get("direction") == "position"
    movement = motion_payload(message) if is_motion else None
    if is_motion and not query_position and movement is None:
        send_result("invalid_motion")
        return
    if is_motion and message.get("printer_id") != printer_id:
        send_result("select_kobra")
        return
    fan = message.get("fan")
    speed = message.get("speed")
    heater = message.get("heater")
    temperature = message.get("temperature")
    if is_temperature and (not isinstance(heater, str) or heater not in HEATER_FIELDS or
                           type(temperature) is not int or temperature < 0):
        send_result("invalid_temperature")
        return
    if is_temperature and message.get("printer_id") != printer_id:
        send_result("select_kobra")
        return
    if is_fan and (not isinstance(fan, str) or fan not in FAN_FIELDS or
                   type(speed) is not int or not 0 <= speed <= 100):
        send_result("invalid_fan")
        return
    if is_fan and message.get("printer_id") != printer_id:
        send_result("select_kobra")
        return
    if is_light and (type(toggle_light) is not bool or (toggle_light and "enabled" in message) or
                     ("enabled" in message and type(enabled) is not bool) or
                     message.get("printer_id") != printer_id):
        send_result("select_kobra")
        return

    def worker():
        result = None

        def post(status, **fields):
            nonlocal result
            result = status, fields

        try:
            with state.lock:
                selected = state.printer or {}
                if api["_as_int"](selected.get("id")) != printer_id or not state.is_logged_in():
                    post("select_kobra")
                    return
                token = state.workbench_token
                online = api["_as_int"](selected.get("device_status")) == 1
            if not token or (action != "schnitt_device_info" and not online):
                post("offline")
                return
            if is_light:
                status, fields = operate_light(state, printer, token, enabled, toggle_light)
                post(status, **fields)
                return
            if is_fan:
                field = FAN_FIELDS[fan]
                status = send_reported_setting(state, printer, token, "fan", "1221", {field: speed},
                                               reports_value(field, speed))
                post({"setting_confirmed": "fan_state", "setting_unconfirmed": "fan_unconfirmed",
                      "no_setting_connection": "no_fan_connection"}.get(status, status), fan=fan, speed=speed)
                return
            if is_speed:
                status = set_cloud_speed(state, printer, token, speed_mode)
                post({"setting_confirmed": "speed_state", "setting_unconfirmed": "speed_unconfirmed",
                      "no_setting_connection": "no_speed_connection"}.get(status, status), mode=speed_mode)
                return
            if is_motion:
                outcome = operate_motion(state, printer, token, movement)
                if isinstance(outcome, tuple):
                    status, fields = outcome
                    post(status, **fields)
                else:
                    post(outcome)
                return
            if is_ace:
                change = slot_change(message)
                announce_slot(page, change, "changing")
                status = operate_ace(state, printer, token, *ace, change)
                if status == "ace_slot_set":
                    announce_slot(page, change, "changed")
                if status == "ace_requested" and message.get("operation") in ("start_drying", "stop_drying"):
                    post("ace_drying_requested", box=message["box"],
                         enabled=message["operation"] == "start_drying")
                else:
                    post(status)
                return

            if not is_temperature and online:
                request_chamber_temperature(state, printer)
                request_fan_speeds(state, printer, token)
                refresh_cloud_speed(state, printer, token)
            detail = read_details(printer_id, token) if not is_temperature or temperature else {}
            if detail is None:
                post("failed", **({} if is_temperature else lifetime_totals(printer_id)))
                return
            if is_temperature:
                limits = heater_limits(detail, heater)
                if temperature and not limits[0] <= temperature <= limits[1]:
                    post("temperature_out_of_range", limits=limits)
                    return
                _, field, kind = HEATER_FIELDS[heater]
                payload = {"type": kind, "target_nozzle_temp": 0, "target_hotbed_temp": 0}
                payload[field] = temperature
                status = send_reported_setting(state, printer, token, "tempature", "1216", payload,
                                               reports_value(field, temperature))
                post({"setting_confirmed": "temperature_state", "setting_unconfirmed": "temperature_unconfirmed",
                      "no_setting_connection": "no_temperature_connection"}.get(status, status),
                     heater=heater, temperature=temperature)
                return
            base = detail.get("base")
            base = base if isinstance(base, dict) else {}
            parameter = detail.get("parameter")
            parameter = parameter if isinstance(parameter, dict) else {}
            try:
                live_boxes = (read_live_boxes(state, printer, token)
                              if api["_as_int"](detail.get("device_status")) == 1 else None)
            except (OSError, RuntimeError, ValueError):
                # The plugin raises RuntimeError for HTTP errors, such as an order refused during a print.
                live_boxes = None
            spool = rack_spool(detail, live_boxes)
            if live_boxes is not None and not spool.get("type") and not any(map(connected_ace, live_boxes)):
                try:
                    spool = read_live_rack(state, printer, token) or spool
                except (OSError, RuntimeError, ValueError):
                    pass
            nozzle_reading = cloud_nozzle(printer, token) if online else None
            post("ok", printer_id=printer_id, model=detail.get("model") or printer.get("model"),
                 firmware=base.get("firmware_version"), cn=base.get("description"),
                 **lifetime_totals(printer_id, base),
                 control_telemetry=control_telemetry((parameter, detail)),
                 heater_limits={heater: heater_limits(detail, heater) for heater in HEATER_FIELDS},
                 motion_ready=motion_idle(detail, printer), nozzle=nozzle_reading,
                 material_boxes=material_boxes(detail, live_boxes),
                 rack=rack_reading(spool))
        except Exception as error:
            post("failed", **(lifetime_totals(printer_id) if action == "schnitt_device_info" else
                              {"detail": str(error)[:200]} if is_speed else {}))
        finally:
            page._schnitt_device_busy = False
            if result is not None:
                status, fields = result
                send_result(status, **fields)

    page._schnitt_device_busy = True
    try:
        api["threading"].Thread(target=worker, name="schnitt-anycubic-device", daemon=True).start()
    except Exception:
        page._schnitt_device_busy = False
        send_result("failed")

# The Kobra LAN transport uses the printer's local discovery and MQTT endpoints.
def lan_address(value):
    from ipaddress import IPv4Address, IPv4Network

    address = IPv4Address(value)
    if not any(address in IPv4Network(network) for network in
               ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")):
        raise ValueError("Enter the printer's private IPv4 address.")
    return str(address)


def lan_json(host, path, method="GET"):
    from http.client import HTTPConnection

    connection = HTTPConnection(host, 18910, timeout=4)
    try:
        connection.request(method, path)
        response = connection.getresponse()
        if response.status != 200:
            raise OSError("Printer returned an HTTP error.")
        result = json.loads(response.read(65537))
        if not isinstance(result, dict):
            raise ValueError("Invalid printer response.")
        return result
    finally:
        connection.close()


LAN_PAIRING_LIMIT = 19002


class KobraLan:
    """A short LAN session with the printer, used by one thread.

    It drives paho's socket itself. paho's loop_start() and loop() open a loopback socket pair first, and on
    Windows that sometimes waits forever, which stopped all updates.
    """

    def __init__(self, host):
        import queue

        self.host = host
        self.inbox = queue.Queue(maxsize=256)
        self.client = None
        self.credentials = None
        self.reports = {}

    def pair(self, token):
        """Ask the printer for broker credentials.

        The printer registers each device ID that pairs and refuses new ones once its list is full, so this
        always uses the same ID, and the credentials are kept for later connections.
        """
        import base64
        from hashlib import md5
        import secrets
        import string
        from urllib.parse import urlencode
        import pyaes

        ts = str(int(time.time() * 1000))
        nonce = "".join(secrets.choice(string.ascii_letters + string.digits) for _ in range(6))
        did = api.setdefault("_orc_lan_device_id", secrets.token_hex(16).upper())
        signature = md5((md5(token[:16].encode()).hexdigest() + ts + nonce).encode()).hexdigest()
        reply = lan_json(self.host, "/ctrl?" + urlencode(dict(ts=ts, nonce=nonce, sign=signature, did=did)), "POST")
        data = reply.get("data")
        if reply.get("code") == LAN_PAIRING_LIMIT:
            raise ValueError("The printer's list of LAN devices is full. Restart the printer, then click Connect.")
        if reply.get("code") != 200 or not isinstance(data, dict):
            raise ValueError(f"The printer refused LAN pairing (code {reply.get('code')}).")
        iv = data["token"].encode()[:16].ljust(16, b"\0")
        ciphertext = base64.b64decode(data["info"], validate=True)
        cipher = pyaes.AESModeOfOperationCBC(token[16:].encode(), iv=iv)
        plain = b"".join(cipher.decrypt(ciphertext[i:i + 16]) for i in range(0, len(ciphertext), 16))
        padding = plain[-1] if plain else 0
        if not 1 <= padding <= 16 or not plain.endswith(bytes([padding]) * padding):
            raise ValueError("Invalid broker credentials.")
        return json.loads(plain[:-padding])

    def __enter__(self):
        from urllib.parse import urlsplit

        self.discovery = lan_json(self.host, "/info")
        if self.discovery.get("ctrlType") != "lan":
            raise ValueError("Enable LAN Mode on the printer.")
        if str(self.discovery.get("modelId")) != "20029":
            raise ValueError("The address did not identify a Kobra S1 Max.")
        token = self.discovery.get("token")
        control = urlsplit(self.discovery.get("ctrlInfoUrl") or "")
        if not isinstance(token, str) or len(token) != 32 or control.path != "/ctrl":
            raise ValueError("Invalid LAN pairing response.")
        # A different printer at this address reports a different serial number.
        key = (self.host, self.discovery.get("cn"))
        known = api.get("_orc_lan_pairing")
        if known and known[0] == key:
            try:
                return self.connect(known[1])
            except Exception:
                # The printer may have dropped these credentials, for example when it restarted.
                api["_orc_lan_pairing"] = None
                self.client = None
        credentials = self.pair(token)
        self.connect(credentials)
        api["_orc_lan_pairing"] = (key, credentials)
        return self

    def connect(self, credentials):
        import secrets
        import ssl
        from urllib.parse import urlsplit
        import paho.mqtt.client as mqtt

        broker = urlsplit(credentials["broker"])
        device_id = credentials["deviceId"]
        if broker.scheme not in ("mqtt", "mqtts") or (broker.port or 9883) != 9883:
            raise ValueError("Unsupported printer broker.")
        if not isinstance(device_id, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", device_id):
            raise ValueError("Invalid LAN printer identity.")

        prefix = "anycubic/anycubicCloud/v1"
        self.command_topic = f"{prefix}/web/printer/20029/{device_id}/"
        report_topic = f"{prefix}/printer/public/20029/{device_id}/#"
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="orc-" + secrets.token_hex(8))
        client.username_pw_set(credentials["username"], credentials["password"])
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        # Stock LAN firmware presents a self-signed certificate without an address identity.
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        client.tls_set_context(context)
        client.connect_timeout = 4
        client.on_connect = lambda peer, _user, _flags, reason, _props: (
            peer.subscribe(report_topic, qos=1) if not reason.is_failure else self.enqueue(None))
        client.on_subscribe = lambda *_args: self.enqueue(True)
        client.on_message = lambda _peer, _user, msg: self.receive(msg.payload)
        self.client, self.credentials = client, credentials
        self.inbox.queue.clear()
        try:
            client.connect(self.host, 9883, keepalive=30)
            if self.next_report(4) is not True:
                raise OSError("The printer refused its LAN session.")
        except Exception:
            self.__exit__(None, None, None)
            raise
        return self

    def __exit__(self, *_args):
        if self.client is not None:
            self.client.disconnect()
            connection = self.client.socket()
            if connection is not None:
                connection.close()

    def pump(self, timeout):
        """Handle the network traffic that arrives within the timeout, or right away when there is some."""
        from select import select

        connection = self.client.socket()
        if connection is None:
            raise OSError("The LAN connection dropped.")
        # Decrypted data can wait inside the TLS layer, where select() does not see it.
        waiting = connection.pending() > 0
        readable, writable, _ = select([connection], [connection] if self.client.want_write() else [], [],
                                       0 if waiting else timeout)
        result = self.client.loop_read() if readable or waiting else 0
        if not result and writable:
            result = self.client.loop_write()
        if result or self.client.loop_misc():
            raise OSError("The LAN connection dropped.")

    def keep_alive(self):
        """Keep the session open during a long transfer on another connection."""
        try:
            self.pump(0)
        except OSError:
            self.connect(self.credentials)

    def next_report(self, timeout):
        """Return the next report, or None when none arrives in time."""
        deadline = time.monotonic() + timeout
        while self.inbox.empty():
            remaining = deadline - time.monotonic()
            if self.client is None or remaining <= 0:
                return None
            self.pump(min(remaining, 1))
        return self.inbox.get_nowait()

    def enqueue(self, value):
        from queue import Full

        try:
            self.inbox.put_nowait(value)
        except Full:
            pass

    def receive(self, payload):
        if len(payload) > 262144:
            return
        try:
            report = json.loads(payload)
        except ValueError:
            return
        if isinstance(report, dict) and report.get("type"):
            self.enqueue(report)

    def publish(self, kind, action, data):
        from uuid import uuid4

        message_id = str(uuid4())
        result = self.client.publish(self.command_topic + kind, json.dumps({
            "type": kind, "action": action, "data": data,
            "timestamp": int(time.time() * 1000), "msgid": message_id,
        }), qos=1)
        if result.rc != 0:
            raise OSError("The LAN connection dropped.")
        return message_id

    def collect(self, timeout, complete):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            report = self.next_report(deadline - time.monotonic())
            if report is None:
                break
            if not isinstance(report, dict):
                continue
            accepted = (None, 0, 200) if report.get("type") in ("properties", "extfilbox") else (200,)
            if report.get("code") in accepted and isinstance(report.get("data"), dict):
                if report["type"] in ("print", "properties"):
                    # Progress and settings arrive in separate print reports, and properties one at a time.
                    self.reports.setdefault(report["type"], {}).update(report["data"])
                elif report["type"] != "multiColorBox" or report.get("action") == "getInfo":
                    # The other ACE reports, such as those of a color change, name only the slot in use.
                    self.reports[report["type"]] = report["data"]
            if complete(report):
                return report
        return None

    def refresh(self, needed=None):
        """Read the printer's state. With `needed`, return as soon as those reports are there."""
        types = {"info": "query", "tempature": "query", "fan": "query", "light": "query",
                 "multiColorBox": "getInfo", "axis": "query",
                 "extfilbox": "getInfo"}  # Answered as "reportInfo", but that is not a request
        for kind, action in types.items():
            self.publish(kind, action, {})
        # The same list as Anycubic Slicer Next. Some firmware does not answer it over LAN.
        self.publish("properties", "read", ["assistant_settings", "hardware_settings", "hotbed_settings",
                                            "option_settings", "head_channel_count", "camera"])

        def answered(_report):
            if needed:
                return needed <= self.reports.keys()
            missing = types.keys() - self.reports.keys()
            # The printer has nothing to say about the Rack while an ACE is connected.
            boxes = box_entries((self.reports.get("multiColorBox") or {}).get("multi_color_box"))
            return not missing or missing == {"extfilbox"} and any(map(connected_ace, boxes))

        self.collect(2.5, answered)
        if "info" not in self.reports:
            raise OSError("The printer did not report its LAN status.")
        if needed:
            return
        if "hardware_settings" not in self.reports.get("properties", {}) and self.idle():
            # Without an answer, every refresh waits, so this is short and skipped while a print is polled.
            self.collect(0.5, lambda _report: "hardware_settings" in self.reports.get("properties", {}))
        wanted = {"progress", "total_layers", "remaining"}
        job = self.reports["info"].get("project")
        if job and not wanted <= print_metrics(self.reports.get("print"), job).keys():
            # The printer answers this query only while a job exists.
            self.publish("print", "query", {})
            self.collect(1, lambda _report: wanted <= print_metrics(self.reports.get("print"), job).keys())

    def idle(self):
        return self.reports["info"].get("state") in ("free", "idle")

    def snapshot(self):
        info = self.reports["info"]
        job = info.get("project") or {}
        job_active = bool(job) and info.get("state") not in ("free", "idle")
        job_paused = job.get("pause") in (1, True) or job.get("state") in ("paused", "pause")
        activity = print_activity(job_active, job_paused, job)
        data = control_telemetry((self.reports.get("tempature"), self.reports.get("fan"), info))
        temperature = self.reports.get("tempature") or info.get("temp") or {}
        for field in ("curr_nozzle_temp", "curr_hotbed_temp"):
            value = api["_as_float"](temperature.get(field))
            if value is not None and isfinite(value) and value >= 0:
                data[field] = value
        lights = light_report({"data": self.reports.get("light")})
        boxes = box_entries((self.reports.get("multiColorBox") or {}).get("multi_color_box"))
        position = self.position()
        rack = rack_spool(self.reports.get("extfilbox") or {}, boxes)
        if not rack:
            rack = self.reports.get("extfilbox") or {}
            rack = rack.get("extfilbox") or rack
        return {
            "model": info.get("model") or self.discovery.get("modelName"),
            "firmware": info.get("version"), "cn": self.discovery.get("cn"),
            "state": info.get("state"), "readings": data, "light": lights.get(2),
            "material_boxes": material_boxes({}, boxes),
            "nozzle": reported_nozzle(self.reports.get("properties")),
            "speed_mode": print_speed_mode(self.reports.get("print"), job, info),
            "position": position, "rack": rack if isinstance(rack, dict) else {},
            "job": {"id": job.get("task_id", job.get("taskid")), "paused": job_paused,
                    "metrics": print_metrics(self.reports.get("print"), job),
                    "active": job_active, "activity": activity.get("activity"),
                    "name": job.get("filename") or job.get("file_name"),
                    "progress": activity.get("progress")},
        }

    def upload_stream(self, filename, handle, size):
        from http.client import HTTPConnection
        from urllib.parse import urlsplit
        from uuid import uuid4

        if (not filename.lower().endswith((".gcode", ".gcode.3mf"))
                or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9 ._()+-]{0,199}", filename)):
            raise ValueError("Choose an exported G-code file with a plain file name.")
        if not 0 < size <= 100 * 1024 * 1024:
            raise ValueError("The G-code file must be between 1 byte and 100 MiB.")
        upload = urlsplit(self.discovery.get("fileUploadurl") or "")
        if upload.path != "/gcode_upload" or not upload.query or (upload.port or 18910) != 18910:
            raise ValueError("The printer did not provide a LAN upload endpoint.")
        boundary = uuid4().hex
        head = (
            f'--{boundary}\r\nContent-Disposition: form-data; name="filename"\r\n\r\n{filename}\r\n'
            f'--{boundary}\r\nContent-Disposition: form-data; name="gcode"; filename="{filename}"\r\n'
            'Content-Type: application/octet-stream\r\n\r\n'
        ).encode("ascii")
        tail = f"\r\n--{boundary}--\r\n".encode("ascii")
        connection = HTTPConnection(self.host, 18910, timeout=30)
        try:
            connection.putrequest("POST", upload.path + "?" + upload.query)
            connection.putheader("Content-Type", f"multipart/form-data; boundary={boundary}")
            connection.putheader("X-File-Length", str(size))
            connection.putheader("Content-Length", str(len(head) + size + len(tail)))
            connection.endheaders(head)
            remaining = size
            while remaining:
                block = handle.read(min(65536, remaining))
                if not block:
                    raise OSError("The local file changed during upload.")
                connection.send(block)
                remaining -= len(block)
                self.keep_alive()
            connection.send(tail)
            response = connection.getresponse()
            result = json.loads(response.read(65537))
            if response.status != 200 or not isinstance(result, dict) or result.get("code") not in (0, 200):
                raise OSError("The printer did not confirm the upload.")
        finally:
            connection.close()
        stored = (result.get("data") or {}).get("gcode")
        return stored if isinstance(stored, str) and re.fullmatch(
            r"[A-Za-z0-9][A-Za-z0-9 ._()+-]{0,199}\.gcode", stored, re.I) else filename

    def position(self):
        data = self.reports.get("axis") or {}
        data = data.get("coordinates", data)
        return {axis: data[axis] for axis in ("x", "y", "z")
                if isinstance(data, dict) and type(data.get(axis)) in (int, float) and isfinite(data[axis])}

    def move(self, message):
        if message.get("direction") == "position":
            return bool(self.position())
        if not self.idle():
            raise ValueError("The printer must be idle to move an axis.")
        payload = motion_payload(message)
        if payload is None:
            raise ValueError("Invalid axis command.")
        if payload.get("manual"):
            return self.command("axis", "turnOff", None)
        if payload["axis"] == 3 and payload["move_type"] != 2:
            z = self.position().get("z")
            direction = 1 if payload["move_type"] else -1
            if z is None or not 0 <= z + direction * payload["distance"] <= KOBRA_Z_TRAVEL_MM:
                raise ValueError("The requested move exceeds Z travel or the position is unavailable.")
        if payload["axis"] == AXIS_IDS["xyz"]:
            return (self.command("axis", "move", {**payload, "axis": AXIS_IDS["xy"]}, 20) and
                    self.command("axis", "move", {**payload, "axis": AXIS_IDS["z"]}, 55))
        timeout = 55 if payload["axis"] == 3 and payload["move_type"] == 2 else 20
        return self.command("axis", "move", payload, timeout)

    def material_action(self, message):
        if not self.idle():
            raise ValueError("The printer must be idle for material controls.")
        requested = ace_order(message)
        if not requested:
            raise ValueError("Invalid material command.")
        order, payload = requested
        change = slot_change(message)
        if change:
            return self.set_slot(order, payload, change)
        actions = {1207: "setDry", 1208: "feedFilament"}
        if order not in actions:
            raise ValueError("This rack command is unavailable on LAN.")
        boxes = self.snapshot()["material_boxes"]
        if not any(box["index"] == payload["id"] for box in boxes):
            raise ValueError("The selected ACE is unavailable.")
        if order == 1207 and payload["drying_status"].get("target_temp", 0) > 55:
            raise ValueError("Choose a drying temperature of 55 °C or lower.")
        return self.command("multiColorBox", actions[order], {"multi_color_box": [payload]})

    def set_slot(self, order, payload, change):
        """Set the material and color of a slot, and return as soon as the printer reports them."""
        boxes = self.snapshot()["material_boxes"]
        if change["rack"]:
            if boxes:
                raise ValueError("The Rack can be set when no ACE is connected.")
            kind, query, data = "extfilbox", "getInfo", payload
        else:
            if not any(box["index"] == change["box"] for box in boxes):
                raise ValueError("The selected ACE is unavailable.")
            kind, query, data = "multiColorBox", "getInfo", {"multi_color_box": [payload]}

        def shown(report):
            values = report.get("data")
            if report.get("type") != kind or report.get("code") not in (None, 0, 200) or not isinstance(values, dict):
                return False
            if change["rack"]:
                values = values.get("extfilbox") or values
                return values.get("type") == change["material"] and values.get("color") == change["color"]
            return slot_changed(change, box_entries(values.get("multi_color_box")))

        def refused(report):
            # The Rack answers with a message ID of its own.
            return ((change["rack"] or report.get("msgid") == request) and report.get("type") == kind and
                    (report.get("state") == "failed" or report.get("code") not in (None, 0, 200)))

        request = self.publish(kind, "setInfo", data)
        deadline = time.monotonic() + SLOT_CHANGE_TIMEOUT
        while time.monotonic() < deadline:
            # Firmware need not answer the change itself, so ask for the slots too.
            self.publish(kind, query, {})
            report = self.collect(1, lambda report: refused(report) or shown(report))
            if report is None:
                continue
            if refused(report):
                raise ValueError(f"The printer refused {change['material']} for this slot (code {report.get('code')}).")
            if change["rack"]:
                self.reports[kind] = report["data"]
            for box in box_entries((self.reports.get("multiColorBox") or {}).get("multi_color_box")):
                for slot in box.get("slots") or []:
                    if not change["rack"] and box.get("id") == change["box"] and slot.get("index") == change["slot"]:
                        slot.update(type=change["material"], color=change["color"])
            return True
        return False

    def job_action(self, action):
        project = self.reports["info"].get("project") or {}
        task_id = project.get("task_id", project.get("taskid"))
        if action not in ("pause", "resume", "stop") or task_id is None:
            raise ValueError("The printer does not have a current job.")
        return self.command("print", action, {"taskid": str(task_id)})

    def command(self, kind, action, data, timeout=5):
        msgid = self.publish(kind, action, data)
        reply = self.collect(timeout, lambda report: report.get("msgid") == msgid and
                             report.get("type") == kind and report.get("state") in ("done", "success", "updated", "failed"))
        if reply is not None and (reply.get("state") == "failed" or reply.get("code") not in (None, 0, 200)):
            raise ValueError(f"The printer refused the LAN command (code {reply.get('code')}).")
        self.reports.clear()
        self.refresh()
        return reply is not None

    def set_speed(self, mode):
        if type(mode) is not int or mode not in PRINT_SPEED_MODES:
            raise ValueError("Invalid print speed.")
        project = self.reports["info"].get("project") or {}
        if not project or self.idle():
            raise ValueError("The print speed can only change during a print.")
        data = {"settings": {"print_speed_mode": mode}}
        # As in Anycubic Slicer Next, the print report's ID comes first. 0 means that a local job has no ID.
        reported = ((self.reports.get("print") or {}).get("taskid"), project.get("taskid"), project.get("task_id"))
        task_id = next((str(value) for value in reported if str(value or "0") != "0"), None)
        if task_id is not None:
            data["taskid"] = task_id
        self.command("print", "update", data)
        return self.snapshot()["speed_mode"] == mode

    def set_control(self, operation, name, value):
        if operation == "light" and type(value) is bool:
            kind, action = "light", "control"
            data = {"type": 2, "status": int(value), "brightness": 100 if value else 0}
        elif operation == "fan" and name in FAN_FIELDS and type(value) is int and 0 <= value <= 100:
            kind, action, data = "fan", "setSpeed", {FAN_FIELDS[name]: value}
        elif (operation == "temperature" and name in HEATER_FIELDS and type(value) is int
              and 0 <= value <= KOBRA_HEATER_MAX[name]):
            kind, action = "tempature", "set"
            _, field, heater_type = HEATER_FIELDS[name]
            data = {"type": heater_type, "target_nozzle_temp": 0, "target_hotbed_temp": 0, field: value}
        else:
            raise ValueError("Invalid LAN control value.")

        self.command(kind, action, data)
        snapshot = self.snapshot()
        reading = snapshot["light"] if operation == "light" else snapshot["readings"].get(
            FAN_FIELDS[name] if operation == "fan" else HEATER_FIELDS[name][1])
        return reading == value


LAST_PRINT_SAVE_INTERVAL = 60
LAST_PRINT_MAX_GAP = 90
MAX_FILAMENT_SPEED = 100  # mm/s, far above what the printer can melt
# Details that some polls of a running print miss, because the printer sends them in its own time.
KEPT_METRICS = ("elapsed", "filament_mm", "layer", "total_layers")


def total_filament(last, reported, now):
    """Add up a job's filament. The printer can restart its counter at a color change and later restore it."""
    base, previous = last.get("filament_base", 0), last.get("filament_reported", 0)
    if reported < previous / 2:
        base += previous
    elif base and reported >= base and reported - previous > MAX_FILAMENT_SPEED * (now - last["seen"] + 1):
        base = 0
    else:
        reported = max(reported, previous)
    return {"filament_base": base, "filament_reported": reported, "filament_mm": base + reported}


def track_last_print(page, host, job):
    """Remember the elapsed time and filament of the newest LAN job, which the printer drops when it ends."""
    last = api.get("_orc_lan_last_print") or {}
    if last.get("host") != host:
        last = {}
    now = time.time()
    if job["active"]:
        metrics = job["metrics"]
        used = {"elapsed": metrics["elapsed"]} if "elapsed" in metrics else {}
        same = (last and not last.get("ended") and (last.get("id"), last.get("name")) == (job["id"], job["name"])
                and used.get("elapsed", inf) >= last.get("elapsed", 0))
        if "filament_mm" in metrics:
            used.update(total_filament(last if same else {}, metrics["filament_mm"], now))
            if same and used["filament_base"] != last.get("filament_base", 0):
                log_lan(page, f"the filament counter went from {last.get('filament_reported')} mm to "
                              f"{metrics['filament_mm']} mm after {metrics.get('elapsed')} min.")
            metrics["filament_mm"] = used["filament_mm"]
        kept = {key: (metrics[key], now) for key in KEPT_METRICS if key in metrics}
        save = not same or now - last.get("saved", 0) >= LAST_PRINT_SAVE_INTERVAL
        last = {**(last if same else {"host": host, "id": job["id"], "name": job["name"]}), **used, "seen": now}
    elif last and not last.get("ended"):
        # The job may have run on unseen, for example while Orc Slicer was closed.
        last = {**last, "ended": True, "partial": now - last["seen"] > LAST_PRINT_MAX_GAP}
        save = True
    else:
        save = False
    api["_orc_lan_metrics"] = {**(api.get("_orc_lan_metrics") or {} if same else {}), **kept} if job["active"] else {}
    if save:
        last["saved"] = now
        lan_preferences(page, orc_lan_last_print=last)
    api["_orc_lan_last_print"] = last


def lan_status(snapshot=None):
    snapshot = snapshot or {}
    readings = snapshot.get("readings", {})
    job = snapshot.get("job", {})
    active = job.get("active", False)
    paused = job.get("paused", False)
    online = bool(snapshot)
    current = {"state": snapshot.get("state"), "activity": job.get("activity"),
               "speed_mode": snapshot.get("speed_mode")}
    if active:
        current.update(file=job.get("name"), progress=job.get("progress"))
        metrics = job.get("metrics", {})
        if job.get("activity") in ("Printing", "Paused"):
            metrics = {**{key: value for key, (value, seen) in (api.get("_orc_lan_metrics") or {}).items()
                          if time.time() - seen <= LAST_PRINT_MAX_GAP}, **metrics}
        fill_print_gaps(current, metrics)
    else:
        last = api.get("_orc_lan_last_print") or {}
        current.update(elapsed=last.get("elapsed"), filament_mm=last.get("filament_mm"),
                       last_print_partial=last.get("partial", False))
    return {
        "type": "status", "transport": "lan", "login": True, "monitoring": online,
        "printer": {"name": snapshot.get("model"), "model": snapshot.get("model"), "online": online},
        "mqtt": {"connected": online, "last_message": 0 if online else None, "stale": False},
        "temps": {"nozzle": readings.get("curr_nozzle_temp"), "bed": readings.get("curr_hotbed_temp"),
                  "nozzle_target": readings.get("target_nozzle_temp"), "bed_target": readings.get("target_hotbed_temp")},
        "control_telemetry": readings, "printing": active,
        "print": current,
        "job": {"id": job.get("id"), "active": active, "paused": paused,
                "can_pause": active and not paused, "can_resume": active and paused, "can_stop": active},
    }


LAN_REQUEST_LIMIT = 120


def lan_busy(page):
    """Whether a LAN request is running. One that never returned must not block every later one."""
    started = getattr(page, "_schnitt_lan_busy", None)
    return bool(started) and time.monotonic() - started[0] < LAN_REQUEST_LIMIT


def log_lan(page, text):
    """Write a LAN problem to the Python log, once until it changes."""
    if text and getattr(page, "_schnitt_lan_logged", None) != text:
        import sys

        print(time.strftime("%H:%M:%S"), "Kobra LAN:", text, file=sys.stderr)
    page._schnitt_lan_logged = text


def stuck_lan_request(page):
    """Describe where a request that never returned is waiting."""
    import sys
    import traceback

    stuck = getattr(page, "_schnitt_lan_busy", None)
    if not stuck or len(stuck) < 2:
        return None
    frame = sys._current_frames().get(stuck[1])
    return "a request did not return.\n" + "".join(traceback.format_stack(frame)) if frame else "a request was lost."


def dispatch_lan(page, message):
    host = message.get("host")
    action = message["type"]
    mode = api.get("_orc_lan_mode")

    claim = [time.monotonic()]

    def result(status, **fields):
        if api.get("_orc_lan_mode") is mode:
            page.post_message({"type": "schnitt_device_result", "transport": "lan", "host": host,
                               "action": action, "status": status, **fields})

    if lan_busy(page):
        result("busy")
        return
    stuck = stuck_lan_request(page)
    if stuck:
        log_lan(page, stuck)

    def work():
        claim.append(api["threading"].get_ident())
        try:
            address = lan_address(host)
            with KobraLan(address) as printer:
                confirmed = None
                operation = message.get("operation")
                change = slot_change(message) if action == "schnitt_device_ace" else None
                announce_slot(page, change, "changing", transport="lan")
                printer.refresh({"info", "multiColorBox"} if change else None)
                if operation == "job":
                    confirmed = printer.job_action(message.get("name"))
                elif action == "schnitt_device_motion":
                    confirmed = printer.move(message)
                elif action == "schnitt_device_ace":
                    confirmed = printer.material_action(message)
                    if change:
                        if confirmed and api.get("_orc_lan_mode") is mode:
                            announce_slot(page, change, "changed", transport="lan")
                        # The rest of the readings, which the change did not wait for.
                        printer.refresh()
                elif action == "schnitt_device_fan":
                    confirmed = printer.set_control("fan", message.get("fan"), message.get("speed"))
                elif action == "schnitt_device_temperature":
                    confirmed = printer.set_control("temperature", message.get("heater"), message.get("temperature"))
                elif action == "schnitt_device_speed":
                    confirmed = printer.set_speed(message.get("mode"))
                elif action == "schnitt_device_light" and message.get("toggle"):
                    light = printer.snapshot()["light"]
                    if not isinstance(light, bool):
                        raise ValueError("The printer did not report the light state.")
                    confirmed = printer.set_control("light", None, not light)
                snapshot = printer.snapshot()
            status = "ok"
            rack = snapshot["rack"]
            fields = {
                "printer_id": 20029, "model": snapshot["model"], "cn": snapshot["cn"],
                "firmware": snapshot["firmware"], "enabled": snapshot["light"],
                "heater_limits": {heater: [1, limit] for heater, limit in KOBRA_HEATER_MAX.items()},
                "motion_ready": snapshot["state"] in ("free", "idle"),
                "control_telemetry": snapshot["readings"], "material_boxes": snapshot["material_boxes"],
                "rack": rack_reading(rack),
                "nozzle": snapshot["nozzle"], "coordinates": snapshot["position"], "confirmed": confirmed,
            }
            if api.get("_orc_lan_mode") is mode and page._schnitt_lan_busy is claim:
                api["_orc_lan_target"] = (mode, host)
                lan_preferences(page, orc_lan_host=address)
                track_last_print(page, address, snapshot["job"])
                page.post_message({"type": "schnitt_print_target", "lan": True, "host": host})
                api["_orc_lan_status"] = lan_status(snapshot)
                page.post_message(api["_orc_lan_status"])
        except ImportError:
            status, fields = "missing_dependency", {}
        except PermissionError:
            status, fields = "permission_required", {}
        except (ValueError, KeyError, TypeError) as error:
            detail = str(error) if type(error) is ValueError else f"{type(error).__name__}: {error}"
            status, fields = "failed", {"detail": detail[:200]}
        except Exception as error:
            status, fields = "unavailable", {"detail": f"{type(error).__name__}: {error}"[:200]}
        if page._schnitt_lan_busy is not claim:
            return
        page._schnitt_lan_busy = None
        if status == "ok":
            log_lan(page, None)
        else:
            log_lan(page, f"{action} {status}. {fields.get('detail', '')}")
        if status == "unavailable" and api.get("_orc_lan_mode") is mode:
            api["_orc_lan_target"] = None
            page.post_message({"type": "schnitt_print_target", "lan": True})
            api["_orc_lan_status"] = lan_status()
            page.post_message(api["_orc_lan_status"])
        page._schnitt_lan_error = status
        result(status, **fields)

    page._schnitt_lan_busy = claim
    try:
        api["threading"].Thread(target=work, name="orc-kobra-lan", daemon=True).start()
    except Exception:
        page._schnitt_lan_busy = None
        result("unavailable")

def flv_avc_packets(stream):
    """Yield the AVC decoder configuration and video samples from the printer's FLV feed."""
    def read(size):
        data = stream.read(size)
        if len(data) != size:
            raise EOFError("The camera stream ended.")
        return data

    header = read(9)
    offset = int.from_bytes(header[5:9], "big")
    if header[:3] != b"FLV" or not 9 <= offset <= 4096:
        raise ValueError("Invalid FLV camera stream.")
    read(offset - 9 + 4)
    while True:
        tag = read(11)
        size = int.from_bytes(tag[1:4], "big")
        if size > 2 * 1024 * 1024:
            raise ValueError("Camera packet is too large.")
        data = read(size)
        read(4)
        if tag[0] != 9 or len(data) < 5:
            continue
        if data[0] & 15 != 7:
            raise ValueError("Unsupported camera codec.")
        payload = data[5:]
        if data[1] == 0 and len(payload) >= 7:
            yield {"kind": "config", "codec": "avc1." + payload[1:4].hex()}, payload
        elif data[1] == 1 and payload:
            dts = (tag[7] << 24) | int.from_bytes(tag[4:7], "big")
            pts = dts + int.from_bytes(data[2:5], "big", signed=True)
            yield {"kind": "frame", "key": data[0] >> 4 == 1, "timestamp": pts * 1000, "decode_timestamp": dts}, payload


def camera_mp4_init(configuration):
    from struct import pack

    def box(kind, *contents):
        payload = b"".join(contents)
        return pack(">I4s", len(payload) + 8, kind) + payload

    def full(kind, *contents):
        return box(kind, bytes(4), *contents)

    matrix = pack(">9I", 65536, 0, 0, 0, 65536, 0, 0, 0, 1073741824)
    width, height = 1920, 1080
    mvhd = full(b"mvhd", pack(">5IHH", 0, 0, 1000, 0, 65536, 256, 0),
                bytes(8), matrix, bytes(24), pack(">I", 2))
    tkhd = box(b"tkhd", bytes.fromhex("00000007"), pack(">5I", 0, 0, 1, 0, 0),
               bytes(16), matrix, pack(">2I", width << 16, height << 16))
    mdhd = full(b"mdhd", pack(">4IHH", 0, 0, 1000, 0, 0x55c4, 0))
    hdlr = full(b"hdlr", bytes(4), b"vide", bytes(12), b"VideoHandler\0")
    vmhd = box(b"vmhd", bytes.fromhex("00000001"), bytes(8))
    dinf = box(b"dinf", full(b"dref", pack(">I", 1), box(b"url ", bytes.fromhex("00000001"))))
    avc1 = box(b"avc1", bytes(6), pack(">H", 1), bytes(16), pack(">2H", width, height),
               pack(">3IH", 0x480000, 0x480000, 0, 1), bytes(32), pack(">HH", 24, 65535),
               box(b"avcC", configuration))
    stbl = box(b"stbl", full(b"stsd", pack(">I", 1), avc1),
               *(full(kind, bytes(4)) for kind in (b"stts", b"stsc", b"stco")),
               full(b"stsz", bytes(8)))
    trak = box(b"trak", tkhd, box(b"mdia", mdhd, hdlr, box(b"minf", vmhd, dinf, stbl)))
    trex = full(b"trex", pack(">5I", 1, 1, 0, 0, 0))
    return box(b"ftyp", b"isom", bytes(4), b"isomiso6avc1mp41") + box(b"moov", mvhd, trak, box(b"mvex", trex))


def camera_mp4_frame(data, sequence, timestamp, duration, composition_offset, key):
    from struct import pack

    def box(kind, payload):
        return pack(">I4s", len(payload) + 8, kind) + payload

    mfhd = box(b"mfhd", bytes(4) + pack(">I", sequence))
    tfhd = box(b"tfhd", bytes.fromhex("00020000") + pack(">I", 1))
    tfdt = box(b"tfdt", bytes.fromhex("01000000") + pack(">Q", timestamp))

    def moof(offset):
        flags = 0x02000000 if key else 0x01010000
        trun = box(b"trun", bytes.fromhex("01000f01") +
                   pack(">5Ii", 1, offset, duration, len(data), flags, composition_offset))
        return box(b"moof", mfhd + box(b"traf", tfhd + tfdt + trun))

    return moof(len(moof(0)) + 8) + box(b"mdat", data)


def stream_lan_camera(host, active, output):
    from base64 import b64encode
    from http.client import HTTPConnection
    from urllib.parse import urlsplit

    with KobraLan(host) as printer:
        # The camera service normally advertises this HTTP-FLV path in LAN discovery.
        stream = urlsplit(printer.discovery.get("rtspUrl") or "")
        if stream.scheme != "http" or stream.port != 18088 or stream.path != "/flv":
            raise ValueError("The printer did not advertise a supported LAN camera.")
        printer.publish("video", "startCapture", {})
        try:
            connection = HTTPConnection(host, 18088, timeout=5)
            try:
                path = stream.path + ("?" + stream.query if stream.query else "")
                connection.request("GET", path)
                response = connection.getresponse()
                if response.status != 200:
                    raise OSError("The printer refused the LAN camera stream.")
                origin = None
                previous = None
                sequence = 0
                for packet, data in flv_avc_packets(response):
                    if not active():
                        break
                    printer.keep_alive()
                    if packet["kind"] == "config":
                        output(kind="config", codec=packet["codec"],
                               data=b64encode(camera_mp4_init(data)).decode("ascii"))
                        origin = previous = None
                        continue
                    if previous is not None:
                        prior, sample = previous
                        dts = prior["decode_timestamp"]
                        duration = min(1000, max(1, packet["decode_timestamp"] - dts))
                        sequence += 1
                        fragment = camera_mp4_frame(sample, sequence, dts - origin, duration,
                                                    prior["timestamp"] // 1000 - dts, prior["key"])
                        output(kind="frame", data=b64encode(fragment).decode("ascii"))
                    if origin is None:
                        if not packet["key"]:
                            continue
                        origin = packet["decode_timestamp"]
                    previous = packet, data
            finally:
                connection.close()
        finally:
            sent = printer.publish("video", "stopCapture", {})
            printer.collect(1, lambda report: report.get("msgid") == sent)


def dispatch_lan_camera(page, message):
    mode = api.get("_orc_lan_mode")
    request_id = message.get("request_id")
    operation = message.get("operation")
    current = getattr(page, "_orc_lan_camera", None)
    if mode is None or type(request_id) is not int:
        return
    if operation != "camera_start":
        if current and current["id"] == request_id:
            if operation == "camera_stop":
                current["stop"].set()
            else:
                current["deadline"] = time.monotonic() + 15
        return

    def output(**fields):
        if api.get("_orc_lan_mode") is mode:
            page.post_message({"type": "schnitt_lan_camera", "request_id": request_id, **fields})

    if current:
        output(kind="error", error="The previous camera stream is closing. Try again.")
        return
    session = {"id": request_id, "stop": api["threading"].Event(), "deadline": time.monotonic() + 15}
    page._orc_lan_camera = session

    def active():
        return (not session["stop"].is_set() and api.get("_orc_lan_mode") is mode and
                time.monotonic() < session["deadline"])

    def worker():
        try:
            stream_lan_camera(lan_address(message.get("host")), active, output)
        except PermissionError:
            if active():
                output(kind="error", error="Approve the LAN camera permission and press Play again.")
        except Exception:
            if active():
                output(kind="error", error="The printer’s LAN camera stream could not be opened.")
        finally:
            page._orc_lan_camera = None
            output(kind="stopped")

    try:
        api["threading"].Thread(target=worker, name="orc-kobra-camera", daemon=True).start()
    except Exception:
        page._orc_lan_camera = None
        output(kind="error", error="The LAN camera could not start.")

def lan_print_mapping(data, material_boxes):
    match = re.search(rb"(?m)^; paint_info = ([^\r\n]+)", data[:1024 * 1024])
    if not match:
        raise ValueError("Re-slice the plate to include Anycubic filament information.")
    paints = json.loads(match.group(1))
    if not isinstance(paints, list) or not paints:
        raise ValueError("The plate has no filament information.")
    if not material_boxes:
        if len(paints) != 1:
            raise ValueError("This plate requires an ACE with matching loaded filaments.")
        return {"use_ams": False}
    mapping = []
    for paint in paints:
        color = paint["paint_color"]
        material = paint["material_type"]
        matches = []
        for box in material_boxes:
            for slot in box["slots"]:
                actual = slot.get("color")
                if same_material(material, slot.get("material")) and actual and max(
                        abs(a - b) for a, b in zip(color, actual)) <= 48:
                    matches.append((box["index"] * 4 + slot["index"], actual, slot["material"] == material))
        matches = [slot for slot in matches if slot[1] == color] or matches
        matches = [slot for slot in matches if slot[2]] or matches
        if len(matches) != 1:
            raise ValueError(f"Match the sliced {material} color to exactly one loaded ACE slot.")
        index, actual, _same_name = matches[0]
        mapping.append({"paint_index": paint["paint_index"], "ams_index": index,
                        "paint_color": color, "ams_color": actual, "material_type": material})
    return {"use_ams": True, "ams_box_mapping": mapping}


def install_lan_print_bridge():
    if api.get("_orc_lan_print_bridge"):
        return
    handler = api.get("_BridgeHandler")
    if handler is None:
        return
    original_upload = handler._upload

    def upload(request):
        if api.get("_orc_lan_mode") is None:
            return original_upload(request)
        target = api.get("_orc_lan_target")
        if not target or target[0] is not api.get("_orc_lan_mode"):
            request._error(409, "Connect to the Kobra in LAN Printer before sending the plate.")
            return
        if not api["_begin_upload"]():
            request._error(409, "Another print upload is running.")
            return
        try:
            from io import BytesIO

            length = int(request.headers.get("Content-Length", 0))
            if not 0 < length <= 101 * 1024 * 1024:
                raise ValueError("The LAN upload is empty or too large.")
            body = request.rfile.read(length)
            if len(body) != length:
                raise ValueError("The LAN upload was cut short.")
            fields = api["_parse_multipart_form"](request.headers.get("Content-Type", ""), body)
            item = fields.get("file") or {}
            name = str(item.get("filename") or "").replace("\\", "/").rsplit("/", 1)[-1]
            data = item.get("data")
            if not data:
                raise ValueError("No sliced file was sent.")
            if name.lower().endswith(".gcode.3mf"):
                data = api["_gcode_from_3mf"](data, api["_field_value"](fields, "plateindex"))
                name = name[:-4]
            start = api["_field_value"](fields, "print").casefold() in ("true", "1", "yes", "on")
            with KobraLan(lan_address(target[1])) as printer:
                printer.refresh()
                if start and printer.reports["info"].get("state") not in ("free", "idle"):
                    raise ValueError("The selected Kobra is busy.")
                if start:
                    if "multiColorBox" not in printer.reports:
                        raise ValueError("The printer did not report its filament setup.")
                    mapping = lan_print_mapping(data, printer.snapshot()["material_boxes"])
                if api.get("_orc_lan_target") != target:
                    raise ValueError("The selected LAN printer changed.")
                stored = printer.upload_stream(name, BytesIO(data), len(data))
                api.setdefault("_orc_sliced_layers", {})[stored] = sliced_layers(data)
                if start:
                    printer.reports.clear()
                    printer.refresh()
                    if api.get("_orc_lan_target") != target:
                        raise ValueError("The selected LAN printer changed. The file was uploaded without starting.")
                    if (printer.reports["info"].get("state") not in ("free", "idle") or
                            "multiColorBox" not in printer.reports or
                            lan_print_mapping(data, printer.snapshot()["material_boxes"]) != mapping):
                        raise ValueError("The printer or its filament setup changed during the upload.")
                    job = {"taskid": "-1", "filename": stored, "filepath": "/", "filetype": 1,
                           "file_key": "", "file_name": "", "project_type": 1,
                           "task_settings": {"ai_detect": 0, "camera_timelapse": 0},
                           "ams_settings": mapping}
                    msgid = printer.publish("print", "start", job)
                    reply = printer.collect(12, lambda report: report.get("msgid") == msgid and
                                             report.get("type") == "print" and report.get("action") == "start")
                    if reply and (reply.get("code") != 200 or reply.get("state") in ("failed", "error")):
                        raise ValueError("The printer refused the LAN print start.")
                    if not reply:
                        # Some firmware reports the new local job without echoing the request ID.
                        printer.reports.clear()
                        printer.refresh()
                        current = printer.snapshot()["job"]
                        if not current["active"] or current["name"] != stored:
                            raise ValueError("The file uploaded, but the printer did not confirm print start.")
                    announce_print("lan", stored, sliced_filament(data), mapping)
            request._send_json(201, {"done": True, "files": {"local": {
                "name": stored, "origin": "local", "path": stored}}})
        except ValueError as error:
            request._error(409, str(error))
        except Exception:
            request._error(502, "The Kobra LAN transfer could not be completed.")
        finally:
            api["_end_upload"]()

    handler._upload = upload
    api["_orc_lan_print_bridge"] = True
