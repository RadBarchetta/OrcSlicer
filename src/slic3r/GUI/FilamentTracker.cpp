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
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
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

#include "AMSMaterialsSetting.hpp"
#include "DeviceCore/DevConfigUtil.h"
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
#include "libslic3r/PrintConfig.hpp"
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
constexpr int          CHANGE_TICK_MS  = 1500; // While a slot is being changed
constexpr std::int64_t CHANGE_TIMEOUT  = 60;   // s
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
    const auto color = rack.find("color");
    slots.push_back({EXTERNAL_SLOT, _u8L("Rack"), text(rack, "type"), color == rack.end() ? std::string() : hex_color(*color)});
    return slots;
}

// Upper case and without spaces, since "PLA +" and "PLA+" are the same.
std::string plain_name(const std::string& name)
{
    std::string plain;
    for (const char c : name)
        if (c != ' ')
            plain += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return plain;
}

// "PA" for "PA6-GF"
std::string base_polymer(const std::string& type)
{
    std::string base;
    for (const char c : type) {
        if (!std::isalpha(static_cast<unsigned char>(c)))
            break;
        base += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return base;
}

std::string preset_label(const Preset& preset) { return preset.alias.empty() ? preset.name : preset.alias; }

// The tray of a slot ID, or null. An AMS has numbered trays, and the spool holder is a unit of its own.
DevAmsTray* ams_tray(MachineObject& machine, const std::string& slot)
{
    const std::string unit = slot.substr(0, slot.find(':'));
    for (DevAmsTray& tray : machine.vt_slot)
        if (tray.id == unit)
            return &tray;
    const auto system = machine.GetFilaSystem();
    return system && slot.find(':') != std::string::npos ? system->GetAmsTray(unit, slot.substr(slot.find(':') + 1)) : nullptr;
}

// The presets that the user can choose, by the name that is shown for them. Of the ones that share a name for different
// printers, one for the current printer counts.
std::map<std::string, const Preset*> visible_presets()
{
    std::map<std::string, const Preset*> presets;
    if (const PresetBundle* bundle = wxGetApp().preset_bundle)
        for (const Preset& preset : bundle->filaments.get_presets())
            if (preset.is_visible && !preset.is_default)
                if (const auto [known, added] = presets.emplace(preset_label(preset), &preset); !added && preset.is_compatible && !known->second->is_compatible)
                    known->second = &preset;
    return presets;
}

std::optional<FilamentProfile> profile_of_preset(const std::string& name)
{
    const auto presets = visible_presets();
    auto       it      = presets.find(name);
    if (it == presets.end())
        it = std::find_if(presets.begin(), presets.end(), [&name](const auto& preset) { return preset.second->name == name; });
    return it == presets.end() ? std::nullopt : std::make_optional(filament_profile(it->second->config));
}

FilamentTracker* tracker()
{
    return wxTheApp && !wxGetApp().is_closing() && wxGetApp().mainframe ? wxGetApp().mainframe->filament_tracker() : nullptr;
}

} // namespace

const std::vector<std::string>& kobra_materials()
{
    static const std::vector<std::string> names = {"PLA",       "PLA High Speed", "PLA+", "PLA Silk", "PLA Marble", "PLA Galaxy", "PLA Glow",
                                                   "PLA Matte", "PLA Metal",      "PETG", "ASA",      "ABS",        "TPU",        "TPU 95A",
                                                   "TPU for ACE", "PLA-CF",       "PVA",  "PA",       "PA6-CF",     "PETG-CF",    "PET-CF",
                                                   "PC",        "PC-GF",          "PC-CF", "PAHT-CF"};
    return names;
}

