#include "KobraFilamentSync.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/defs.h>
#include <wx/progdlg.h>
#include <wx/string.h>
#include <wx/window.h>

#include "DeviceCore/DevManager.h"
#include "DeviceCore/DevStorage.h"
#include "DeviceManager.hpp"
#include "FilamentTracker.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "KobraCloudPrintHost.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Widgets/ProgressDialog.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/Utils/MoonrakerPrinterAgent.hpp"

namespace Slic3r { namespace GUI {

namespace {

constexpr int ACE_SLOTS = 4;
constexpr int MAX_ACE_UNITS = 4;

// Longer than every step of the plugin's read together, which reports its own failures.
constexpr std::chrono::seconds READ_TIMEOUT{45};

struct PendingRead
{
    std::mutex                   mutex;
    std::uint64_t                request = 0;
    std::promise<nlohmann::json> answer;
    bool                         waiting = false;
};

PendingRead& pending_read()
{
    static PendingRead pending;
    return pending;
}

wxString failure_message(KobraFilamentReport::Status status)
{
    switch (status) {
    case KobraFilamentReport::Status::NotSelected:
        return _L("No Kobra S1 Max is selected. Sign in to Anycubic Cloud or connect to the printer over LAN on the Device page, then sync again.");
    case KobraFilamentReport::Status::Offline:
        return _L("The printer is offline. Check that it is powered on and connected to the network, then sync again.");
    case KobraFilamentReport::Status::Busy:
        return _L("The printer connection is busy with another request. Wait a moment, then sync again.");
    case KobraFilamentReport::Status::PermissionRequired:
        return _L("The Anycubic plugin needs permission to reach the printer. Allow it on the Device page, then sync again.");
    default:
        return _L("Could not read the ACE filaments from the printer. Check the connection on the Device page, then sync again.");
    }
}

} // namespace

KobraFilamentReport parse_kobra_filament_report(const nlohmann::json& message)
{
    using Status = KobraFilamentReport::Status;
    static const std::map<std::string, Status> statuses = {
        {"ok", Status::Ok},     {"select_kobra", Status::NotSelected},
        {"offline", Status::Offline}, {"busy", Status::Busy}, {"permission_required", Status::PermissionRequired},
    };

    KobraFilamentReport report;
    if (!message.is_object())
        return report;
    const auto status = statuses.find(MoonrakerPrinterAgent::safe_json_string(message, "status"));
    if (status == statuses.end())
        return report;
    const auto boxes = message.find("boxes");
    if (status->second == Status::Ok && (boxes == message.end() || !boxes->is_array()))
        return report;

    report.status       = status->second;
    report.printer_name = MoonrakerPrinterAgent::safe_json_string(message, "name");
    if (report.status != Status::Ok)
        return report;

    for (const auto& box : *boxes) {
        const auto index = box.find("index");
        const auto slots = box.find("slots");
        if (index == box.end() || !index->is_number_integer() || slots == box.end() || !slots->is_array())
            continue;
        const int ace = index->get<int>();
        if (ace < 0 || ace >= MAX_ACE_UNITS)
            continue;
        for (const auto& slot : *slots) {
            const auto slot_index = slot.find("index");
            if (slot_index == slot.end() || !slot_index->is_number_integer())
                continue;
            const int number = slot_index->get<int>();
            if (number < 0 || number >= ACE_SLOTS)
                continue;
            report.ace_count  = std::max(report.ace_count, ace + 1);
            report.slot_count = std::max(report.slot_count, ace * ACE_SLOTS + number + 1);

            MoonrakerPrinterAgent::AmsTrayData tray;
            tray.tray_type = MoonrakerPrinterAgent::safe_json_string(slot, "material");
            if (tray.tray_type.empty())
                continue;
            tray.slot_index   = ace * ACE_SLOTS + number;
            tray.has_filament = true;
            tray.tray_color   = "CECECE"; // The color the sync gives a tray that reports none
            const auto color = slot.find("color");
            if (color != slot.end() && color->is_array() && color->size() == 3 &&
                std::all_of(color->begin(), color->end(), [](const auto& channel) { return channel.is_number_integer(); }))
                tray.tray_color = (boost::format("%02X%02X%02X") % std::clamp((*color)[0].get<int>(), 0, 255) %
                                   std::clamp((*color)[1].get<int>(), 0, 255) % std::clamp((*color)[2].get<int>(), 0, 255))
                                      .str();
            report.trays.push_back(std::move(tray));
        }
    }
    return report;
}

// The filament_id of the preset that the user chose for the spool in a slot, or empty when that doesn't apply.
static std::string assigned_filament_id(const PresetCollection& filaments, const MoonrakerPrinterAgent::AmsTrayData& tray)
{
    const auto*  frame    = wxGetApp().mainframe;
    auto*        tracker  = frame ? wxGetApp().mainframe->filament_tracker() : nullptr;
    const auto*  material = tracker ? tracker->kobra_material(tray.slot_index) : nullptr;
    // The printer wins when it reports another material, because the spool was changed without assigning the new one.
    if (!material || material->preset.empty() || kobra_material_type(*material) != tray.tray_type)
        return {};
    for (const Preset& preset : filaments.get_presets())
        if (preset.is_compatible && !preset.filament_id.empty() && (preset.alias == material->preset || preset.name == material->preset))
            return preset.filament_id;
    return {};
}

std::string resolve_kobra_filament_id(const PresetCollection& filaments, const std::string& material)
{
    // Names the ACE uses for materials that presets call something else.
    static const std::map<std::string, std::string> preset_types = {{"PACF", "PA-CF"},     {"PLA SE", "PLA"},    {"PLA Marble", "PLA"},
                                                                     {"PLA Galaxy", "PLA"}, {"PLA Metal", "PLA"}};
    const auto        renamed = preset_types.find(material);
    const std::string type    = renamed == preset_types.end() ? material : renamed->second;

    const std::string alias = "Anycubic " + type;
    for (const Preset& preset : filaments.get_presets())
        if (preset.is_system && preset.is_compatible && preset.alias == alias && !preset.filament_id.empty())
            return preset.filament_id;

    const std::string id = filaments.filament_id_by_type(type);
    return id.empty() ? MoonrakerPrinterAgent::map_filament_type_to_generic_id(type) : id;
}

void deliver_kobra_filament_report(const nlohmann::json& message)
{
    const auto request = message.find("request");
    if (request == message.end() || !request->is_number_unsigned())
        return;
    PendingRead&    pending = pending_read();
    std::lock_guard lock(pending.mutex);
    if (!pending.waiting || pending.request != request->get<std::uint64_t>())
        return;
    pending.waiting = false;
    pending.answer.set_value(message);
}

std::unique_ptr<MachineObject> read_kobra_filaments(wxWindow* parent)
{
    DeviceManager* devices = wxGetApp().getDeviceManager();
    PresetBundle*  bundle  = wxGetApp().preset_bundle;
    if (!devices || !bundle)
        return nullptr;

    PendingRead&                pending = pending_read();
    std::future<nlohmann::json> answer;
    nlohmann::json              request = {{"type", "schnitt_filament_sync"}};
    {
        std::lock_guard lock(pending.mutex);
        pending.answer     = {};
        pending.waiting    = true;
        request["request"] = ++pending.request;
        answer             = pending.answer.get_future();
    }

    const wxString      title = _L("Synchronize ACE Filament Information");
    KobraFilamentReport report;
    if (!send_kobra_plugin_message(request.dump())) {
        MessageDialog(parent, _L("Turn on the Anycubic Cloud plugin in Plugins to sync filaments from the ACE."), title, wxOK | wxICON_WARNING)
            .ShowModal();
        return nullptr;
    }

    bool answered = false;
    {
        ProgressDialog progress(title, _L("Reading filaments from the printer..."), 100, parent,
                                wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_CAN_ABORT);
        const auto deadline = std::chrono::steady_clock::now() + READ_TIMEOUT;
        while (!(answered = answer.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready) &&
               std::chrono::steady_clock::now() < deadline)
            if (!progress.Pulse())
                break;
        if (!answered && progress.WasCanceled()) {
            std::lock_guard lock(pending.mutex);
            pending.waiting = false;
            return nullptr;
        }
    }
    if (answered)
        report = parse_kobra_filament_report(answer.get());

    if (report.status != KobraFilamentReport::Status::Ok) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": no ACE slots, status " << static_cast<int>(report.status);
        MessageDialog(parent, failure_message(report.status), title, wxOK | wxICON_WARNING).ShowModal();
        return nullptr;
    }
    if (report.ace_count == 0) {
        MessageDialog(parent, _L("The printer is connected, but it reports no ACE. Check the ACE cable and power, then sync again."), title,
                      wxOK | wxICON_WARNING)
            .ShowModal();
        return nullptr;
    }

