#include "FilamentTracker.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>
#include <boost/thread/thread.hpp>
#include <nlohmann/json.hpp>
#include <wx/app.h>
#include <wx/event.h>
#include <wx/timer.h>
#include <wx/utils.h>

#include "DeviceCore/DevDefs.h"
#include "DeviceCore/DevExtruderSystem.h"
#include "DeviceCore/DevFilaSystem.h"
#include "DeviceCore/DevManager.h"
#include "DeviceManager.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "KobraCloudPrintHost.hpp"
#include "MainFrame.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/Http.hpp"

namespace Slic3r { namespace GUI {

namespace {

using json = nlohmann::json;

// The bundled plugin serves one Kobra S1 Max at a time, and names it differently over the LAN and the cloud. A single
// key keeps the assigned spools when the connection changes.
const std::string KOBRA = "kobra";
// The spool holder outside of the ACE or AMS, numbered as Bambu printers do.
const std::string EXTERNAL_SLOT = "255:0";

constexpr int          TICK_MS         = 5000;
constexpr std::int64_t IDLE_CONFIRMED  = 30;  // s without a job before a print counts as over, since reports can skip it
constexpr std::int64_t KOBRA_POLL      = 20;  // s, when the Device page doesn't ask by itself
constexpr std::int64_t KOBRA_IDLE_POLL = 60;  // s
constexpr std::time_t  CATALOG_MAX_AGE = 7 * 24 * 3600; // s
constexpr size_t       CATALOG_RESULTS = 60;

std::int64_t now() { return static_cast<std::int64_t>(std::time(nullptr)); }

std::string text(const json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool flag(const json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_boolean() && it->get<bool>();
}

double number(const json& object, const char* key, double fallback)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_number() ? it->get<double>() : fallback;
}

const json& part(const json& object, const char* key)
{
    static const json empty = json::object();
    const auto        it    = object.find(key);
    return it != object.end() && it->is_object() ? *it : empty;
}

std::string hex_color(const json& channels)
{
    if (!channels.is_array() || channels.size() != 3 ||
        !std::all_of(channels.begin(), channels.end(), [](const json& channel) { return channel.is_number_integer(); }))
        return {};
    return (boost::format("#%02X%02X%02X") % std::clamp(channels[0].get<int>(), 0, 255) % std::clamp(channels[1].get<int>(), 0, 255) %
            std::clamp(channels[2].get<int>(), 0, 255))
        .str();
}

std::vector<PrinterSlot> kobra_slots(const json& boxes, const json& rack)
{
    std::vector<PrinterSlot> slots;
    for (const json& box : boxes) {
        const int unit = static_cast<int>(number(box, "index", -1));
        const auto entries = box.find("slots");
        if (unit < 0 || entries == box.end() || !entries->is_array())
            continue;
        for (const json& entry : *entries) {
            const int index = static_cast<int>(number(entry, "index", -1));
            if (index < 0)
                continue;
            const auto color = entry.find("color");
            slots.push_back({std::to_string(unit) + ":" + std::to_string(index),
                             (boost::format(_u8L("ACE %1%, slot %2%")) % (unit + 1) % (index + 1)).str(), text(entry, "material"),
                             color == entry.end() ? std::string() : hex_color(*color)});
        }
    }
    if (slots.empty()) {
        const auto color = rack.find("color");
        slots.push_back({EXTERNAL_SLOT, _u8L("Spool holder"), text(rack, "type"), color == rack.end() ? std::string() : hex_color(*color)});
    }
    return slots;
}

std::string preset_label(const Preset& preset) { return preset.alias.empty() ? preset.name : preset.alias; }

FilamentTracker* tracker()
{
    return wxTheApp && !wxGetApp().is_closing() && wxGetApp().mainframe ? wxGetApp().mainframe->filament_tracker() : nullptr;
}

} // namespace

std::string kobra_material_type(const std::string& type)
{
    std::string name;
    for (const char c : type)
        name += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (name.rfind("PA", 0) == 0 || name == "NYLON")
        return name.find("CF") != std::string::npos ? "PACF" : "PA";
    if (name == "PLA SE")
        return name;
    // The ACE has no composites or blends, so a filament such as PLA+ or PETG-CF goes by its base polymer.
    static const std::array<const char*, 6> bases = {"PLA", "PETG", "ABS", "ASA", "HIPS", "PC"};
    for (const std::string base : bases)
        if (name.rfind(base, 0) == 0 && (name.size() == base.size() || !std::isalpha(static_cast<unsigned char>(name[base.size()]))))
            return base;
    return {};
}

KobraFilamentUpdate parse_kobra_filament_update(const json& message)
{
    KobraFilamentUpdate update;
    if (!message.is_object())
        return update;
    const std::string type = text(message, "type");

    if (type == "orc_print_started") {
        update.started_file = text(message, "file");
        update.started.emplace();
        const auto filaments = message.find("filaments");
        if (filaments != message.end() && filaments->is_array())
            for (const json& filament : *filaments) {
                const int slot = static_cast<int>(number(filament, "slot", -1));
                update.started->push_back({slot < 0 ? EXTERNAL_SLOT : std::to_string(slot / 4) + ":" + std::to_string(slot % 4),
                                           number(filament, "grams", 0)});
            }
        return update;
    }

    if (type == "schnitt_device_result" || type == "schnitt_filament_slots") {
        const bool lan = text(message, "transport") == "lan";
        if (text(message, "action") == "schnitt_device_ace")
            update.ace_status = text(message, "status") == "ok" && message.contains("confirmed") && message["confirmed"] == false ?
                                    "unconfirmed" :
                                    text(message, "status");
        const auto boxes = message.find(type == "schnitt_filament_slots" ? "boxes" : "material_boxes");
        if (text(message, "status") != "ok" || boxes == message.end() || !boxes->is_array())
            return update;
        update.slots = kobra_slots(*boxes, part(message, "rack"));
        for (const json& box : *boxes)
            if (const int slot = static_cast<int>(number(box, "loaded_slot", -1)); slot >= 0)
                update.loaded_slot = std::to_string(static_cast<int>(number(box, "index", 0))) + ":" + std::to_string(slot);
        if (boxes->empty())
            update.loaded_slot = EXTERNAL_SLOT;
        const auto id = message.find("printer_id");
        if (!lan && id != message.end() && id->is_number_integer())
            update.cloud_printer = id->get<std::int64_t>();
        return update;
    }

    if (type == "status") {
        const bool  lan     = text(message, "transport") == "lan";
        const json& job     = part(message, "job");
        const json& print   = part(message, "print");
        const bool  active  = flag(job, "active");
        // Without a connection the plugin shows no job, which says nothing about the print.
        if (!flag(message, "login") || !flag(part(message, "printer"), "online") || (!lan && !active && !flag(job, "known")))
            return update;
        PrintReport report;
        report.active = active;
        if (active) {
            report.file = text(print, "file");
            if (report.file.empty())
                report.file = text(job, "file");
            if (lan && !report.file.empty())
                report.key = "lan:" + report.file;
            else if (!lan && job.contains("id") && job["id"].is_number_integer())
                report.key = "cloud:" + job["id"].dump();
            // The steps before the print have a progress of their own.
            const std::string activity = text(print, "activity");
            if (activity == "Printing" || activity == "Paused")
                report.fraction = number(print, "progress", -100) / 100;
            report.filament_mm = number(print, "filament_mm", -1);
        }
        update.report = std::move(report);
    }
    return update;
}

FilamentTracker::FilamentTracker()
    : m_inventory((boost::filesystem::path(data_dir()) / "filament_inventory.json").string()), m_timer(this)
{
    Bind(wxEVT_TIMER, &FilamentTracker::on_timer, this, m_timer.GetId());
    m_timer.Start(TICK_MS);
}

FilamentTracker::~FilamentTracker() { m_timer.Stop(); }

void FilamentTracker::on_kobra_message(const std::string& message)
{
    static const std::array<const char*, 4> types = {"\"status\"", "\"schnitt_device_result\"", "\"schnitt_filament_slots\"",
                                                     "\"orc_print_started\""};
    if (!wxTheApp || std::none_of(types.begin(), types.end(), [&](const char* type) { return message.find(type) != std::string::npos; }))
        return;
    json parsed = json::parse(message, nullptr, false);
    if (!parsed.is_object())
        return;
    wxGetApp().CallAfter([parsed = std::move(parsed)] {
        if (FilamentTracker* self = tracker())
            self->handle_kobra_message(parsed);
    });
}

void FilamentTracker::handle_kobra_message(const json& message)
{
    KobraFilamentUpdate update  = parse_kobra_filament_update(message);
    bool                changed = false;

    if (update.cloud_printer)
        m_kobra_cloud_printer = update.cloud_printer;
    if (update.slots) {
        // A report without the ACE during a print is a gap in the readings, not a changed printer.
        const bool gap = m_inventory.has_active_print(KOBRA) && update.loaded_slot == EXTERNAL_SLOT && !m_kobra_loaded_slot.empty() &&
                         m_kobra_loaded_slot != EXTERNAL_SLOT;
        if (!gap) {
            changed |= m_inventory.set_printer_slots(KOBRA, "Anycubic Kobra S1 Max", std::move(*update.slots));
            if (!update.loaded_slot.empty())
                m_kobra_loaded_slot = update.loaded_slot;
        }
    }
    if (update.started) {
        m_idle_since.erase(KOBRA);
        m_inventory.start_print(KOBRA, update.started_file, std::move(*update.started), now());
        changed = true;
    }
    if (update.report) {
        m_kobra_heard_from         = now();
        update.report->loaded_slot = m_kobra_loaded_slot;
        std::int64_t time          = m_kobra_heard_from;
        if (update.report->active || !m_inventory.has_active_print(KOBRA)) {
            m_idle_since.erase(KOBRA);
            changed |= m_inventory.report_print(KOBRA, *update.report, time);
        } else {
            const std::int64_t since = m_idle_since.emplace(KOBRA, time).first->second;
            if (time - since >= IDLE_CONFIRMED)
                changed |= m_inventory.report_print(KOBRA, *update.report, since);
        }
    }
    if (!update.ace_status.empty() && m_kobra_slot_pending) {
        m_kobra_slot_pending = false;
        const bool ok        = update.ace_status == "ok" || update.ace_status == "ace_requested";
        send_notice(ok, ok ? _u8L("The color and material were sent to the printer.") :
                             update.ace_status == "ace_not_idle" ?
                             _u8L("The spool is assigned, but the printer is busy. Set the color and material of the slot when it is idle.") :
                             _u8L("The spool is assigned, but the printer did not accept the color and material. Check the slot on the Device page."));
    }
    if (changed)
        send_state();
}

void FilamentTracker::on_timer(wxTimerEvent&)
{
    if (wxGetApp().is_closing())
        return;
    poll_device_printers();
    poll_kobra();
}

void FilamentTracker::poll_kobra()
{
    // The Device page asks for updates while it is open. This follows a print when it is not.
    const bool active = m_inventory.has_active_print(KOBRA);
    if (!active && !kobra_s1_max_preset_selected())
        return;
    const std::int64_t time     = now();
    const std::int64_t interval = active ? KOBRA_POLL : KOBRA_IDLE_POLL;
    if (time - m_kobra_heard_from < interval || time - m_kobra_asked < interval)
        return;
    const std::string target = kobra_cloud_selected_printer();
    if (target.rfind("lan:", 0) == 0) {
        m_kobra_asked = time;
        send_kobra_plugin_message(json({{"type", "schnitt_device_info"}, {"transport", "lan"}, {"host", target.substr(4)}}).dump());
    } else if (active && !target.empty() && !wxGetApp().app_config->get_stealth_mode()) {
        m_kobra_asked = time;
        send_kobra_plugin_message(json({{"type", "poll"}}).dump());
    }
}

bool FilamentTracker::update_slots(MachineObject& machine, const std::string& printer)
{
    std::vector<PrinterSlot> slots;
    const auto               add = [&slots](std::string id, std::string label, DevAmsTray& tray, bool loaded) {
        std::string color = tray.color.size() >= 6 ? "#" + tray.color.substr(0, 6) : std::string();
        slots.push_back({std::move(id), std::move(label), loaded ? tray.get_filament_type() : std::string(), loaded ? color : std::string()});
    };
    if (const auto system = machine.GetFilaSystem())
        for (const auto& [unit_id, unit] : system->GetAmsList()) {
            if (!unit)
                continue;
            for (const auto& [tray_id, tray] : unit->GetTrays()) {
                if (!tray)
                    continue;
                int slot = 0;
                try {
                    slot = std::stoi(tray_id) + 1;
                } catch (const std::exception&) {
                    continue;
                }
                add(unit_id + ":" + tray_id, (boost::format(_u8L("%1%, slot %2%")) % into_u8(unit->GetDisplayName()) % slot).str(), *tray,
                    tray->is_exists);
            }
        }
    for (DevAmsTray& tray : machine.vt_slot)
        add(tray.id + ":0", _u8L("Spool holder"), tray, true);
    return !slots.empty() && m_inventory.set_printer_slots(printer, machine.get_dev_name(), std::move(slots));
}

void FilamentTracker::poll_device_printers()
{
    DeviceManager* devices = wxGetApp().getDeviceManager();
    if (!devices)
        return;
    bool changed = false;
    for (const auto& [dev_id, machine] : devices->get_my_machine_list()) {
        if (!machine || !machine->is_connected() || machine->print_status.empty())
            continue;
        const std::string printer = "device:" + dev_id;
        changed |= update_slots(*machine, printer);
        PrintReport report;
        report.active = MachineObject::is_in_printing_status(machine->print_status);
        // A print that was not sent from here has a known weight when Bambu's cloud describes it.
        const double weight = machine->slice_info ? machine->slice_info->weight : 0;
        if (!m_inventory.has_active_print(printer) && (!report.active || !(weight > 0)))
            continue;
        report.finished = machine->print_status == "FINISH";
        report.key      = machine->subtask_name.empty() ? std::string() : "device:" + machine->subtask_name;
        report.file     = machine->subtask_name;
        report.fraction = machine->mc_print_percent / 100.;
        if (weight > 0)
            report.filament_g = weight * report.fraction;
        if (const DevExtderSystem* extruders = machine->GetExtderSystem())
            if (const std::string unit = extruders->GetCurrentAmsId(); !unit.empty())
                report.loaded_slot = unit + ":" + (devPrinterUtil::IsVirtualSlot(unit) ? "0" : extruders->GetCurrentSlotId());
        changed |= m_inventory.report_print(printer, report, now());
    }
    if (changed)
        send_state();
}

void FilamentTracker::expect_print(const std::string& dev_id, const std::string& file, std::vector<PlannedFilament> plan)
{
    m_expected[dev_id] = {file, std::move(plan)};
}

void FilamentTracker::print_sent(const std::string& dev_id)
{
    const auto it = m_expected.find(dev_id);
    if (it == m_expected.end())
        return;
    m_inventory.start_print("device:" + dev_id, it->second.file, std::move(it->second.plan), now());
    m_expected.erase(it);
    send_state();
}

const FilamentMaterial* FilamentTracker::kobra_material(int slot_index) const
{
    return m_inventory.material_in_slot(KOBRA, std::to_string(slot_index / 4) + ":" + std::to_string(slot_index % 4));
}

void FilamentTracker::send(const json& message)
{
    if (const auto page = m_page.lock())
        (*page)(message);
}

void FilamentTracker::send_state()
{
    if (m_page.expired())
        return;
    json state         = m_inventory.state();
    state["type"]      = "state";
    state["kobra"]     = KOBRA;
    state["loaded"]    = {{KOBRA, m_kobra_loaded_slot}};
    for (json& material : state["materials"])
        material["kobra_type"] = kobra_material_type(text(material, "type"));
    send(state);
}

void FilamentTracker::send_presets()
{
    std::set<std::string> names;
    if (const PresetBundle* bundle = wxGetApp().preset_bundle)
        for (const Preset& preset : bundle->filaments.get_presets())
            if (preset.is_visible && !preset.is_default)
                names.insert(preset_label(preset));
    send({{"type", "presets"}, {"names", names}});
}

void FilamentTracker::send_notice(bool ok, const std::string& notice) { send({{"type", "notice"}, {"ok", ok}, {"text", notice}}); }

void FilamentTracker::on_page_message(const json& message)
{
    if (!message.is_object())
        return;
    const std::string command = text(message, "command");
    if (command == "ready") {
        m_inventory.reload_if_changed();
        send_presets();
        send_state();
        return;
    }
    if (command == "search_catalog") {
        search_catalog(text(message, "query"));
        return;
    }
    if (command == "open_3d_filament_profiles") {
        wxLaunchDefaultBrowser("https://3dfilamentprofiles.com/filaments");
        return;
    }
    const std::string error = m_inventory.apply(message, now());
    send({{"type", "result"}, {"request", message.value("request", json())}, {"error", error}});
    send_state();
    if (error.empty() && command == "assign" && text(message, "printer") == KOBRA && flag(message, "update_printer"))
        write_kobra_slot(text(message, "slot"));
}

void FilamentTracker::write_kobra_slot(const std::string& slot)
{
    const FilamentMaterial* material = m_inventory.material_in_slot(KOBRA, slot);
    if (!material || slot == EXTERNAL_SLOT || slot.find(':') == std::string::npos)
        return;
    const std::string type = kobra_material_type(material->type);
    if (type.empty()) {
        send_notice(false, (boost::format(_u8L("The spool is assigned, but the ACE has no setting for %1%. Set the slot on the printer.")) %
                            material->type).str());
        return;
    }
    json message = {{"type", "schnitt_device_ace"}, {"operation", "set_spool"}, {"material", type}};
    try {
        message["box"]  = std::stoi(slot);
        message["slot"] = std::stoi(slot.substr(slot.find(':') + 1));
        const int color  = std::stoi(material->color.substr(1), nullptr, 16);
        message["color"] = {(color >> 16) & 255, (color >> 8) & 255, color & 255};
    } catch (const std::exception&) {
        return;
    }
    const std::string target = kobra_cloud_selected_printer();
    if (target.rfind("lan:", 0) == 0) {
        message["transport"] = "lan";
        message["host"]      = target.substr(4);
    } else if (m_kobra_cloud_printer) {
        message["printer_id"] = *m_kobra_cloud_printer;
    }
    m_kobra_slot_pending = true;
    if (target.empty() || !send_kobra_plugin_message(message.dump())) {
        m_kobra_slot_pending = false;
        send_notice(false, _u8L("The spool is assigned, but the printer is not connected, so its slot keeps the old color and material."));
    }
}

void FilamentTracker::search_catalog(const std::string& query)
{
    if (m_catalog) {
        send({{"type", "catalog"}, {"query", query}, {"results", m_catalog->search(query, CATALOG_RESULTS)}});
        return;
    }
    m_catalog_query = query;
    load_catalog();
}

void FilamentTracker::load_catalog()
{
    if (m_catalog_loading)
        return;
    m_catalog_loading   = true;
    const bool download = !wxGetApp().app_config->get_stealth_mode();
    // The catalog is large enough that parsing it would freeze the window.
    boost::thread worker = create_thread([alive = std::weak_ptr<int>(m_alive), download] {
        const boost::filesystem::path cache = boost::filesystem::path(data_dir()) / "filament_catalog.json";
        auto                          catalog = std::make_shared<FilamentCatalog>();
        try {
            boost::system::error_code error;
            const std::time_t         written = boost::filesystem::last_write_time(cache, error);
            if (download && (error || std::time(nullptr) - written > CATALOG_MAX_AGE)) {
                Http http = Http::get(FilamentCatalog::URL);
                // A public file, so it needs nothing that identifies this app's user to its cloud services.
                for (const auto& header : Http::get_extra_headers())
                    http.remove_header(header.first);
                http.timeout_connect(15)
                    .timeout_max(120)
                    .on_complete([&](std::string body, unsigned) {
                        if (catalog->parse(body))
                            save_string_file(cache, body);
                    })
                    .on_error([](std::string, std::string problem, unsigned status) {
                        BOOST_LOG_TRIVIAL(warning) << "Downloading the filament catalog failed: " << problem << ", HTTP " << status;
                    })
                    .perform_sync();
            }
            if (catalog->empty() && boost::filesystem::exists(cache)) {
                std::string text;
                load_string_file(cache, text);
                catalog->parse(text);
            }
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(warning) << "Reading the filament catalog failed: " << error.what();
        }
        if (!wxTheApp)
            return;
        wxGetApp().CallAfter([alive, catalog] {
            FilamentTracker* self = alive.expired() ? nullptr : tracker();
            if (!self)
                return;
            self->m_catalog_loading = false;
            if (catalog->empty()) {
                self->send({{"type", "catalog"}, {"query", self->m_catalog_query}, {"error", true}});
                return;
            }
            self->m_catalog = catalog;
            self->search_catalog(self->m_catalog_query);
        });
    });
    worker.detach();
}

}} // namespace Slic3r::GUI