std::string kobra_material_type(const FilamentMaterial& material)
{
    const auto listed = [](const std::string& name) {
        const std::string wanted = plain_name(name);
        const auto&       names  = kobra_materials();
        const auto        it     = std::find_if(names.begin(), names.end(), [&](const std::string& known) { return plain_name(known) == wanted; });
        return it == names.end() ? std::string() : *it;
    };
    if (const std::string chosen = listed(material.ace_type); !chosen.empty())
        return chosen;
    // Anycubic's presets are named after the materials that its printers know.
    static const std::string brand = "Anycubic ";
    if (material.preset.rfind(brand, 0) == 0)
        if (const std::string preset = listed(material.preset.substr(brand.size(), material.preset.find(" @") - brand.size())); !preset.empty())
            return preset;
    if (const std::string same = listed(material.type); !same.empty())
        return same;

    // Other composites and blends, such as PA6-GF or PLA Wood, go by the closest name.
    const std::string name = plain_name(material.type);
    if (name.rfind("PA", 0) == 0 || name == "NYLON")
        return name.find("CF") == std::string::npos ? "PA" : name.rfind("PAHT", 0) == 0 ? "PAHT-CF" : "PA6-CF";
    const std::string base = base_polymer(material.type);
    return base == "PLA" || base == "PETG" || base == "ABS" || base == "ASA" || base == "TPU" || base == "PC" || base == "PVA" ? base : "";
}

FilamentProfile filament_profile(const DynamicPrintConfig& config)
{
    const auto decimal = [&config](const char* key) {
        const auto* option = config.option<ConfigOptionFloats>(key);
        return option && !option->values.empty() ? option->values.front() : 0.;
    };
    const auto whole = [&config](const std::string& key) {
        const auto* option = config.option<ConfigOptionInts>(key);
        return option && !option->values.empty() ? option->values.front() : 0;
    };
    FilamentProfile profile;
    if (const auto* type = config.option<ConfigOptionStrings>("filament_type"); type && !type->values.empty())
        profile.type = type->values.front();
    profile.density     = decimal("filament_density");
    profile.diameter    = decimal("filament_diameter");
    profile.nozzle_low  = whole("nozzle_temperature_range_low");
    profile.nozzle_high = whole("nozzle_temperature_range_high");
    // 0 marks a plate that the filament can't use.
    for (const std::string plate : {"supertack_plate_temp", "cool_plate_temp", "textured_cool_plate_temp", "eng_plate_temp", "hot_plate_temp",
                                    "textured_plate_temp"})
        for (const int temperature : {whole(plate), whole(plate + "_initial_layer")})
            if (temperature > 0) {
                profile.bed_low  = profile.bed_low > 0 ? std::min(profile.bed_low, temperature) : temperature;
                profile.bed_high = std::max(profile.bed_high, temperature);
            }
    return profile;
}