    if (const FilamentTracker* tracker = wxGetApp().mainframe ? wxGetApp().mainframe->filament_tracker() : nullptr)
        report.trays.erase(std::remove_if(report.trays.begin(), report.trays.end(),
                                          [tracker](const auto& tray) { return tracker->is_kobra_slot_empty(tray.slot_index); }),
                           report.trays.end());
    for (auto& tray : report.trays) {
        tray.tray_info_idx = assigned_filament_id(bundle->filaments, tray);
        if (tray.tray_info_idx.empty())
            tray.tray_info_idx = resolve_kobra_filament_id(bundle->filaments, tray.tray_type);
    }

    // Not registered with the DeviceManager, so nothing else treats the Kobra as a connected Bambu-style printer.
    auto machine = std::make_unique<MachineObject>(devices, devices->get_agent(), report.printer_name,
                                                   "kobra:" + kobra_cloud_selected_printer(), "");
    machine->dev_connection_type      = "lan";
    machine->printer_type             = bundle->printers.get_edited_preset().get_printer_type(bundle);
    machine->ams_support_virtual_tray = false;
    machine->GetStorage()->set_sdcard_state(DevStorage::HAS_SDCARD_NORMAL);
    MoonrakerPrinterAgent::apply_ams_trays(*machine, report.ace_count, report.slot_count - 1, report.trays,
                                           [](int ace) { return "ACE " + std::to_string(ace + 1); });
    return machine;
}

}} // namespace Slic3r::GUI
