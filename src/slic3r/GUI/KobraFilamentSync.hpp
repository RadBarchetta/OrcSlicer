#pragma once

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "slic3r/Utils/MoonrakerPrinterAgent.hpp"

class wxWindow;

namespace Slic3r {
class MachineObject;
class PresetCollection;

namespace GUI {

// What the Anycubic plugin reports about the ACE units of the selected Kobra.
struct KobraFilamentReport
{
    enum class Status { Ok, NotSelected, Offline, Busy, PermissionRequired, Failed };

    Status      status = Status::Failed;
    std::string printer_name;
    int         ace_count = 0;  // One past the highest connected ACE index
    int         slot_count = 0; // One past the highest slot, counting four per ACE
    // Loaded slots only. tray_info_idx is left for resolve_kobra_filament_id().
    std::vector<MoonrakerPrinterAgent::AmsTrayData> trays;
};

KobraFilamentReport parse_kobra_filament_report(const nlohmann::json& message);

// The filament_id to sync for a material name the ACE reports: the printer's own Anycubic preset for it,
// else its first visible preset of that type, else the generic one.
std::string resolve_kobra_filament_id(const PresetCollection& filaments, const std::string& material);

// Hands the plugin's answer to the read that is waiting for it. Called from any thread.
void deliver_kobra_filament_report(const nlohmann::json& message);

// Reads the ACE slots of the Kobra the Device tab uses, over the LAN or Anycubic Cloud, behind a cancellable
// progress dialog. Returns a machine that only carries those slots, for the AMS sync flow. Returns null when the
// user cancelled, or after telling them why the slots could not be read.
std::unique_ptr<MachineObject> read_kobra_filaments(wxWindow* parent);

} // namespace GUI
} // namespace Slic3r