int choose_ams_preset(const std::vector<AmsPreset>& presets, const FilamentMaterial& material)
{
    const auto find = [&presets](const auto& accept) {
        const auto it = std::find_if(presets.begin(), presets.end(), accept);
        return it == presets.end() ? -1 : static_cast<int>(it - presets.begin());
    };
    if (!material.preset.empty())
        if (const int chosen = find([&](const AmsPreset& preset) { return preset.alias == material.preset; }); chosen >= 0)
            return chosen;

    // A preset for this very product, such as "PolyLite PLA" for "Polymaker PolyLite PLA Teal". The longest name says most.
    const std::string maker = material.manufacturer == "Bambu Lab" ? "Bambu" : material.manufacturer;
    const std::string title = plain_name(maker + material.name);
    const std::string base  = base_polymer(material.type);
    int               best  = -1;
    for (size_t i = 0; i < presets.size(); ++i)
        if (presets[i].alias.rfind("Generic ", 0) != 0 && base_polymer(presets[i].type) == base &&
            title.find(plain_name(presets[i].alias)) != std::string::npos &&
            (best < 0 || presets[i].alias.size() > presets[best].alias.size()))
            best = static_cast<int>(i);
    if (best >= 0)
        return best;

    for (const std::string& type : {plain_name(material.type), base}) {
        const auto same_type = [&](const AmsPreset& preset) { return !type.empty() && plain_name(preset.type) == type; };
        int        match     = find([&](const AmsPreset& preset) { return plain_name(preset.alias) == "GENERIC" + type; });
        if (match < 0)
            match = find([&](const AmsPreset& preset) { return preset.alias.rfind("Generic ", 0) == 0 && same_type(preset); });
        if (match < 0)
            match = find(same_type);
        if (match >= 0)
            return match;
    }
    return -1;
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
                                           number(filament, "grams", 0), number(filament, "meters", 0)});
            }
        return update;
    }

    if (type == "orc_slot") {
        const auto color = message.find("color");
        const int  box   = static_cast<int>(number(message, "box", -1));
        const int  slot  = static_cast<int>(number(message, "slot", -1));
        update.slot_state = text(message, "state");
        update.slot = {flag(message, "rack") ? EXTERNAL_SLOT : std::to_string(box) + ":" + std::to_string(slot), "", text(message, "material"),
                       color == message.end() ? std::string() : hex_color(*color)};
        return update;
    }

    if (type == "schnitt_device_result" || type == "schnitt_filament_slots") {
        const bool lan = text(message, "transport") == "lan";
        if (text(message, "action") == "schnitt_device_ace")
            update.ace_status = text(message, "status");
        update.ace_detail = text(message, "detail");
        const auto boxes = message.find(type == "schnitt_filament_slots" ? "boxes" : "material_boxes");
        if (text(message, "status") != "ok" || boxes == message.end() || !boxes->is_array())
            return update;
        update.slots    = kobra_slots(*boxes, part(message, "rack"));
        update.has_rack = message.contains("rack");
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
    : m_inventory((boost::filesystem::path(data_dir()) / "filament_inventory.json").string(), profile_of_preset), m_timer(this)
{
    Bind(wxEVT_TIMER, &FilamentTracker::on_timer, this, m_timer.GetId());
    m_timer.Start(TICK_MS);
}

FilamentTracker::~FilamentTracker() { m_timer.Stop(); }

void FilamentTracker::on_kobra_message(const std::string& message)
{
    static const std::array<const char*, 5> types = {"\"status\"", "\"schnitt_device_result\"", "\"schnitt_filament_slots\"",
                                                     "\"orc_print_started\"", "\"orc_slot\""};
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
            // A rack that was set as empty stays so when the printer skips a reading.
            const bool keep_rack = !update.has_rack || (update.slots->back().type.empty() && m_inventory.is_set_empty(KOBRA, EXTERNAL_SLOT));
            if (const InventoryPrinter* known = m_inventory.printer(KOBRA); known && keep_rack)
                for (const PrinterSlot& slot : known->slots)
                    if (slot.id == EXTERNAL_SLOT)
                        update.slots->back() = slot;
            changed |= finish_slot_changes(KOBRA, *update.slots);
            changed |= m_inventory.set_printer_slots(KOBRA, "Anycubic Kobra S1 Max", std::move(*update.slots));
            if (!update.loaded_slot.empty())
                m_kobra_loaded_slot = update.loaded_slot;
            if (update.has_rack)
                fill_kobra_rack();
            send_to_kobra_page(); // The page may have just opened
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
            update.report->idle_since = m_idle_since.emplace(KOBRA, time).first->second;
            if (time - update.report->idle_since >= IDLE_CONFIRMED)
                changed |= m_inventory.report_print(KOBRA, *update.report, time);
        }
    }
    if (!update.slot_state.empty())
        changed |= follow_kobra_slot(update.slot, update.slot_state == "changed");
    if (!update.ace_status.empty())
        changed |= answer_kobra_change(update.ace_status, update.ace_detail);
    if (changed)
        send_state();
}

void FilamentTracker::on_timer(wxTimerEvent&)
{
    if (wxGetApp().is_closing())
        return;
    poll_device_printers();
    poll_kobra();
    poll_slot_changes();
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
        add(tray.id + ":0", _u8L("External"), tray, true);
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
        if (const InventoryPrinter* known = m_inventory.printer(printer))
            changed |= finish_slot_changes(printer, known->slots);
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

void FilamentTracker::set_kobra_rack_empty()
{
    on_page_message({{"command", "assign"}, {"printer", KOBRA}, {"slot", EXTERNAL_SLOT}, {"spool", 0}, {"empty", true}});
}

void FilamentTracker::send(const json& message)
{
    if (const auto page = m_page.lock())
        (*page)(message);
}

void FilamentTracker::send_to_kobra_page()
{
    json rack;
    if (const FilamentMaterial* material = m_inventory.material_in_slot(KOBRA, EXTERNAL_SLOT)) {
        const std::string type = kobra_material_type(*material);
        rack = {{"material", type.empty() ? material->type : type}, {"color", material->color}};
    }
    post_to_kobra_page(json({{"type", "orc_inventory"},
                             {"rack", rack},
                             {"rack_empty", m_inventory.is_set_empty(KOBRA, EXTERNAL_SLOT)},
                             {"grams_per_meter", m_inventory.grams_per_meter(KOBRA, m_kobra_loaded_slot)}})
                           .dump(-1, ' ', true, json::error_handler_t::replace));
}

void FilamentTracker::send_state()
{
    send_to_kobra_page();
    if (m_page.expired())
        return;
    json state         = m_inventory.state();
    state["type"]      = "state";
    state["kobra"]     = KOBRA;
    state["loaded"]    = {{KOBRA, m_kobra_loaded_slot}};
    state["ace_types"] = kobra_materials();
    for (json& material : state["materials"])
        if (const FilamentMaterial* known = m_inventory.material(material["id"])) {
            material["kobra_type"] = kobra_material_type(*known);
            if (const auto profile = known->preset.empty() ? std::nullopt : profile_of_preset(known->preset))
                material["profile"] = to_json(*profile);
        }
    state["changing"] = json::object();
    for (const SlotChange& change : m_changes)
        state["changing"][change.printer].push_back(change.slot);
    send(state);
}

void FilamentTracker::send_presets()
{
    json profiles = json::object();
    for (const auto& [name, preset] : visible_presets())
        profiles[name] = to_json(filament_profile(preset->config));
    send({{"type", "presets"}, {"profiles", std::move(profiles)}});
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
    if (command == "presets") {
        send_presets();
        return;
    }
    if (command == "ace_name") {
        FilamentMaterial material;
        material.type   = text(message, "type");
        material.preset = text(message, "preset");
        send({{"type", "ace_name"}, {"for", material.type}, {"name", kobra_material_type(material)}});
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
    if (error.empty() && command == "assign") {
        const std::string printer = text(message, "printer"), slot = text(message, "slot");
        forget_slot_change(printer, slot);
        if (printer == KOBRA && slot == EXTERNAL_SLOT && m_kobra_loaded_slot == EXTERNAL_SLOT)
            m_fill_kobra_rack = false; // Written below, if the user wants that
        if (flag(message, "update_printer") && m_inventory.material_in_slot(printer, slot))
            printer == KOBRA ? write_kobra_slot(slot) : write_ams_slot(printer, slot);
        // The Kobra has no setting for an empty rack.
        if (printer != KOBRA && m_inventory.is_set_empty(printer, slot))
            reset_ams_slot(printer, slot);
    }
    send_state();
}

void FilamentTracker::fill_kobra_rack()
{
    const InventoryPrinter* printer = m_inventory.printer(KOBRA);
    if (!printer || printer->slots.empty())
        return;
    const PrinterSlot& rack = printer->slots.back();
    if (printer->slots.size() > 1) {
        m_fill_kobra_rack = true;
        return;
    }
    // At startup it is unknown who set the rack last, so only an empty one is filled.
    if (!m_fill_kobra_rack)
        m_fill_kobra_rack = rack.type.empty();
    const bool changing = std::any_of(m_changes.begin(), m_changes.end(), [](const SlotChange& change) { return change.printer == KOBRA; });
    if (!*m_fill_kobra_rack || changing || m_inventory.has_active_print(KOBRA))
        return;
    m_fill_kobra_rack = false;
    const FilamentMaterial* material = m_inventory.material_in_slot(KOBRA, EXTERNAL_SLOT);
    if (material && (rack.type != kobra_material_type(*material) || !boost::iequals(rack.color, material->color)))
        write_kobra_slot(EXTERNAL_SLOT);
}

void FilamentTracker::write_kobra_slot(const std::string& slot)
{
    const FilamentMaterial& material = *m_inventory.material_in_slot(KOBRA, slot);
    const std::string       type     = kobra_material_type(material);
    if (type.empty()) {
        send_notice(false, (boost::format(_u8L("The spool is assigned, but the ACE has no setting for %1%. Edit the material and choose an ACE material.")) %
                            material.type).str());
        return;
    }
    json message = {{"type", "schnitt_device_ace"}, {"operation", slot == EXTERNAL_SLOT ? "rack_save" : "set_spool"}, {"material", type}};
    try {
        if (slot != EXTERNAL_SLOT) {
            message["box"]  = std::stoi(slot);
            message["slot"] = std::stoi(slot.substr(slot.find(':') + 1));
        }
        const int color  = std::stoi(material.color.substr(1), nullptr, 16);
        message["color"] = {(color >> 16) & 255, (color >> 8) & 255, color & 255};
    } catch (const std::exception&) {
        return;
    }
    m_changes.push_back({KOBRA, slot, type, boost::to_upper_copy(material.color), "", std::move(message), now() + CHANGE_TIMEOUT});
    m_timer.Start(CHANGE_TICK_MS);
    send_kobra_changes();
}

void FilamentTracker::send_kobra_changes()
{
    // The plugin does one thing at a time.
    const auto stage = [this](SlotChange::Stage wanted) {
        return std::find_if(m_changes.begin(), m_changes.end(),
                            [wanted](const SlotChange& change) { return change.printer == KOBRA && change.stage == wanted; });
    };
    const auto next = stage(SlotChange::Stage::Queued);
    if (next == m_changes.end() || stage(SlotChange::Stage::Sent) != m_changes.end())
        return;
    json              message = next->message;
    const std::string target  = kobra_cloud_selected_printer();
    if (target.rfind("lan:", 0) == 0) {
        message["transport"] = "lan";
        message["host"]      = target.substr(4);
    } else if (m_kobra_cloud_printer) {
        message["printer_id"] = *m_kobra_cloud_printer;
    }
    next->stage = SlotChange::Stage::Sent;
    if (target.empty() || !send_kobra_plugin_message(message.dump())) {
        m_changes.erase(next);
        send_notice(false, _u8L("The spool is assigned, but the printer is not connected, so its slot keeps the old color and material."));
    }
}

bool FilamentTracker::follow_kobra_slot(const PrinterSlot& slot, bool changed)
{
    if (!changed) {
        // Started on the Device page, unless it is known.
        const bool known = std::any_of(m_changes.begin(), m_changes.end(),
                                       [&](const SlotChange& change) { return change.printer == KOBRA && change.slot == slot.id; });
        if (known)
            return false;
        m_changes.push_back({KOBRA, slot.id, slot.type, slot.color, "", json(), now() + CHANGE_TIMEOUT, SlotChange::Stage::Sent});
        m_timer.Start(CHANGE_TICK_MS);
        return true;
    }
    const InventoryPrinter* printer = m_inventory.printer(KOBRA);
    if (!printer)
        return false;
    std::vector<PrinterSlot> slots = printer->slots;
    for (PrinterSlot& known : slots)
        if (known.id == slot.id) {
            known.type  = slot.type;
            known.color = slot.color;
        }
    finish_slot_changes(KOBRA, slots);
    m_inventory.set_printer_slots(KOBRA, printer->name, std::move(slots));
    return true;
}

bool FilamentTracker::answer_kobra_change(const std::string& status, const std::string& detail)
{
    const auto change = std::find_if(m_changes.begin(), m_changes.end(), [](const SlotChange& candidate) {
        return candidate.printer == KOBRA && candidate.stage == SlotChange::Stage::Sent;
    });
    if (change == m_changes.end())
        return false;
    if (status == "ok" || status == "ace_requested" || status == "ace_slot_set" || status == "rack_requested") {
        change->stage = SlotChange::Stage::Answered;
    } else if (status == "busy" && !change->message.is_null()) {
        change->stage = SlotChange::Stage::Queued; // Tried again with the next tick
        return false;
    } else {
        // The Device page reports the problems of its own changes.
        const bool own = !change->message.is_null();
        m_changes.erase(change);
        if (own && status == "ace_not_idle")
            send_notice(false, _u8L("The spool is assigned, but the printer is busy. Set the color and material of the slot when it is idle."));
        else if (own)
            send_notice(false, _u8L("The spool is assigned, but the printer did not accept the color and material. Check the slot on the Device page.") +
                                   (detail.empty() ? "" : " " + detail));
    }
    send_kobra_changes();
    return true;
}

void FilamentTracker::write_ams_slot(const std::string& printer, const std::string& slot)
{
    const FilamentMaterial& material = *m_inventory.material_in_slot(printer, slot);
    DeviceManager*          devices  = wxGetApp().getDeviceManager();
    PresetBundle*           bundle   = wxGetApp().preset_bundle;
    MachineObject*          machine  = devices ? devices->get_my_machine(printer.substr(printer.find(':') + 1)) : nullptr;
    DevAmsTray*             tray     = machine ? ams_tray(*machine, slot) : nullptr;
    if (!bundle || !tray || !machine->is_connected()) {
        send_notice(false, _u8L("The spool is assigned, but the printer is not connected, so its slot keeps the old color and material."));
        return;
    }
    if (DevFilaSystem::IsBBL_Filament(tray->tag_uid)) {
        send_notice(true, _u8L("The spool is assigned. The printer reads this slot from the tag of the Bambu spool, so its color and material can't be changed."));
        return;
    }

    const int         unit   = std::stoi(slot);
    const std::string nozzle = (boost::format("%.1f") % machine->GetExtderSystem()->GetNozzleDiameter(0)).str();
    const auto        usable = bundle->get_filament_presets_for_machine(DevPrinterConfigUtil::get_printer_display_name(machine->printer_type), nozzle,
                                                                        machine->is_support_user_preset);
    std::vector<AmsPreset> choices;
    for (Preset* preset : usable) {
        std::string shown_type;
        choices.push_back({bundle->filaments.get_preset_alias(*preset, true), preset->get_filament_type(shown_type)});
    }
    const int chosen = choose_ams_preset(choices, material);
    if (chosen < 0) {
        send_notice(false, (boost::format(_u8L("The spool is assigned, but the printer has no filament preset for %1%. Set the slot on the Device page.")) %
                            material.type).str());
        return;
    }
    const Preset& preset = *usable[chosen];
    std::string   filament_id, setting_id;
    const auto    check = check_ams_filament(bundle, machine, unit, std::stoi(slot.substr(slot.find(':') + 1)), preset.filament_id, filament_id, setting_id);
    if (const auto refused = check.get_items_by_action("prohibition"); !refused.empty()) {
        send_notice(false, _u8L("The spool is assigned, but its color and material were not sent to the printer.") + " " + into_u8(refused.front().info_msg));
        return;
    }

    const int  variant = get_ams_filament_variant_index(machine, unit, preset, nozzle);
    const auto degrees = [&](const char* key) {
        const auto* values = preset.config.option<ConfigOptionInts>(key);
        return values && !values->empty() ? values->get_at(variant) : 0;
    };
    const std::string        color = boost::to_upper_copy(material.color.substr(1)) + "FF";
    std::vector<std::string> colors;
    if (machine->is_support_filament_manual_multi_color)
        colors.push_back(color);
    if (machine->command_ams_filament_settings(unit, std::stoi(slot.substr(slot.find(':') + 1)), filament_id, setting_id, color, choices[chosen].type,
                                               degrees("nozzle_temperature_range_low"), degrees("nozzle_temperature_range_high"), colors) < 0) {
        send_notice(false, _u8L("The spool is assigned, but the printer did not accept the color and material. Check the slot on the Device page."));
        return;
    }
    m_changes.push_back({printer, slot, choices[chosen].type, "#" + color.substr(0, 6), filament_id, json(), now() + CHANGE_TIMEOUT,
                         SlotChange::Stage::Answered});
    m_timer.Start(CHANGE_TICK_MS);
}

void FilamentTracker::reset_ams_slot(const std::string& printer, const std::string& slot)
{
    DeviceManager* devices = wxGetApp().getDeviceManager();
    MachineObject* machine = devices ? devices->get_my_machine(printer.substr(printer.find(':') + 1)) : nullptr;
    DevAmsTray*    tray    = machine ? ams_tray(*machine, slot) : nullptr;
    if (!tray || !machine->is_connected()) {
        send_notice(false, _u8L("The slot is set as empty here, but the printer is not connected, so it keeps the old color and material."));
        return;
    }
    if (tray->get_filament_type().empty() || DevFilaSystem::IsBBL_Filament(tray->tag_uid))
        return; // Nothing to take off, or read from the tag of the spool
    if (machine->is_in_printing()) {
        send_notice(false, _u8L("The slot is set as empty here, but the printer is printing, so it keeps the old color and material."));
        return;
    }
    // The same as "Reset" in the material settings of the Device page.
    if (machine->command_ams_filament_settings(std::stoi(slot), std::stoi(slot.substr(slot.find(':') + 1)), "", "", "FFFFFF00", "", 0, 0) < 0)
        send_notice(false, _u8L("The slot is set as empty here, but the printer did not accept that and keeps the old color and material."));
}

bool FilamentTracker::finish_slot_changes(const std::string& printer, const std::vector<PrinterSlot>& slots)
{
    const auto shown = [&](const SlotChange& change) {
        if (change.printer != printer)
            return false;
        const auto slot = std::find_if(slots.begin(), slots.end(), [&](const PrinterSlot& candidate) { return candidate.id == change.slot; });
        return slot != slots.end() && boost::iequals(slot->color, change.color) && (slot->type == change.type || reports_filament(change));
    };
    // A slot can get the filament back that it had when it was set as empty.
    for (const SlotChange& change : m_changes)
        if (shown(change))
            m_inventory.clear_set_empty(printer, change.slot);
    const auto done = std::remove_if(m_changes.begin(), m_changes.end(), shown);
    if (done == m_changes.end())
        return false;
    m_changes.erase(done, m_changes.end());
    send_notice(true, _u8L("The printer has the new color and material."));
    return true;
}

bool FilamentTracker::reports_filament(const SlotChange& change) const
{
    // A Bambu printer can name the type of a preset differently, but keeps its ID.
    DeviceManager* devices = change.filament_id.empty() ? nullptr : wxGetApp().getDeviceManager();
    MachineObject* machine = devices ? devices->get_my_machine(change.printer.substr(change.printer.find(':') + 1)) : nullptr;
    const DevAmsTray* tray = machine ? ams_tray(*machine, change.slot) : nullptr;
    return tray && tray->setting_id == change.filament_id;
}

void FilamentTracker::forget_slot_change(const std::string& printer, const std::string& slot)
{
    m_changes.erase(std::remove_if(m_changes.begin(), m_changes.end(),
                                   [&](const SlotChange& change) { return change.printer == printer && change.slot == slot; }),
                    m_changes.end());
}

void FilamentTracker::poll_slot_changes()
{
    if (m_changes.empty()) {
        if (m_timer.GetInterval() != TICK_MS)
            m_timer.Start(TICK_MS);
        return;
    }
    const std::int64_t time    = now();
    const auto         expired = std::stable_partition(m_changes.begin(), m_changes.end(),
                                                       [time](const SlotChange& change) { return change.deadline > time; });
    if (expired != m_changes.end()) {
        // The Device page reports the problems of its own changes.
        const bool own = std::any_of(expired, m_changes.end(),
                                     [](const SlotChange& change) { return !change.message.is_null() || !change.filament_id.empty(); });
        m_changes.erase(expired, m_changes.end());
        if (own)
            send_notice(false, _u8L("The spool is assigned, but the printer did not report the new color and material. Check the slot on the Device page."));
        send_state();
    }
    send_kobra_changes();
    const auto of_kobra = [this](SlotChange::Stage stage) {
        return std::any_of(m_changes.begin(), m_changes.end(),
                           [stage](const SlotChange& change) { return change.printer == KOBRA && change.stage == stage; });
    };
    // Accepted, but not in a report yet.
    if (of_kobra(SlotChange::Stage::Answered) && !of_kobra(SlotChange::Stage::Sent)) {
        const std::string target = kobra_cloud_selected_printer();
        json              ask    = {{"type", "schnitt_device_info"}};
        if (target.rfind("lan:", 0) == 0) {
            ask["transport"] = "lan";
            ask["host"]      = target.substr(4);
        }
        if (!target.empty())
            send_kobra_plugin_message(ask.dump());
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
